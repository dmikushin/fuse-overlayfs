#!/bin/bash
# Local QEMU integration runner: the VM form of the CI integration job
# (.github/workflows/cpp-test.yaml, job integration-test).
#
# Why a VM in addition to the container: the container emulation differs from
# a host in ways the tests notice -- /dev/shm noexec, small /tmp, missing
# /etc/subuid, no /lower /upper /mnt, mknod of char devices refused on an
# overlayfs upper.  The VM boots a real distribution image with a real ext4
# root and /tmp, a real tmpfs /dev/shm, both root and an unprivileged user,
# under explicit limits (RAM and a cgroup CPU quota), on a disposable qcow2
# overlay so the base image is never mutated.
#
# What it does:
#   1. builds the daemon inside the guest (the guest's toolchain and glibc;
#      a binary built on the host links against the host's newer glibc);
#   2. for each variant (ovl, noovl) runs the integration sequence of the CI
#      job: tests/test-*.sh, tests/unlink.sh, unionmount-testsuite,
#      containers/storage test_runner.bash, tests/unpriv.sh;
#   3. with --lowmem (default on) boots a second time with a smaller -m and
#      runs the test scripts minus the review tests (whose scratch is 4 GiB
#      in /dev/shm) to exercise allocation failure / OOM paths;
#   4. logs every stage to <logs>/<pass>/<stage>.log, prints per-stage
#      PASS/FAIL with durations and a totals line, and kills the VM process
#      by the PID it wrote in <run>/qemu.pid.
#
# The base image (QEMU_BASE_IMAGE, default ~/scratch/qemu/debian13.qcow2) is
# read-only: every boot is an overlay qcow2 backed by the prepared image,
# which is itself an overlay qcow2 backed by the base image.  The first run
# creates the prepared image (Debian 13 cloud image + test dependencies,
# containers/storage, unionmount-testsuite, /lower /upper /mnt, /tmp unmasked
# from tmpfs, warm ccache) and caches it at QEMU_PREPARED_IMAGE.
#
# Requirements on the host: qemu-system-x86_64, qemu-img, genisoimage, ssh,
# python3, /dev/kvm, and a user systemd manager for systemd-run --user (the
# CPU quota).  No sudo is used on the host.
#
# Usage:
#   tools/qemu-test.sh [--mem 2G] [--cpu-quota 200%] [--variants "ovl noovl"]
#                      [--lowmem|--no-lowmem] [--lowmem-mem 512M]
#                      [--logs DIR] [--stage-timeout SECONDS]
#
set -uo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)
SCRATCH=${FO_QEMU_SCRATCH:-$HOME/scratch/fuse-overlayfs/qemu}
BASE_IMAGE=${QEMU_BASE_IMAGE:-$HOME/scratch/qemu/debian13.qcow2}
BASE_URL=${QEMU_BASE_URL:-https://cloud.debian.org/images/cloud/trixie/latest/debian-13-genericcloud-amd64.qcow2}
BASE_VSIZE=${QEMU_BASE_VSIZE:-20G}
PREPARED=${QEMU_PREPARED_IMAGE:-$SCRATCH/base-prepared.qcow2}
SSH_KEY=${QEMU_SSH_KEY:-$HOME/scratch/qemu/id_ed25519}
VM_USER=${QEMU_VM_USER:-tester}

MEM=${QEMU_MEM:-2G}
LOWMEM_MEM=${QEMU_LOWMEM_MEM:-512M}
CPUS=${QEMU_CPUS:-4}
CPU_QUOTA=${QEMU_CPU_QUOTA:-200%}
BUILD_JOBS=${QEMU_BUILD_JOBS:-4}
STAGE_TIMEOUT=${QEMU_STAGE_TIMEOUT:-900}
BOOT_TIMEOUT=${QEMU_BOOT_TIMEOUT:-300}
POWEROFF_TIMEOUT=${QEMU_POWEROFF_TIMEOUT:-60}
VARIANTS=${QEMU_VARIANTS:-"ovl noovl"}
RUN_LOWMEM=1
LOWMEM_VARIANTS=${QEMU_LOWMEM_VARIANTS:-"ovl"}
SHM_SIZE=${QEMU_SHM_SIZE:-6G}
SWAP_SIZE=${QEMU_SWAP_SIZE:-4G}
LOGDIR=${QEMU_LOG_DIR:-}

while [ $# -gt 0 ]; do
    case "$1" in
        --mem) MEM=$2; shift 2;;
        --cpu-quota) CPU_QUOTA=$2; shift 2;;
        --variants) VARIANTS=$2; shift 2;;
        --lowmem) RUN_LOWMEM=1; shift;;
        --no-lowmem) RUN_LOWMEM=0; shift;;
        --lowmem-mem) LOWMEM_MEM=$2; shift 2;;
        --lowmem-variants) LOWMEM_VARIANTS=$2; shift 2;;
        --logs) LOGDIR=$2; shift 2;;
        --stage-timeout) STAGE_TIMEOUT=$2; shift 2;;
        --cpus) CPUS=$2; shift 2;;
        --base-image) BASE_IMAGE=$2; shift 2;;
        --prepared-image) PREPARED=$2; shift 2;;
        -h|--help) sed -n '2,48p' "$0"; exit 0;;
        *) echo "unknown argument: $1" >&2; exit 2;;
    esac
