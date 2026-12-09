// Copyright 2026 Qore Technologies, s.r.o.
// Test-only preload fixture: getentropy() fails for the sqlite3 module, so that it cannot make the random token of a
// pinned database name (module-sqlite3#23); every other caller (libraries that seed themselves at load) gets the
// real function; see test/sandbox-no-entropy.qtest
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <dlfcn.h>

extern "C" int getentropy(void* buf, size_t len) {
    // the object that called the function
    Dl_info info;
    if (dladdr(__builtin_return_address(0), &info) && info.dli_fname && strstr(info.dli_fname, "sqlite3-api-")) {
        errno = EIO;
        return -1;
    }
    using GetEntropy = int (*)(void*, size_t);
    static GetEntropy real = reinterpret_cast<GetEntropy>(dlsym(RTLD_NEXT, "getentropy"));
    if (!real) {
        errno = ENOSYS;
        return -1;
    }
    return real(buf, len);
}
