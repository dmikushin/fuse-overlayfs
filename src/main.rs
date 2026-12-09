// fuse-overlayfs: Overlay Filesystem in Userspace
//
// Copyright (C) 2018 Giuseppe Scrivano <giuseppe@scrivano.org>
// Copyright (C) 2018-2020 Red Hat Inc.
//
// SPDX-License-Identifier: GPL-2.0-or-later

mod config;
mod copyup;
mod datasource;
mod direct;
mod error;
mod layer;
mod mapping;
mod node;
mod overlay;
mod quota;
mod sys;
mod whiteout;
mod xattr;

use log::{debug, error, info, warn};
use std::os::fd::{AsFd, AsRawFd, OwnedFd};

/// Open (create MODE) PATH and take flock(LOCK_EX|LOCK_NB) on it.
fn take_mount_lock(path: &str, mode: u32) -> Result<std::fs::File, String> {
    use std::os::unix::fs::OpenOptionsExt;
    use std::os::unix::io::AsRawFd;
    let f = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .create(true)
        .mode(mode)
        .custom_flags(libc::O_NOFOLLOW | libc::O_CLOEXEC)
        .open(path)
        .map_err(|e| format!("open: {}", e))?;
    // SAFETY: flock on a descriptor this function owns.
    if unsafe { libc::flock(f.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } != 0 {
        let e = std::io::Error::last_os_error();
        return Err(if e.raw_os_error() == Some(libc::EWOULDBLOCK) {
            "held by another process (a daemon still serves this mount)".to_string()
        } else {
            format!("flock: {}", e)
        });
    }
    Ok(f)
}

/// FUSE worker threads without -o threads=N.
const DEFAULT_THREADS: usize = 8;

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let mut config = match config::parse_args(&args) {
        Ok(c) => c,
        Err(e) => {
            eprintln!("fuse-overlayfs: {}", e);
            std::process::exit(1);
        }
    };
    // Paths kept as strings and used after the daemonizing fork, which
    // changes the directory to /: made absolute now (lexically, against the
    // caller's directory), or the quota would measure, and the trash would
    // write, relative to / (a daemonized mount with upperdir=upper counted
    // nothing).
    if let Some(l) = config.lowerdir.as_mut() {
        // Each directory made absolute; a literal ':' stays escaped.
        *l = config::parse_lowerdir(l)
            .iter()
            .map(|d| {
                std::path::absolute(d)
                    .ok()
                    .and_then(|a| a.to_str().map(str::to_string))
                    .unwrap_or_else(|| d.clone())
                    .replace(':', "\\:")
            })
            .collect::<Vec<_>>()
            .join(":");
    }
    for p in [
        &mut config.upperdir,
        &mut config.trash,
        &mut config.mountpoint,
        &mut config.workdir,
    ] {
        if let Some(s) = p.as_mut() {
            if let Ok(a) = std::path::absolute(&*s) {
                if let Some(a) = a.to_str() {
                    *s = a.to_string();
                }
            }
        }
    }

    // Initialize logger after config parsing so --debug can set the level.
    if let Ok(log_path) = std::env::var("FUSE_OVERLAYFS_DEBUG_LOG") {
        let file = std::fs::OpenOptions::new()
            .create(true)
            .append(true)
            .open(&log_path)
            .expect("cannot open debug log file");
        env_logger::Builder::new()
            .filter_level(log::LevelFilter::Debug)
            .target(env_logger::Target::Pipe(Box::new(file)))
            .init();
    } else {
        let default_level = if config.debug {
            log::LevelFilter::Debug
        } else {
            log::LevelFilter::Warn
        };
        env_logger::Builder::new()
            .filter_level(default_level)
            .parse_default_env()
            .format(|buf, record| {
                use std::io::Write;
                writeln!(buf, "fuse-overlayfs: {}", record.args())
            })
            .init();
    }

    // Validate required options
    let lowerdir = match &config.lowerdir {
        Some(l) => l.clone(),
        None => {
            error!("no lowerdir specified");
            std::process::exit(1);
        }
    };

    let mountpoint = match &config.mountpoint {
        Some(m) => m.clone(),
        None => {
            error!("no mountpoint specified");
            std::process::exit(1);
        }
    };

    if config.redirect_dir.as_deref().is_some_and(|r| r != "off") {
        error!("fuse-overlayfs only supports redirect_dir=off");
        std::process::exit(1);
    }

    // Raise RLIMIT_NOFILE
    set_limits();

    // Check if /proc is writable
    check_writeable_proc();

    // Initialize workdir
    let workdir_fd: Option<OwnedFd> = config.workdir.as_ref().map(|wd| {
        match sys::openat2::open_trusted(wd, libc::O_DIRECTORY, 0) {
            Ok(fd) => fd,
            Err(e) => {
                error!("cannot open workdir {}: {}", wd, e);
                std::process::exit(1);
            }
        }
    });
    let workdir_raw_fd = workdir_fd.as_ref().map(|fd| fd.as_raw_fd()).unwrap_or(-1);

    // Initialize layers
    let layers = match layer::init_layers(
        &lowerdir,
        config.upperdir.as_deref(),
        config.nfs_filehandles,
        config.xattr_permissions,
    ) {
        Ok(l) => l,
        Err(e) => {
            error!("{}", e);
            std::process::exit(1);
        }
    };

    if config.debug {
        debug!("uid={}", config.uid_str.as_deref().unwrap_or("unchanged"));
        debug!("gid={}", config.gid_str.as_deref().unwrap_or("unchanged"));
        debug!(
            "upperdir={}",
            config.upperdir.as_deref().unwrap_or("NOT USED")
        );
        debug!(
            "workdir={}",
            config.workdir.as_deref().unwrap_or("NOT USED")
        );
        debug!("lowerdir={}", lowerdir);
        debug!("mountpoint={}", mountpoint);
        debug!("plugins={}", config.plugins.as_deref().unwrap_or("<none>"));
        debug!(
            "fsync={}",
            if config.fsync { "enabled" } else { "disabled" }
        );
    }

    // Build mount options and ACL for fuser from parsed config
    let (fuse_options, acl) = build_fuse_mount_options(&config.fuse_options);

    // SELinux context= is consumed by config parsing (not passed to FUSE),
    // matching the C code's fuse_opt_parse template behavior.

    let foreground = config.foreground;

    // Configure multithreading
    // A fixed default, not one per CPU: a host runs ~150 mounts, and one
    // worker per CPU (88) made ~13k threads; a client that needs more says so.
    let n_threads = if config.threads > 0 {
        config.threads
    } else {
        DEFAULT_THREADS
    };

    let mut fuse_config = fuser::Config::default();
    fuse_config.mount_options = fuse_options;
    fuse_config.acl = acl;
    if cfg!(target_os = "android") {
        // Force single-thread on Android to comply with the fuser crate limits
        fuse_config.n_threads = Some(1);
    } else {
        // Keep multi-threaded behavior on standard GNU/Linux
        fuse_config.n_threads = Some(n_threads);
    }

    fuse_config.clone_fd = true;

    // lockfile=PATH: PATH.alive held from before the mount until this process
    // exits (the descriptor is inherited by the daemonized child and never
    // closed); PATH.busy is opened here: the daemon's own open file
    // description, OFD-write-locked while a handle is open (overlay::BusyLock);
    // callers query it with F_OFD_GETLK.
    let mut busy_fd = None;
    if let Some(path) = config.lockfile.clone() {
        use std::os::unix::fs::OpenOptionsExt;
        match take_mount_lock(&format!("{}.alive", path), 0o644) {
            Ok(fd) => std::mem::forget(fd),
            Err(e) => {
                error!(
                    "lockfile {}.alive: {}; not mounting {}",
                    path, e, mountpoint
                );
                std::process::exit(1);
            }
        }
        let busy_path = format!("{}.busy", path);
        match std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .mode(0o600)
            .custom_flags(libc::O_NOFOLLOW | libc::O_CLOEXEC)
            .open(&busy_path)
        {
            Ok(f) => busy_fd = Some(OwnedFd::from(f)),
            Err(e) => {
                error!("lockfile {}.busy: {}; not mounting {}", path, e, mountpoint);
                std::process::exit(1);
            }
        }
    }

    let notifier_lock = std::sync::Arc::new(std::sync::OnceLock::new());
    quota::init(config.max_upper_bytes, config.upperdir.as_deref());
    let fs = overlay::OverlayFs::new(
        config,
        layers,
        workdir_raw_fd,
        notifier_lock.clone(),
        overlay::BusyLock::new(busy_fd),
    );

    // Mount the filesystem (this creates the FUSE session and mounts)
    info!("mounting on {} with {} threads", mountpoint, n_threads);
    let session = match fuser::Session::new(fs, std::path::Path::new(&mountpoint), &fuse_config) {
        Ok(s) => s,
        Err(e) => {
            error!("mount failed: {}", e);
            std::process::exit(1);
        }
    };

    // Make the notifier available to the filesystem for cache invalidation.
    let _ = notifier_lock.set(session.notifier());
    // Our own copy of the connection's descriptor: when the session loop
    // ends, it tells whether the kernel already ended the connection.
    let fuse_fd = session.as_fd().try_clone_to_owned().ok();

    // Daemonize if not running in foreground (must happen before spawning threads)
    if !foreground {
        sys::process::daemonize();
    }

    // Register SIGUSR1 handler after daemonize (fork kills non-calling threads)
    setup_sigusr1();
    // Threads of our own start only now, for the same reason.
    quota::start();

    // Run the FUSE event loop (spawns worker threads internally)
    let bg = match session.spawn() {
        Ok(s) => s,
        Err(e) => {
            error!("session error: {}", e);
            std::process::exit(1);
        }
    };

    // The loop ends when the connection ends. When the kernel already ended
    // it (the filesystem was unmounted: fusermount3 -u, umount), the mount is
    // gone and the mountpoint may hold a NEWER mount; fuser's unmount on drop
    // (its is_mounted takes POLLERR for "mounted") would then unmount that
    // one by path: a mount made right after ours was unmounted vanished about
    // 1 in 100 cycles (tests/test-unmount-race.sh). So the daemon exits
    // without unmounting; it unmounts only a connection still alive.
    if !wait_session(bg, fuse_fd) {
        std::process::exit(1);
    }
}