done

TS=$(date +%Y%m%d-%H%M%S)
[ -n "$LOGDIR" ] || LOGDIR="$SCRATCH/logs/$TS"
mkdir -p "$LOGDIR" "$(dirname "$PREPARED")"
LOGDIR=$(cd "$LOGDIR" && pwd)
SCRATCH=$(mkdir -p "$SCRATCH" && cd "$SCRATCH" && pwd)
PREPARED=$(cd "$(dirname "$PREPARED")" && pwd)/$(basename "$PREPARED")
SUMMARY="$LOGDIR/summary.tsv"
printf 'pass\tvariant\tkind\tstage\tresult\trc\tseconds\tlog\n' > "$SUMMARY"
say() { echo "$*" | tee -a "$LOGDIR/run.log"; }
die() { say "FATAL: $*"; exit 1; }

# --- cleanup by PID of the VM this script launched --------------------------
ACTIVE_DIR=
stop_active_vm() {
    local pidf pid i
    [ -n "$ACTIVE_DIR" ] || return 0
    pidf="$ACTIVE_DIR/qemu.pid"
    pid=$(cat "$pidf" 2>/dev/null)
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        kill -TERM "$pid" 2>/dev/null
        for i in $(seq 1 100); do kill -0 "$pid" 2>/dev/null || break; sleep 0.2; done
        if kill -0 "$pid" 2>/dev/null; then kill -KILL "$pid" 2>/dev/null; fi
    fi
    rm -f "$pidf"
    ACTIVE_DIR=
}
trap 'stop_active_vm' EXIT
trap 'stop_active_vm; exit 130' INT TERM

# --- helpers ----------------------------------------------------------------
mem_mb() {
    local v=${1^^}
    case "$v" in
        *G) echo $(( ${v%G} * 1024 ));;
        *M) echo $(( ${v%M} ));;
        *K) echo $(( ${v%K} / 1024 ));;
        *)  echo $(( v / 1024 / 1024 ));;
    esac
}
free_port() {
    python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()'
}
now() { date +%s.%N; }
elapsed() { python3 -c "print(f'{$2-$1:.1f}')"; }

