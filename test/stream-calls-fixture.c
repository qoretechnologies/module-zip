/* Copyright 2026 Qore Technologies, s.r.o.; SPDX-License-Identifier: MIT */
/* Test interposer for StreamCalls.qtest: stops one call that reads an archive, fread(), or writes one, pwrite() or
   pwrite64(), until the test lets it go.

   The directory STREAM_CALLS_GATE has two FIFOs, "in" and "out", which the test has open.  When it also has a file
   "armed", the next call removes it, writes a byte to "in", so that the test sees that it is there, and then waits for
   a byte from "out".  Neither can wait for ever, as the wait has a limit.
*/
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static void gate(void) {
    const char* dir = getenv("STREAM_CALLS_GATE");
    char path[4096];
    char c;
    int fd;
    struct pollfd pfd;
    if (!dir) {
        return;
    }
    snprintf(path, sizeof(path), "%s/armed", dir);
    if (unlink(path)) {
        return;
    }
    snprintf(path, sizeof(path), "%s/in", dir);
    fd = open(path, O_WRONLY | O_NONBLOCK);
    if (fd < 0 || write(fd, "x", 1) != 1) {
        abort();
    }
    close(fd);
    snprintf(path, sizeof(path), "%s/out", dir);
    fd = open(path, O_RDONLY | O_NONBLOCK);
    pfd.fd = fd;
    pfd.events = POLLIN;
    if (fd < 0 || poll(&pfd, 1, 60000) != 1 || read(fd, &c, 1) != 1) {
        abort();
    }
    close(fd);
}

size_t fread(void* ptr, size_t size, size_t n, FILE* file) {
    size_t (*next)(void*, size_t, size_t, FILE*) = (size_t (*)(void*, size_t, size_t, FILE*))dlsym(RTLD_NEXT, "fread");
    gate();
    return next(ptr, size, n, file);
}

ssize_t pwrite(int fd, const void* ptr, size_t size, off_t offset) {
    ssize_t (*next)(int, const void*, size_t, off_t)
        = (ssize_t (*)(int, const void*, size_t, off_t))dlsym(RTLD_NEXT, "pwrite");
    gate();
    return next(fd, ptr, size, offset);
}

#ifdef __GLIBC__
/* the name of the same function in code that is compiled with _FILE_OFFSET_BITS=64 */
ssize_t pwrite64(int fd, const void* ptr, size_t size, off64_t offset) {
    ssize_t (*next)(int, const void*, size_t, off64_t)
        = (ssize_t (*)(int, const void*, size_t, off64_t))dlsym(RTLD_NEXT, "pwrite64");
    gate();
    return next(fd, ptr, size, offset);
}
#endif
