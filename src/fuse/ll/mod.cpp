// SPDX-License-Identifier: GPL-2.0-or-later
//
// fuser 0.17 ll/mod.rs: the out-of-line definitions of the module's constants.
// The values are the errno numbers of <errno.h>, which fuser's `errno!` macro
// also takes from libc (ll/mod.rs 39-46).

#include "fuse/ll/mod.hpp"

#include <cerrno>

namespace ovl::fuse::ll {

// fuser: the Errno constants, in ll/mod.rs order. A class static data member of
// class type needs a definition like this one; the name carries the trailing
// underscore because <errno.h> defines the bare names as macros.
const Errno Errno::EPERM_{EPERM};
const Errno Errno::ENOENT_{ENOENT};
const Errno Errno::ESRCH_{ESRCH};
const Errno Errno::EINTR_{EINTR};
const Errno Errno::EIO_{EIO};
const Errno Errno::ENXIO_{ENXIO};
const Errno Errno::E2BIG_{E2BIG};
const Errno Errno::ENOEXEC_{ENOEXEC};
const Errno Errno::EBADF_{EBADF};
const Errno Errno::ECHILD_{ECHILD};
const Errno Errno::EAGAIN_{EAGAIN};
const Errno Errno::ENOMEM_{ENOMEM};
const Errno Errno::EACCES_{EACCES};
const Errno Errno::EFAULT_{EFAULT};
const Errno Errno::ENOTBLK_{ENOTBLK};
const Errno Errno::EBUSY_{EBUSY};
const Errno Errno::EEXIST_{EEXIST};
const Errno Errno::EXDEV_{EXDEV};
const Errno Errno::ENODEV_{ENODEV};
const Errno Errno::ENOTDIR_{ENOTDIR};
const Errno Errno::EISDIR_{EISDIR};
const Errno Errno::EINVAL_{EINVAL};
const Errno Errno::ENFILE_{ENFILE};
const Errno Errno::EMFILE_{EMFILE};
const Errno Errno::ENOTTY_{ENOTTY};
const Errno Errno::ETXTBSY_{ETXTBSY};
const Errno Errno::EFBIG_{EFBIG};
const Errno Errno::ENOSPC_{ENOSPC};
const Errno Errno::ESPIPE_{ESPIPE};
const Errno Errno::EROFS_{EROFS};
const Errno Errno::EMLINK_{EMLINK};
const Errno Errno::EPIPE_{EPIPE};
const Errno Errno::EDOM_{EDOM};
const Errno Errno::ERANGE_{ERANGE};
const Errno Errno::EDEADLK_{EDEADLK};
const Errno Errno::ENAMETOOLONG_{ENAMETOOLONG};
const Errno Errno::ENOLCK_{ENOLCK};
const Errno Errno::ENOSYS_{ENOSYS};
const Errno Errno::ENOTEMPTY_{ENOTEMPTY};
const Errno Errno::ELOOP_{ELOOP};
const Errno Errno::EWOULDBLOCK_{EWOULDBLOCK};
const Errno Errno::ENOMSG_{ENOMSG};
const Errno Errno::EIDRM_{EIDRM};
const Errno Errno::EREMOTE_{EREMOTE};
const Errno Errno::ENOLINK_{ENOLINK};
const Errno Errno::EPROTO_{EPROTO};
const Errno Errno::EMULTIHOP_{EMULTIHOP};
const Errno Errno::EBADMSG_{EBADMSG};
const Errno Errno::EOVERFLOW_{EOVERFLOW};
const Errno Errno::EILSEQ_{EILSEQ};
const Errno Errno::EUSERS_{EUSERS};
const Errno Errno::ENOTSOCK_{ENOTSOCK};
const Errno Errno::EDESTADDRREQ_{EDESTADDRREQ};
const Errno Errno::EMSGSIZE_{EMSGSIZE};
const Errno Errno::EPROTOTYPE_{EPROTOTYPE};
const Errno Errno::ENOPROTOOPT_{ENOPROTOOPT};
const Errno Errno::EPROTONOSUPPORT_{EPROTONOSUPPORT};
const Errno Errno::ESOCKTNOSUPPORT_{ESOCKTNOSUPPORT};
const Errno Errno::EOPNOTSUPP_{EOPNOTSUPP};
const Errno Errno::EPFNOSUPPORT_{EPFNOSUPPORT};
const Errno Errno::EAFNOSUPPORT_{EAFNOSUPPORT};
const Errno Errno::EADDRINUSE_{EADDRINUSE};
const Errno Errno::EADDRNOTAVAIL_{EADDRNOTAVAIL};
const Errno Errno::ENETDOWN_{ENETDOWN};
const Errno Errno::ENETUNREACH_{ENETUNREACH};
const Errno Errno::ENETRESET_{ENETRESET};
const Errno Errno::ECONNABORTED_{ECONNABORTED};
const Errno Errno::ECONNRESET_{ECONNRESET};
const Errno Errno::ENOBUFS_{ENOBUFS};
const Errno Errno::EISCONN_{EISCONN};
const Errno Errno::ENOTCONN_{ENOTCONN};
const Errno Errno::ESHUTDOWN_{ESHUTDOWN};
const Errno Errno::ETOOMANYREFS_{ETOOMANYREFS};
const Errno Errno::ETIMEDOUT_{ETIMEDOUT};
const Errno Errno::ECONNREFUSED_{ECONNREFUSED};
const Errno Errno::EHOSTDOWN_{EHOSTDOWN};
const Errno Errno::EHOSTUNREACH_{EHOSTUNREACH};
const Errno Errno::EALREADY_{EALREADY};
const Errno Errno::EINPROGRESS_{EINPROGRESS};
const Errno Errno::ESTALE_{ESTALE};
const Errno Errno::EDQUOT_{EDQUOT};
const Errno Errno::ECANCELED_{ECANCELED};
const Errno Errno::EOWNERDEAD_{EOWNERDEAD};
const Errno Errno::ENOTRECOVERABLE_{ENOTRECOVERABLE};
const Errno Errno::ENOTSUP_{ENOTSUP};
const Errno Errno::ENODATA_{ENODATA};
// fuser: pub const NO_XATTR: Errno = Self::ENODATA; (the no_xattr_doc! note)
const Errno Errno::NO_XATTR_{ENODATA};

// fuser: TimeOrNow::Now and the SpecificTime selector value.
const TimeOrNow TimeOrNow::Now{};
const TimeOrNow::NowTag TimeOrNow::SpecificTime{};

} // namespace ovl::fuse::ll