SSH_OPTS=()
init_ssh_opts() {
    SSH_OPTS=(-i "$SSH_KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
              -o LogLevel=ERROR -o ConnectTimeout=10 -o BatchMode=yes
              -o ControlMaster=no -o ControlPath=none -p "$PORT")
}
gssh() { ssh "${SSH_OPTS[@]}" "$VM_USER@127.0.0.1" "$@"; }
# root command with a script on stdin (no quoting pitfalls); variant env.
# usage: remote_root VARIANT OUTLOG < script
remote_root() {
    local variant=$1 out=$2
    local args=(sudo -n)
    if [ "$variant" = noovl ]; then
        args+=(env FUSE_OVERLAYFS_DISABLE_OVL_WHITEOUT=1)
    fi
    args+=(timeout -k 10 "$STAGE_TIMEOUT" bash -s)
    ssh "${SSH_OPTS[@]}" "$VM_USER@127.0.0.1" "${args[@]}" >"$out" 2>&1
}

# --- base and prepared images ----------------------------------------------
ensure_base_image() {
    if [ ! -f "$BASE_IMAGE" ]; then
        say "downloading base image $BASE_URL -> $BASE_IMAGE"
        mkdir -p "$(dirname "$BASE_IMAGE")"
        curl -fL --retry 3 -o "$BASE_IMAGE.tmp" "$BASE_URL" || die "download failed"
        mv "$BASE_IMAGE.tmp" "$BASE_IMAGE"
    fi
    local vsize
    vsize=$(qemu-img info --output=json "$BASE_IMAGE" | python3 -c 'import json,sys; print(json.load(sys.stdin)["virtual-size"])')
    local want
    want=$(mem_mb "$BASE_VSIZE")
    if [ $(( vsize / 1024 / 1024 )) -lt "$want" ]; then
        say "resizing base image $BASE_IMAGE to $BASE_VSIZE ($vsize bytes -> $((want*1024*1024)))"
        qemu-img resize "$BASE_IMAGE" "$BASE_VSIZE" >/dev/null || die "resize failed"
    fi
    BASE_IMAGE=$(readlink -f "$BASE_IMAGE")
}

start_vm() { # DIR MEMORY BACKING [SEED_ISO]
    local dir=$1 memory=$2 backing=$3 seed=${4:-}
    PORT=$(free_port)
    init_ssh_opts
    rm -f "$dir/disk.qcow2" "$dir/qemu.pid" "$dir/console.log"
    qemu-img create -q -f qcow2 -F qcow2 -b "$backing" "$dir/disk.qcow2" || die "overlay create failed"
    local q=(qemu-system-x86_64 -enable-kvm -cpu host -smp "$CPUS" -m "$memory"
             -drive "file=$dir/disk.qcow2,if=virtio,cache=unsafe"
             -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$PORT-:22"
             -device virtio-net-pci,netdev=n0
             -display none -serial "file:$dir/console.log"
             -pidfile "$dir/qemu.pid")
    if [ -n "$seed" ]; then
        q+=(-drive "file=$seed,media=cdrom,readonly=on")
    fi
    ACTIVE_DIR=$dir
    if [ "$CPU_QUOTA" != off ]; then
        command -v systemd-run >/dev/null || die "systemd-run not found (CPU quota); set QEMU_CPU_QUOTA=off to skip"
        setsid nohup systemd-run --user --scope --collect --quiet \
            --unit="fo-qemu-$PORT" -p "CPUQuota=$CPU_QUOTA" -- "${q[@]}" \
            >"$dir/qemu.out" 2>&1 < /dev/null &
    else
        setsid nohup "${q[@]}" >"$dir/qemu.out" 2>&1 < /dev/null &
    fi
    local i
    for i in $(seq 1 50); do [ -s "$dir/qemu.pid" ] && break; sleep 0.1; done
    [ -s "$dir/qemu.pid" ] || { cat "$dir/qemu.out" >&2; die "qemu did not write a pidfile"; }
    say "vm[$dir] started: pid=$(cat "$dir/qemu.pid") mem=$memory cpus=$CPUS quota=$CPU_QUOTA ssh=127.0.0.1:$PORT"
}

