/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_ERRNO_H
#define DYAD_ERRNO_H

#include <uapi/dyad/types.h>

#define EPERM        DYAD_EPERM
#define ENOENT       DYAD_ENOENT
#define ESRCH        DYAD_ESRCH
#define EINTR        DYAD_EINTR
#define EIO          DYAD_EIO
#define ENXIO        DYAD_ENXIO
#define E2BIG        DYAD_E2BIG
#define ENOEXEC      DYAD_ENOEXEC
#define EBADF        DYAD_EBADF
#define ECHILD       DYAD_ECHILD
#define EAGAIN       DYAD_EAGAIN
#define ENOMEM       DYAD_ENOMEM
#define EACCES       DYAD_EACCES
#define EFAULT       DYAD_EFAULT
#define EBUSY        DYAD_EBUSY
#define EEXIST       DYAD_EEXIST
#define EXDEV        DYAD_EXDEV
#define ENODEV       DYAD_ENODEV
#define ENOTDIR      DYAD_ENOTDIR
#define EISDIR       DYAD_EISDIR
#define EINVAL       DYAD_EINVAL
#define ENFILE       DYAD_ENFILE
#define EMFILE       DYAD_EMFILE
#define ENOTTY       DYAD_ENOTTY
#define EFBIG        DYAD_EFBIG
#define ENOSPC       DYAD_ENOSPC
#define ESPIPE       DYAD_ESPIPE
#define EROFS        DYAD_EROFS
#define EPIPE        DYAD_EPIPE
#define ERANGE       DYAD_ERANGE
#define ENOMSG       DYAD_ENOMSG
#define EDEADLK      DYAD_EDEADLK
#define ENODATA      DYAD_ENODATA
#define ETIME        DYAD_ETIME
#define EPROTO       DYAD_EPROTO
#define EBADMSG      DYAD_EBADMSG
#define ENOSYS       DYAD_ENOSYS
#define ENOTEMPTY    DYAD_ENOTEMPTY
#define ENAMETOOLONG DYAD_ENAMETOOLONG
#define EOPNOTSUPP   DYAD_EOPNOTSUPP
#define ECONNRESET   DYAD_ECONNRESET
#define ENOBUFS      DYAD_ENOBUFS
#define ETIMEDOUT    DYAD_ETIMEDOUT
#define EHOSTUNREACH DYAD_EHOSTUNREACH
#define EINPROGRESS  DYAD_EINPROGRESS
#define EALREADY     DYAD_EALREADY
#define EILSEQ       DYAD_EILSEQ
#define EOVERFLOW    DYAD_EOVERFLOW
#define ECANCELED    DYAD_ECANCELED

#endif
