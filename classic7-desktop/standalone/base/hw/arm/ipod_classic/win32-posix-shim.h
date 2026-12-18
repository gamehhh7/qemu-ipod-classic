/*
 * win32-posix-shim.h — MINIMAL Windows portability shim for building
 * qemu-ipod-classic @1c33be87 natively with MinGW-w64.
 *
 * The fork is developed under WSL/Linux; two POSIX calls used by its host-side
 * audio HLE (ipod_classic_hle_audio.c) are unavailable in mingw-w64 headers:
 *   pread()    -> _lseeki64 + _read   (offset-preserving read; NOT thread-safe
 *                                      against concurrent seeks on the same fd,
 *                                      fine for this single-reader use)
 *   mkstemps() -> brute-force O_CREAT|O_EXCL with random middle (BSD semantics:
 *                                      template "XXXXXX<suffix>", suffixlen kept)
 * This file is included ONLY under #ifdef _WIN32 and changes no behavior on
 * Linux. Recorded in scripts/windows-build-fixups.md with exact file/line.
 */
#ifndef WIN32_POSIX_SHIM_H
#define WIN32_POSIX_SHIM_H
#ifdef _WIN32

#include <io.h>
#include <fcntl.h>
#include <share.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

static inline ssize_t win32_shim_pread(int fd, void *buf, size_t count,
                                       long long offset)
{
    if (_lseeki64(fd, offset, SEEK_SET) < 0) {
        return -1;
    }
    return _read(fd, buf, (unsigned int)count);
}
#define pread(fd, buf, count, off) win32_shim_pread(fd, buf, count, off)

static inline int win32_shim_mkstemps(char *tmpl, int suffixlen)
{
    size_t len = strlen(tmpl);
    if (len < (size_t)suffixlen + 6) {
        errno = EINVAL;
        return -1;
    }
    char *xxxxxx = tmpl + len - suffixlen - 6;
    for (int tries = 0; tries < 100000; tries++) {
        for (int i = 0; i < 6; i++) {
            xxxxxx[i] = 'A' + (rand() % 26);
        }
        int fd = -1;
        if (_sopen_s(&fd, tmpl, _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY,
                     _SH_DENYNO, _S_IREAD | _S_IWRITE) == 0 && fd >= 0) {
            return fd;
        }
    }
    errno = EEXIST;
    return -1;
}
#define mkstemps(tmpl, suffixlen) win32_shim_mkstemps(tmpl, suffixlen)

#endif /* _WIN32 */
#endif /* WIN32_POSIX_SHIM_H */