wait_vm() { # DIR
    local dir=$1 deadline=$((SECONDS + BOOT_TIMEOUT))
    local pid
    pid=$(cat "$dir/qemu.pid")
    while [ $SECONDS -lt $deadline ]; do
        if ! kill -0 "$pid" 2>/dev/null; then
            say "vm[$dir] died during boot; console tail:"
            tail -20 "$dir/console.log" | tee -a "$LOGDIR/run.log"
            return 1
        fi
        if gssh true 2>/dev/null; then
            # cloud-init must have finished before we touch the system
            if gssh 'test -f /var/lib/cloud/instance/boot-finished' 2>/dev/null ||
               gssh 'cloud-init status 2>/dev/null | grep -q "status: done"' 2>/dev/null; then
                return 0
            fi
        fi
        sleep 1
    done
    say "vm[$dir] ssh/cloud-init did not come up within ${BOOT_TIMEOUT}s; console tail:"
    tail -20 "$dir/console.log" | tee -a "$LOGDIR/run.log"
    return 1
}

poweroff_vm() { # DIR [keep]
    local dir=$1 keep=${2:-} pid i
    pid=$(cat "$dir/qemu.pid" 2>/dev/null)
    gssh 'sudo -n poweroff' >/dev/null 2>&1
    for i in $(seq 1 $((POWEROFF_TIMEOUT * 5))); do
        if [ -z "$pid" ] || ! kill -0 "$pid" 2>/dev/null; then break; fi
        sleep 0.2
    done
    stop_active_vm
    if [ "$keep" != keep ]; then rm -f "$dir/disk.qcow2"; fi
}

provision_script() {
cat <<'EOF'
set -e
export DEBIAN_FRONTEND=noninteractive
# /tmp must be a real directory on the ext4 root, not Debian's tmpfs /tmp
systemctl mask tmp.mount
systemctl daemon-reload
apt-get update -q
apt-get install -q -y cmake ninja-build g++ gcc make ccache git ca-certificates \
    attr acl libcap2-bin fuse3 strace uidmap podman python3 python3-setuptools golang-go \
    libdevmapper-dev btrfs-progs libbtrfs-dev go-md2man parallel wget \
    pkg-config e2fsprogs fuse2fs bats
mkdir -p /lower /upper /mnt /root/go/src/github.com/containers
git clone --depth=1 https://github.com/containers/storage /root/go/src/github.com/containers/storage
sed -i -e 's|^AUTOTAGS.*$|AUTOTAGS := exclude_graphdriver_devicemapper exclude_graphdriver_btrfs no_libsubid|' \
    /root/go/src/github.com/containers/storage/Makefile
make -C /root/go/src/github.com/containers/storage GOPATH=/root/go GO111MODULE=on containers-storage
install -m 0755 /root/go/src/github.com/containers/storage/containers-storage /usr/local/bin/
git clone https://github.com/amir73il/unionmount-testsuite /unionmount-testsuite
echo PROVISION_OK
EOF
}

copy_source_tar() { # remote dir
    local rdir=$1
    tar -C "$REPO" --exclude=.git --exclude=build --exclude='build-*' \
        --exclude=.cargo --exclude=target -cf - . |
        gssh "sudo sh -c 'rm -rf $rdir && mkdir -p $rdir && tar -xf - -C $rdir'"
}

build_script() {
cat <<EOF
set -e
export PATH=/usr/local/bin:\$PATH
cd /root/ws
cmake --preset default
cmake --build --preset default -j $BUILD_JOBS
install -m 0755 build/fuse-overlayfs /usr/local/bin/fuse-overlayfs
install -m 0755 build/fuse-overlayfs /usr/bin/fuse-overlayfs
install -m 0755 build/fuse-overlayfs /sbin/fuse-overlayfs
command -v fuse-overlayfs
fuse-overlayfs --version
EOF
}