/// Wait for the session loop of BG to end; exit at once (no unmount) when
/// the kernel already ended the connection, else return whether the loop
/// ended cleanly, after BG's mount was dropped (unmounted).
fn wait_session(bg: fuser::BackgroundSession, fuse_fd: Option<OwnedFd>) -> bool {
    let guard = bg.guard;
    let res = guard.join();
    let gone = fuse_fd
        .as_ref()
        .is_some_and(|fd| sys::io::fuse_connection_gone(fd.as_raw_fd()));
    let ok = matches!(res, Ok(Ok(())));
    if let Ok(Err(e)) = &res {
        error!("session error: {}", e);
    } else if res.is_err() {
        error!("session error: the filesystem thread panicked");
    }
    if gone {
        std::process::exit(if ok { 0 } else { 1 });
    }
    ok
}

fn build_fuse_mount_options(options: &[String]) -> (Vec<fuser::MountOption>, fuser::SessionACL) {
    let mut fuse_options = vec![fuser::MountOption::FSName("fuse-overlayfs".to_string())];
    let mut acl = fuser::SessionACL::Owner;

    for opt in options {
        match opt.as_str() {
            "default_permissions" => fuse_options.push(fuser::MountOption::DefaultPermissions),
            "allow_other" => acl = fuser::SessionACL::All,
            "allow_root" => acl = fuser::SessionACL::RootAndOwner,
            "auto_unmount" => fuse_options.push(fuser::MountOption::AutoUnmount),
            "ro" => fuse_options.push(fuser::MountOption::RO),
            "suid" => fuse_options.push(fuser::MountOption::Suid),
            "nosuid" => fuse_options.push(fuser::MountOption::NoSuid),
            "dev" => fuse_options.push(fuser::MountOption::Dev),
            "nodev" => fuse_options.push(fuser::MountOption::NoDev),
            "exec" => fuse_options.push(fuser::MountOption::Exec),
            "noexec" => fuse_options.push(fuser::MountOption::NoExec),
            "atime" => fuse_options.push(fuser::MountOption::Atime),
            "noatime" => fuse_options.push(fuser::MountOption::NoAtime),
            "diratime" => fuse_options.push(fuser::MountOption::CUSTOM("diratime".to_string())),
            "nodiratime" => fuse_options.push(fuser::MountOption::CUSTOM("nodiratime".to_string())),
            "debug" => fuse_options.push(fuser::MountOption::CUSTOM("debug".to_string())),
            other if other.starts_with("max_write=") => {
                fuse_options.push(fuser::MountOption::CUSTOM(other.to_string()));
            }
            other if other.starts_with("fsname=") => {
                // Already set FSName above, skip duplicate
            }
            other => {
                fuse_options.push(fuser::MountOption::CUSTOM(other.to_string()));
            }
        }
    }

    (fuse_options, acl)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn auto_unmount_is_forwarded_as_a_fuser_option() {
        let options = vec!["auto_unmount".to_string(), "allow_other".to_string()];
        let (mount_options, acl) = build_fuse_mount_options(&options);

        assert!(mount_options.contains(&fuser::MountOption::AutoUnmount));
        assert!(!mount_options.contains(&fuser::MountOption::CUSTOM("auto_unmount".to_string())));
        assert_eq!(acl, fuser::SessionACL::All);
    }
}

