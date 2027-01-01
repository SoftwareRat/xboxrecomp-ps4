/*
 * ps4_compat.h - Force-included OpenOrbis libc header compatibility shims.
 *
 * Works around known header quirks in OpenOrbis-PS4-Toolchain without
 * modifying the installed toolchain:
 *   1. OpenOrbis <signal.h> names the union member `__sa_sigaction` while
 *      defining `#define sa_sigaction __sa_handler.sa_sigaction`.
 *   2. FreeBSD/Orbis FIONREAD ioctl constant is missing from OpenOrbis headers.
 */
#ifndef XBOXRECOMP_PS4_COMPAT_H
#define XBOXRECOMP_PS4_COMPAT_H

#if defined(__ORBIS__) || defined(PS4)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

/* Fix OpenOrbis bits/alltypes.h bug: line 51 defines mode_t as 4-byte
 * unsigned int (shadowing line 184's 2-byte unsigned short), which shifts
 * struct stat's st_size by +8 bytes vs the real PS4 Orbis kernel! */
#ifndef __DEFINED_mode_t
typedef unsigned short mode_t;
#define __DEFINED_mode_t
#endif

#include <signal.h>
#ifndef _PS4KIT_SIGNAL_H
#if defined(sa_sigaction) && !defined(__PS4_KIT_OVERLAY__)
/* Only apply the raw OpenOrbis signal.h union workaround if not using ps4-kit libc-overlay */
#endif
#endif

#ifndef FIONREAD
#define FIONREAD 0x4004667F /* FreeBSD _IOR('f', 127, int) */
#endif
#ifndef F_DUPFD_CLOEXEC
#define F_DUPFD_CLOEXEC 17  /* FreeBSD F_DUPFD_CLOEXEC */
#endif

/* PS4 Orbis libc (libSceLibcInternal) has no working POSIX setenv/getenv
 * environment store; route all getenv/setenv/unsetenv calls to our thread-safe
 * in-memory environment table in ps4_host.c so env_default() and recomp_env()
 * work identically to desktop platforms. */
#include <stdlib.h>
#ifdef __cplusplus
extern "C" {
#endif
char *ps4_getenv(const char *name);
int   ps4_setenv(const char *name, const char *value, int overwrite);
int   ps4_unsetenv(const char *name);
#ifdef __cplusplus
}
#endif
#ifndef PS4_HOST_IMPL
#define getenv(n)          ps4_getenv(n)
#define setenv(n, v, o)    ps4_setenv((n), (v), (o))
#define unsetenv(n)        ps4_unsetenv(n)
#endif
#endif

#endif /* XBOXRECOMP_PS4_COMPAT_H */