prepare_image() {
    say "no prepared image at $PREPARED; provisioning one from $BASE_IMAGE (once, cached)"
    local pdir="$SCRATCH/prep.$TS.$$"
    mkdir -p "$pdir"
    if [ ! -f "$SSH_KEY" ]; then
        mkdir -p "$(dirname "$SSH_KEY")"
        ssh-keygen -t ed25519 -N '' -f "$SSH_KEY" >/dev/null || die "ssh-keygen failed"
    fi
    local pub
    pub=$(cat "$SSH_KEY.pub")
    cat > "$pdir/user-data" <<EOF
#cloud-config
users:
  - name: $VM_USER
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    ssh_authorized_keys:
      - $pub
EOF
    printf 'instance-id: fo-qemu-prep-%s\nlocal-hostname: fo-guest\n' "$TS" > "$pdir/meta-data"
    genisoimage -quiet -output "$pdir/seed.iso" -volid cidata -joliet -rock \
        "$pdir/user-data" "$pdir/meta-data" || die "genisoimage failed"
    start_vm "$pdir" "$MEM" "$BASE_IMAGE" "$pdir/seed.iso"
    wait_vm "$pdir" || die "prepared image: boot failed"
    local t0
    t0=$(now)
    gssh 'sudo -n bash -s' < <(echo "export DEBIAN_FRONTEND=noninteractive"; provision_script) \
        > "$pdir/provision.log" 2>&1
    local rc=$?
    say "provision rc=$rc seconds=$(elapsed "$t0" "$(now)") log=$pdir/provision.log"
    [ $rc -eq 0 ] || { tail -20 "$pdir/provision.log" | tee -a "$LOGDIR/run.log"; die "provisioning failed"; }
    # warm the compiler cache with the current tree
    copy_source_tar /root/ws >/dev/null || die "source copy for ccache warm failed"
    t0=$(now)
    gssh 'sudo -n bash -s' < <(build_script) > "$pdir/warm-build.log" 2>&1
    rc=$?
    say "ccache warm build rc=$rc seconds=$(elapsed "$t0" "$(now)") log=$pdir/warm-build.log"
    [ $rc -eq 0 ] || { tail -20 "$pdir/warm-build.log" | tee -a "$LOGDIR/run.log"; die "warm build failed"; }
    gssh 'sudo -n rm -rf /root/ws /swapfile' >/dev/null 2>&1
    poweroff_vm "$pdir" keep
    [ -f "$pdir/disk.qcow2" ] || die "prepared disk missing"
    mv "$pdir/disk.qcow2" "$PREPARED.tmp"
    mv "$PREPARED.tmp" "$PREPARED"
    rm -rf "$pdir"
    say "prepared image saved at $PREPARED"
}

# --- stage runner -----------------------------------------------------------
record() { # pass variant kind stage result rc seconds logfile
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$4" "$5" "$6" "$7" "$8" >> "$SUMMARY"
}

run_stage() { # pass variant stage logname [timeout]
    local pass=$1 variant=$2 stage=$3 logname=$4
    local logfile="$LOGDIR/$pass/$logname.log"
    local t0 t1 rc result attempt=1
    t0=$(now)
    while :; do
        remote_root "$variant" "$logfile"
        rc=$?
        # A guest that has just finished swapping through a 4 GiB /dev/shm
        # scratch (test-review-1) can take more than the ConnectTimeout to
        # answer ssh; ssh exits 255 before the stage starts.  Retry only that
        # transport failure, never a test's own exit status.
        if [ $rc -eq 255 ] && [ $attempt -lt 3 ] &&
           grep -qE "Connection timed out during banner exchange|kex_exchange_identification|ssh: connect to host|Connection refused|Connection reset by peer|Broken pipe" "$logfile"; then
            say "retrying $stage on $variant after ssh transport failure (attempt $attempt)"
            attempt=$((attempt + 1))
            sleep 2
            continue
        fi
        break
    done
    t1=$(now)
    if [ $rc -eq 0 ]; then result=PASS; else result=FAIL; fi
    record "$pass" "$variant" test "$stage" "$result" "$rc" "$(elapsed "$t0" "$t1")" "$logfile"
    printf '%-4s %-6s %-9s %s (%ss)\n' "$result" "$pass" "$variant" "$stage" "$(elapsed "$t0" "$t1")" | tee -a "$LOGDIR/run.log"
    return $rc
}