fn set_limits() {
    use rustix::process::{Resource, Rlimit, getrlimit, setrlimit};
    let rlim = getrlimit(Resource::Nofile);
    if let Some(hard) = rlim.maximum {
        if let Err(e) = setrlimit(
            Resource::Nofile,
            Rlimit {
                current: Some(hard),
                maximum: Some(hard),
            },
        ) {
            warn!("cannot set nofile rlimit: {}", e);
        }
    }
}

fn setup_sigusr1() {
    use signal_hook::consts::SIGUSR1;
    use signal_hook::iterator::Signals;
    use std::sync::atomic::Ordering;

    // Open a persistent log fd for SIGUSR1 output (survives daemonize).
    // Falls back to stderr (which may be /dev/null after daemonize).
    let log_fd = if let Ok(log_path) = std::env::var("FUSE_OVERLAYFS_DEBUG_LOG") {
        std::fs::OpenOptions::new()
            .create(true)
            .append(true)
            .open(&log_path)
            .map(|f| {
                use std::os::fd::IntoRawFd;
                f.into_raw_fd()
            })
            .unwrap_or(libc::STDERR_FILENO)
    } else {
        libc::STDERR_FILENO
    };

    let mut signals = match Signals::new([SIGUSR1]) {
        Ok(s) => s,
        Err(e) => {
            warn!("cannot register SIGUSR1 handler: {}", e);
            return;
        }
    };

    std::thread::spawn(move || {
        for _ in signals.forever() {
            let inodes = node::STAT_INODES.load(Ordering::Relaxed);
            let nodes = node::STAT_NODES.load(Ordering::Relaxed);
            let passthrough = node::STAT_PASSTHROUGH.load(Ordering::Relaxed);
            let msg = format!(
                "# INODES: {}\n# NODES: {}\n# PASSTHROUGH: {}\n",
                inodes,
                nodes,
                if passthrough { "enabled" } else { "disabled" }
            );
            let _ = unsafe { libc::write(log_fd, msg.as_ptr() as *const libc::c_void, msg.len()) };
        }
    });
}

fn check_writeable_proc() {
    let c_proc = std::ffi::CString::new("/proc").unwrap();
    let sfs = match sys::fs::statfs(&c_proc) {
        Ok(s) => s,
        Err(_) => {
            warn!("error stating /proc");
            return;
        }
    };

    const PROC_SUPER_MAGIC: i64 = 0x9fa0;
    if sfs.f_type as i64 != PROC_SUPER_MAGIC {
        warn!(
            "invalid file system type found on /proc: {}, expected {}",
            sfs.f_type, PROC_SUPER_MAGIC
        );
        return;
    }

    if let Ok(stvfs) = sys::fs::statvfs(&c_proc)
        && (stvfs.f_flag & libc::ST_RDONLY) != 0
    {
        warn!("/proc seems to be mounted as readonly, it can lead to unexpected failures");
    }
}