guest_env_script() { # pass MEMVAR
    local pass=$1 memmb=$2
    cat <<EOF
set -e
echo "=== guest: \$(. /etc/os-release; echo \$PRETTY_NAME) kernel=\$(uname -r) uid=\$(id -u) nproc=\$(nproc)"
echo "rootfs type: \$(findmnt -no FSTYPE /)  tmp type: \$(findmnt -no FSTYPE -T /tmp)"
echo "memory:"; free -m | sed 's/^/  /'
echo "mounts: \$(mount | grep -E ' on / | on /tmp | on /dev/shm ' | tr '\n' ';')"
root_t=\$(findmnt -no FSTYPE /); tmp_t=\$(findmnt -no FSTYPE -T /tmp)
[ "\$root_t" = ext4 ] || { echo "ENV-FAIL: root filesystem is \$root_t, not ext4"; exit 1; }
[ "\$tmp_t" = ext4 ] || { echo "ENV-FAIL: /tmp filesystem is \$tmp_t, not ext4"; exit 1; }
[ -d /lower ] && [ -d /upper ] && [ -d /mnt ] || { echo "ENV-FAIL: /lower /upper /mnt missing"; exit 1; }
ls -ld /lower /upper /mnt /tmp /dev/shm
if [ "$pass" = main ] && [ $memmb -le 4096 ]; then
    # A 2 GiB guest cannot hold test-review-1's 4 GiB /dev/shm scratch; give
    # the guest disk swap and a larger tmpfs cap so the scratch fits, as it
    # does on a CI runner with 16 GiB RAM.  The low-memory pass skips this on
    # purpose: there the point is to exercise allocation failure, not swap.
    swapon --show=NAME --noheadings | grep -q . || {
        fallocate -l $SWAP_SIZE /swapfile && chmod 600 /swapfile && mkswap -q /swapfile && swapon /swapfile
    }
    mount -o remount,size=$SHM_SIZE /dev/shm
fi
echo "shm: \$(df -hT /dev/shm | tail -1)"
echo "swap: \$(swapon --show --noheadings 2>/dev/null | tr '\n' ';')"
EOF
}

run_variant() { # pass variant memory
    local pass=$1 variant=$2 memory=$3
    local dir="$LOGDIR/$pass"
    mkdir -p "$dir"
    local memmb
    memmb=$(mem_mb "$memory")
    say "=== pass=$pass variant=$variant mem=$memory"
    start_vm "$dir" "$memory" "$PREPARED"
    if ! wait_vm "$dir"; then
        record "$pass" "$variant" boot boot FAIL 1 0 "$dir/console.log"
        return 1
    fi

    # environment check + per-boot setup (swap/shm for the normal pass)
    guest_env_script "$pass" "$memmb" > "$dir/env-script.sh"
    if ! remote_root "$variant" "$dir/env.log" < "$dir/env-script.sh"; then
        say "environment check failed for $pass/$variant: see $dir/env.log"
        cat "$dir/env.log" | tee -a "$LOGDIR/run.log"
        record "$pass" "$variant" env env FAIL 1 0 "$dir/env.log"
        poweroff_vm "$dir"
        return 1
    fi

    # copy source and build the daemon inside the guest.  The low-memory pass
    # reuses the binary built by the main pass when one is present: g++ needs
    # more than 512 MiB to compile jemalloc's ctl.c, and the low-memory pass is
    # about the daemon's behaviour under memory pressure, not the compiler's.
    local t0 t1 rc result
    t0=$(now)
    if ! copy_source_tar /root/ws; then
        record "$pass" "$variant" build build FAIL 1 0 "$dir/build.log"
        poweroff_vm "$dir"
        return 1
    fi
    if [ "$pass" = lowmem ] && [ -s "$LOGDIR/fuse-overlayfs.bin" ]; then
        gssh 'sudo -n tee /usr/local/bin/fuse-overlayfs >/dev/null' < "$LOGDIR/fuse-overlayfs.bin"
        rc=$?
        if [ $rc -eq 0 ]; then
            gssh 'sudo -n sh -c "chmod 755 /usr/local/bin/fuse-overlayfs && cp /usr/local/bin/fuse-overlayfs /usr/bin/fuse-overlayfs && cp /usr/local/bin/fuse-overlayfs /sbin/fuse-overlayfs && command -v fuse-overlayfs && fuse-overlayfs --version"' > "$dir/build.log" 2>&1
            rc=$?
        fi
    else
        gssh 'sudo -n bash -s' < <(build_script) > "$dir/build.log" 2>&1
        rc=$?
        if [ $rc -eq 0 ] && [ ! -s "$LOGDIR/fuse-overlayfs.bin" ]; then
            gssh 'sudo -n cat /usr/local/bin/fuse-overlayfs' > "$LOGDIR/fuse-overlayfs.bin" || true
        fi
    fi
    t1=$(now)
    if [ $rc -eq 0 ]; then result=PASS; else result=FAIL; fi
    record "$pass" "$variant" build build "$result" "$rc" "$(elapsed "$t0" "$t1")" "$dir/build.log"
    printf '%-4s %-6s %-9s %s (%ss)\n' "$result" "$pass" "$variant" build "$(elapsed "$t0" "$t1")" | tee -a "$LOGDIR/run.log"
    if [ $rc -ne 0 ]; then
        tail -20 "$dir/build.log" | tee -a "$LOGDIR/run.log"
        poweroff_vm "$dir"
        return 1
    fi

    # prepare the unprivileged user's copy of the tests
    gssh "sudo -n sh -c 'rm -rf /home/$VM_USER/ws && mkdir -p /home/$VM_USER/ws &&
        cp -a /root/ws/tests /root/ws/fuse-overlayfs.1.md /home/$VM_USER/ws/ &&
        chown -R $VM_USER:$VM_USER /home/$VM_USER/ws'" >> "$dir/env.log" 2>&1

    # --- the CI integration sequence ---------------------------------------
    local tests t
    mapfile -t tests < <(cd "$REPO" && ls tests/test-*.sh | sort)
    if [ "$pass" = lowmem ]; then
        local filtered=()
        for t in "${tests[@]}"; do
            case "$t" in
                tests/test-review-*) continue;;  # 4 GiB /dev/shm scratch
            esac
            filtered+=("$t")
        done
        tests=("${filtered[@]}")
    fi
    for t in "${tests[@]}"; do
        printf 'cd /root/ws\nbash %s\n' "$t" |
            run_stage "$pass" "$variant" "$t" "$(basename "$t" .sh)" || true
    done
    if [ "$pass" = lowmem ]; then
        # low-memory pass: the test scripts only; record what the kernel said
        gssh 'sudo -n dmesg | grep -iE "oom|out of memory|allocation failure" | tail -20' \
            > "$dir/dmesg-oom.log" 2>&1 || true
        if [ -s "$dir/dmesg-oom.log" ]; then
            say "lowmem $variant: kernel OOM/allocation lines: $(wc -l < "$dir/dmesg-oom.log") (see $dir/dmesg-oom.log)"
        else
            say "lowmem $variant: no kernel OOM/allocation lines"
        fi
        poweroff_vm "$dir"
        return 0
    fi

    printf 'cd /root/ws\nbash tests/unlink.sh\n' |
        run_stage "$pass" "$variant" "tests/unlink.sh" "unlink.sh" || true
    # unionmount-testsuite tears its /lower mount down right after unmounting
    # the union; the daemonized daemon may still be exiting with references
    # there, and umount /lower then fails "target is busy" (measured once in
    # the noovl pass of run 20261215-173136 after every test passed).  Retry
    # only that teardown error, at most 3 times, and log the retry.
    cat <<'UMOUNT' |
cd /unionmount-testsuite || exit 1
out=/tmp/unionmount.out.$$
for try in 1 2 3; do
    if unshare -m ./run --ov --fuse=fuse-overlayfs --xdev >"$out" 2>&1; then
        cat "$out"; rm -f "$out"; exit 0
    fi
    rc=$?
    cat "$out"
    if grep -q "Command failed: umount /lower" "$out" && [ "$try" -lt 3 ]; then
        echo "unionmount: retrying after teardown race (umount /lower busy, attempt $try)" >&2
        rm -f "$out"
        continue
    fi
    rm -f "$out"
    exit $rc
done
UMOUNT
        run_stage "$pass" "$variant" "unionmount-testsuite" "unionmount" || true
    printf 'cd /root/go/src/github.com/containers/storage/tests\nJOBS=1 STORAGE_OPTION=overlay.mount_program=/sbin/fuse-overlayfs STORAGE_DRIVER=overlay unshare -m ./test_runner.bash\n' |
        run_stage "$pass" "$variant" "containers/storage test_runner.bash" "storage" || true
    local upenv=""
    [ "$variant" = noovl ] && upenv="FUSE_OVERLAYFS_DISABLE_OVL_WHITEOUT=1"
    printf 'cd /home/%s/ws\nrunuser -u %s -- env HOME=/home/%s PATH=/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin %s sh tests/unpriv.sh\n' \
        "$VM_USER" "$VM_USER" "$VM_USER" "$upenv" |
        run_stage "$pass" "$variant" "tests/unpriv.sh" "unpriv" || true

    # per-stage dmesg notes for any daemon crash reports
    gssh 'sudo -n dmesg | grep -iE "fuse|oom" | tail -20' > "$dir/dmesg.log" 2>&1 || true
    poweroff_vm "$dir"
    return 0
}

# --- main -------------------------------------------------------------------
for bin in qemu-system-x86_64 qemu-img ssh python3; do
    command -v "$bin" >/dev/null || die "missing host tool: $bin"
done
[ -r /dev/kvm ] || die "/dev/kvm is not accessible (KVM required)"
ensure_base_image
mkdir -p "$SCRATCH"
if [ ! -f "$PREPARED" ]; then
    command -v genisoimage >/dev/null || die "genisoimage required to provision the prepared image"
    prepare_image
fi

say "logs: $LOGDIR"
say "base=$BASE_IMAGE prepared=$PREPARED mem=$MEM cpus=$CPUS cpu-quota=$CPU_QUOTA"

for variant in $VARIANTS; do
    run_variant main "$variant" "$MEM"
done
if [ "$RUN_LOWMEM" = 1 ]; then
    for variant in $LOWMEM_VARIANTS; do
        run_variant lowmem "$variant" "$LOWMEM_MEM"
    done
fi

# --- totals -----------------------------------------------------------------
{
    echo
    echo "=== totals (logs in $LOGDIR)"
    python3 - "$SUMMARY" <<'PY'
import sys
from collections import OrderedDict
rows = [l.rstrip("\n").split("\t") for l in open(sys.argv[1])][1:]
by = OrderedDict()
other = []
for p, variant, kind, stage, result, rc, secs, log in rows:
    if kind != "test":
        other.append((p, variant, kind, result, secs)); continue
    key = (p, variant)
    d = by.setdefault(key, [0, 0])
    if result == "PASS": d[0] += 1
    else: d[1] += 1
tot = tp = tf = 0
for (p, variant), (ps, fl) in by.items():
    print(f"  {p:<6} {variant:<6} total={ps+fl} passed={ps} failed={fl}")
    tot += ps + fl; tp += ps; tf += fl
for p, variant, kind, result, secs in other:
    print(f"  {p:<6} {variant:<6} {kind} {result} ({secs}s)")
print(f"TOTAL stages={tot} passed={tp} failed={tf}")
PY
} | tee -a "$LOGDIR/run.log"

# exit nonzero on any failed stage
if awk -F'\t' 'NR>1 && $5!="PASS"{found=1} END{exit !found}' "$SUMMARY"; then
    exit 1
fi
exit 0
