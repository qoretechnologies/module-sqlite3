/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
  sqlite3vfs.cc

  Qore Programming Language

  Copyright 2026 Qore Technologies, s.r.o <http://qore.org>

  This library is free software; you can redistribute it and/or
  modify it under the terms of the GNU Lesser General Public
  License as published by the Free Software Foundation; either
  version 2.1 of the License, or (at your option) any later version.

  This library is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
  Lesser General Public License for more details.

  You should have received a copy of the GNU Lesser General Public
  License along with this library; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
*/

#include "sqlite3vfs.h"

#include <cstdio>
#include <cstring>
#include <string>

std::string qore_sqlite3_msg_path(const char* path) {
    static constexpr size_t max_out_bytes = 256;
    if (!path) {
        return std::string();
    }
    const size_t len = strlen(path);
    // returns the length of the valid character at p, or 0 for a byte that is not valid
    auto char_len = [](const char* p, size_t left) -> size_t {
        if (static_cast<unsigned char>(*p) < 0x80) {
            return 1;
        }
        qore_offset_t clen = QCS_DEFAULT->getCharLen(p, left);
        return clen > 0 && static_cast<size_t>(clen) <= left ? static_cast<size_t>(clen) : 0;
    };
    // a valid path is given unchanged
    size_t i = 0;
    while (i < len) {
        size_t step = char_len(path + i, len - i);
        if (!step) {
            break;
        }
        i += step;
    }
    if (i == len) {
        return std::string(path, len);
    }
    std::string safe;
    i = 0;
    while (i < len) {
        size_t step = char_len(path + i, len - i);
        bool is_backslash = path[i] == '\\';
        size_t add_len = !step ? 4 : (is_backslash ? 2 : step);
        if (safe.size() + add_len > max_out_bytes) {
            safe.append("...");
            break;
        }
        if (!step) {
            char buf[5];
            snprintf(buf, sizeof(buf), "\\x%02x", static_cast<unsigned>(static_cast<unsigned char>(path[i])));
            safe.append(buf, 4);
            ++i;
        } else if (is_backslash) {
            safe.append("\\\\");
            ++i;
        } else {
            safe.append(path + i, step);
            i += step;
        }
    }
    return safe;
}

#ifdef QORE_SQLITE3_PINNED_VFS

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__) || defined(__APPLE__)
#include <sys/random.h>
#endif

#ifndef SQLITE_OPEN_SUPER_JOURNAL
// SQLite before 3.33
#define SQLITE_OPEN_SUPER_JOURNAL SQLITE_OPEN_MASTER_JOURNAL
#endif

/*  The database file of a connection that a sandbox restricts is pinned (qore#7605): the library holds the directory
    that holds it (qore_dbi_pin_connect_path()), and the database is opened with a name of the module's own,
    "<QORE_SQLITE3_PINNED_PREFIX>/<token>/<file name>", where <token> identifies the pinned database.  The directory
    QORE_SQLITE3_PINNED_PREFIX does not exist: the system calls of the unix VFS that take a name (open, access, stat,
    lstat, unlink, mkdir, rmdir, readlink) are replaced once, with xSetSystemCall(), by functions that map a name
    under it to the directory held: the file name, or a name that SQLite derives from it (the name and a suffix
    starting with '-': "-journal", super-journals), is reached with openat(), fstatat(), faccessat() and unlinkat()
    relative to the directory, without following a link, and the directory itself (which SQLite opens to synchronize
    it) by its descriptor.  So the files of the database are in the directory checked, whatever its path reaches
    afterwards, on every POSIX system (module-sqlite3#23; the procfs names that an earlier version used are Linux
    only).  Any other name under the prefix fails with ENOENT, and every name not under it is given to the system call
    that was there before, so that the module works beside other code that replaced system calls of the unix VFS
    before it.  If the system calls cannot be replaced, or another component replaced one after the module, a
    connection that a sandbox restricts is refused: it is never opened by its path.

    The names under the prefix are the module's own.  A literal name that code gives (the database of a connection, a
    file to ATTACH or VACUUM INTO, a temporary or data directory) that is under the prefix, or that SQLite would open
    under it (through a link), is refused before any sandbox check (qore_sqlite3_is_reserved_name()).  For code that a
    sandbox restricts, every such name is literal (a URI and an ATTACH name that is not a literal are refused there);
    code that no sandbox restricts can still give a name that the check does not see (a URI with escapes, a computed
    or bound ATTACH name), which gains it nothing, as it can open any file that the process can.  The check cannot
    stop a link that is replaced between the check and the open: what stops such a name from reaching the database of
    another connection is its token, 128 random bits that only that connection has.

    The main database file of a pinned connection has no shared memory (WAL mode is not available): the WAL-index of
    the unix VFS belongs to the file (its inode), is shared by the connections of the process that have it open, and
    is named and removed by the name of the connection that created it, which could outlive the pinned directory of
    that connection; a pinned connection therefore neither creates nor removes one.

    Concurrency: the pinned databases are in a map guarded by a mutex; a lookup takes a shared reference to the
    database, so that one released by another thread while a system call uses it (its directory descriptor) stays
    valid until the call returns.
*/

namespace {
constexpr const char pinned_prefix[] = QORE_SQLITE3_PINNED_PREFIX;
constexpr size_t pinned_prefix_len = sizeof(pinned_prefix) - 1;

struct PinnedDatabase {
    //! the pinned path of the database file
    QoreDbiPinnedPath* pin = nullptr;
    //! the descriptor of the directory held (owned by the pinned path)
    int dirfd = -1;
    //! the name of the database file in the directory
    std::string leaf;

    ~PinnedDatabase() {
        qore_dbi_pinned_path_free(pin);
    }
};
typedef std::shared_ptr<PinnedDatabase> pinned_ptr;

//! the number of random bytes of the token of a pinned database
constexpr size_t pinned_token_bytes = 16;
//! the length of the token of a pinned database in a name: two lower-case hexadecimal digits for each byte
constexpr size_t pinned_token_len = pinned_token_bytes * 2;

//! the pinned databases, by their token
std::map<std::string, pinned_ptr> pinned_databases;
std::mutex pinned_lock;

//! the unix VFS, whose system calls are replaced
sqlite3_vfs* unix_vfs = nullptr;
sqlite3_vfs pinned_vfs;
//! true if pinned_vfs is registered
bool pinned_vfs_registered = false;
//! true if the system calls are replaced, so that databases can be pinned
bool pinning_available = false;
//! why databases cannot be pinned, if they cannot
const char* pinning_unavailable = "the SQLite VFS for pinned databases is not registered";

//! the I/O methods of the main database files of pinned connections: those of the base VFS without shared memory
//! (version 1), by the methods of the base VFS; the elements of a map do not move, and are never removed, as open
//! files refer to them
std::map<const sqlite3_io_methods*, sqlite3_io_methods> no_shm_methods;

//! a name under the prefix, resolved
struct Resolved {
    pinned_ptr db;
    //! the token of the pinned database
    std::string token;
    //! the name relative to the directory held, or empty for the directory itself
    std::string rel;
    //! true for a name that SQLite derives from the database name (a suffix starting with '-')
    bool derived = false;
};

//! the result of resolve()
enum ResolveResult {
    //! the name is not under the prefix
    NotPinned,
    //! the name is under the prefix and resolved
    Pinned,
    //! the name is under the prefix and does not name a file of a pinned database (errno is set)
    Unknown,
};

//! sets \a token to a new random token; returns 0 for OK, -1 if no random bytes could be read (errno is set)
int make_token(std::string& token) {
    unsigned char buf[pinned_token_bytes];
    if (getentropy(buf, sizeof buf)) {
        return -1;
    }
    static const char hex[] = "0123456789abcdef";
    token.resize(pinned_token_len);
    for (size_t i = 0; i < pinned_token_bytes; ++i) {
        token[i * 2] = hex[buf[i] >> 4];
        token[i * 2 + 1] = hex[buf[i] & 0xf];
    }
    return 0;
}

//! returns true if \a name is under the prefix
bool is_under_prefix(const char* name) {
    return name && !strncmp(name, pinned_prefix, pinned_prefix_len)
        && (!name[pinned_prefix_len] || name[pinned_prefix_len] == '/');
}

//! resolves a name under the prefix; never throws
ResolveResult resolve(const char* name, Resolved& r) {
    if (!is_under_prefix(name)) {
        return NotPinned;
    }
    errno = ENOENT;
    const char* p = name + pinned_prefix_len;
    if (*p != '/') {
        return Unknown;
    }
    ++p;
    const char* token = p;
    while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f')) {
        ++p;
    }
    if (static_cast<size_t>(p - token) != pinned_token_len || (*p && *p != '/')) {
        return Unknown;
    }
    try {
        std::string t(token, pinned_token_len);
        {
            std::lock_guard<std::mutex> lock(pinned_lock);
            auto i = pinned_databases.find(t);
            if (i == pinned_databases.end()) {
                return Unknown;
            }
            r.db = i->second;
        }
        r.token = std::move(t);
        if (!*p) {
            // the directory
            r.rel.clear();
            r.derived = false;
            return Pinned;
        }
        ++p;
        const std::string& leaf = r.db->leaf;
        const char* suffix = p + leaf.size();
        // a name derived from the database name is the name and a suffix starting with '-', in the same directory
        if (strncmp(p, leaf.c_str(), leaf.size()) || (*suffix && (*suffix != '-' || strchr(suffix, '/')))) {
            r.db.reset();
            errno = ENOENT;
            return Unknown;
        }
        r.rel = p;
        r.derived = *suffix;
        return Pinned;
    } catch (std::bad_alloc&) {
        r.db.reset();
        errno = ENOMEM;
        return Unknown;
    }
}

//! the system calls that are replaced
enum SysCallIndex {
    SC_OPEN,
    SC_ACCESS,
    SC_STAT,
    SC_LSTAT,
    SC_UNLINK,
    SC_MKDIR,
    SC_RMDIR,
    SC_READLINK,
    SC_COUNT,
};

int pinned_sys_open(const char* name, int flags, int mode);
int pinned_sys_access(const char* name, int amode);
int pinned_sys_stat(const char* name, struct stat* buf);
int pinned_sys_lstat(const char* name, struct stat* buf);
int pinned_sys_unlink(const char* name);
int pinned_sys_mkdir(const char* name, mode_t mode);
int pinned_sys_rmdir(const char* name);
ssize_t pinned_sys_readlink(const char* name, char* buf, size_t size);

struct SysCall {
    //! the name of the system call in the unix VFS
    const char* name;
    //! the replacement
    sqlite3_syscall_ptr replacement;
    //! true if the unix VFS must have it; one that the VFS does not have is not used by it
    bool required;
    //! the system call that was there before, which the replacement calls for every name not under the prefix
    std::atomic<sqlite3_syscall_ptr> orig{nullptr};
    //! true if the replacement is installed
    bool installed = false;
};

SysCall sys_calls[SC_COUNT] = {
    {"open", (sqlite3_syscall_ptr)pinned_sys_open, true},
    {"access", (sqlite3_syscall_ptr)pinned_sys_access, true},
    {"stat", (sqlite3_syscall_ptr)pinned_sys_stat, true},
    {"lstat", (sqlite3_syscall_ptr)pinned_sys_lstat, false},
    {"unlink", (sqlite3_syscall_ptr)pinned_sys_unlink, true},
    {"mkdir", (sqlite3_syscall_ptr)pinned_sys_mkdir, false},
    {"rmdir", (sqlite3_syscall_ptr)pinned_sys_rmdir, false},
    {"readlink", (sqlite3_syscall_ptr)pinned_sys_readlink, false},
};

template <typename T>
T orig_call(SysCallIndex i) {
    return reinterpret_cast<T>(sys_calls[i].orig.load(std::memory_order_acquire));
}

int pinned_sys_open(const char* name, int flags, int mode) {
    Resolved r;
    switch (resolve(name, r)) {
        case NotPinned:
            return orig_call<int (*)(const char*, int, int)>(SC_OPEN)(name, flags, mode);
        case Unknown:
            return -1;
        case Pinned:
            break;
    }
    if (r.rel.empty()) {
        // the directory, which SQLite opens to synchronize it: for reading only
        if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) {
            errno = EACCES;
            return -1;
        }
        return openat(r.db->dirfd, ".", flags | O_CLOEXEC);
    }
    return openat(r.db->dirfd, r.rel.c_str(), flags | O_NOFOLLOW | O_CLOEXEC, mode);
}

int pinned_sys_access(const char* name, int amode) {
    Resolved r;
    switch (resolve(name, r)) {
        case NotPinned:
            return orig_call<int (*)(const char*, int)>(SC_ACCESS)(name, amode);
        case Unknown:
            return -1;
        case Pinned:
            break;
    }
    const char* rel = r.rel.empty() ? "." : r.rel.c_str();
    struct stat sbuf;
    // a link does not give access to the file that it reaches
    if (fstatat(r.db->dirfd, rel, &sbuf, AT_SYMLINK_NOFOLLOW)) {
        return -1;
    }
    if (S_ISLNK(sbuf.st_mode)) {
        errno = ELOOP;
        return -1;
    }
    return amode == F_OK ? 0 : faccessat(r.db->dirfd, rel, amode, 0);
}

//! the stat() and lstat() of a name under the prefix: a link is not followed
int pinned_stat(const Resolved& r, struct stat* buf) {
    if (r.rel.empty()) {
        return fstat(r.db->dirfd, buf);
    }
    return fstatat(r.db->dirfd, r.rel.c_str(), buf, AT_SYMLINK_NOFOLLOW);
}

int pinned_sys_stat(const char* name, struct stat* buf) {
    Resolved r;
    switch (resolve(name, r)) {
        case NotPinned:
            return orig_call<int (*)(const char*, struct stat*)>(SC_STAT)(name, buf);
        case Unknown:
            return -1;
        case Pinned:
            break;
    }
    return pinned_stat(r, buf);
}

int pinned_sys_lstat(const char* name, struct stat* buf) {
    Resolved r;
    switch (resolve(name, r)) {
        case NotPinned:
            return orig_call<int (*)(const char*, struct stat*)>(SC_LSTAT)(name, buf);
        case Unknown:
            return -1;
        case Pinned:
            break;
    }
    return pinned_stat(r, buf);
}

int pinned_sys_unlink(const char* name) {
    Resolved r;
    switch (resolve(name, r)) {
        case NotPinned:
            return orig_call<int (*)(const char*)>(SC_UNLINK)(name);
        case Unknown:
            return -1;
        case Pinned:
            break;
    }
    if (r.rel.empty()) {
        errno = EPERM;
        return -1;
    }
    return unlinkat(r.db->dirfd, r.rel.c_str(), 0);
}

int pinned_sys_mkdir(const char* name, mode_t mode) {
    Resolved r;
    switch (resolve(name, r)) {
        case NotPinned:
            return orig_call<int (*)(const char*, mode_t)>(SC_MKDIR)(name, mode);
        case Unknown:
            return -1;
        case Pinned:
            break;
    }
    // no directory is created for a pinned database (the dot-file locking of the unix VFS)
    errno = EACCES;
    return -1;
}

int pinned_sys_rmdir(const char* name) {
    Resolved r;
    switch (resolve(name, r)) {
        case NotPinned:
            return orig_call<int (*)(const char*)>(SC_RMDIR)(name);
        case Unknown:
            return -1;
        case Pinned:
            break;
    }
    errno = EACCES;
    return -1;
}

ssize_t pinned_sys_readlink(const char* name, char* buf, size_t size) {
    Resolved r;
    switch (resolve(name, r)) {
        case NotPinned:
            return orig_call<ssize_t (*)(const char*, char*, size_t)>(SC_READLINK)(name, buf, size);
        case Unknown:
            return -1;
        case Pinned:
            break;
    }
    // a name under the prefix is never a link
    errno = EINVAL;
    return -1;
}

//! returns true if the replacements of the system calls are still the ones that the unix VFS uses
bool system_calls_intact() {
    for (const SysCall& sc : sys_calls) {
        if (sc.installed && unix_vfs->xGetSystemCall(unix_vfs, sc.name) != sc.replacement) {
            return false;
        }
    }
    return true;
}

//! restores the system calls that are still replaced by the module
void uninstall_system_calls() {
    for (SysCall& sc : sys_calls) {
        if (sc.installed) {
            // a system call that another component replaced since is left as it is
            if (unix_vfs->xGetSystemCall(unix_vfs, sc.name) == sc.replacement) {
                unix_vfs->xSetSystemCall(unix_vfs, sc.name, sc.orig.load(std::memory_order_acquire));
            }
            sc.installed = false;
        }
    }
}

//! replaces the system calls of the unix VFS; returns nullptr for OK, or why they cannot be replaced
const char* install_system_calls() {
    if (getenv(QORE_SQLITE3_TEST_NO_SYSTEM_CALLS_ENV)) {
        // for the test of a unix VFS whose system calls cannot be replaced (module-sqlite3#23)
        return "the system calls of the SQLite unix VFS cannot be replaced (" QORE_SQLITE3_TEST_NO_SYSTEM_CALLS_ENV
            " is set)";
    }
    if (unix_vfs->iVersion < 3 || !unix_vfs->xSetSystemCall || !unix_vfs->xGetSystemCall) {
        return "the SQLite unix VFS cannot replace its system calls";
    }
    for (SysCall& sc : sys_calls) {
        sqlite3_syscall_ptr orig = unix_vfs->xGetSystemCall(unix_vfs, sc.name);
        if (!orig) {
            if (sc.required) {
                return "the SQLite unix VFS does not have a system call that names a file";
            }
            continue;
        }
        // the original is set before the replacement can be called
        sc.orig.store(orig, std::memory_order_release);
        if (unix_vfs->xSetSystemCall(unix_vfs, sc.name, sc.replacement) != SQLITE_OK) {
            return "a system call of the SQLite unix VFS cannot be replaced";
        }
        sc.installed = true;
    }
    return nullptr;
}

//! returns the I/O methods of \a methods without shared memory, or nullptr if they cannot be allocated
const sqlite3_io_methods* get_no_shm_methods(const sqlite3_io_methods* methods) {
    try {
        std::lock_guard<std::mutex> lock(pinned_lock);
        auto i = no_shm_methods.find(methods);
        if (i == no_shm_methods.end()) {
            i = no_shm_methods.insert({methods, *methods}).first;
            // version 1: no xShmMap(), xShmLock(), xShmBarrier(), xShmUnmap(), xFetch(), xUnfetch()
            i->second.iVersion = 1;
        }
        return &i->second;
    } catch (std::bad_alloc&) {
        return nullptr;
    }
}

//! returns true if \a r is a file derived from the name of a pinned database that is a link
bool is_derived_link(const Resolved& r) {
    if (!r.derived) {
        return false;
    }
    struct stat sbuf;
    return !fstatat(r.db->dirfd, r.rel.c_str(), &sbuf, AT_SYMLINK_NOFOLLOW) && S_ISLNK(sbuf.st_mode);
}

int pinned_open(sqlite3_vfs* vfs, const char* zName, sqlite3_file* file, int flags, int* outFlags) {
    Resolved r;
    ResolveResult rr = resolve(zName, r);
    // a name under the prefix that is not a file of a pinned database, or a derived file that is a link
    if (rr == Unknown || (rr == Pinned && (r.rel.empty() || is_derived_link(r)))) {
        return SQLITE_CANTOPEN;
    }
    // the name of a super-journal is read from a journal, whose contents were not checked: one that is not in the
    // directory of a pinned database is not opened (SQLite would remove it after reading it)
    if ((flags & SQLITE_OPEN_SUPER_JOURNAL) && rr != Pinned) {
        return SQLITE_CANTOPEN;
    }
    int rc = unix_vfs->xOpen(unix_vfs, zName, file, flags, outFlags);
    if (rc == SQLITE_OK && (flags & SQLITE_OPEN_MAIN_DB) && file->pMethods) {
        const sqlite3_io_methods* m = get_no_shm_methods(file->pMethods);
        if (!m) {
            file->pMethods->xClose(file);
            file->pMethods = nullptr;
            return SQLITE_NOMEM;
        }
        file->pMethods = m;
    }
    return rc;
}

int pinned_delete(sqlite3_vfs* vfs, const char* zName, int syncDir) {
    Resolved r;
    ResolveResult rr = resolve(zName, r);
    if (rr == Unknown || (rr == Pinned && is_derived_link(r))) {
        return SQLITE_IOERR_DELETE;
    }
    return unix_vfs->xDelete(unix_vfs, zName, syncDir);
}

int pinned_access(sqlite3_vfs* vfs, const char* zName, int flags, int* pResOut) {
    Resolved r;
    ResolveResult rr = resolve(zName, r);
    if (rr == Unknown || (rr == Pinned && is_derived_link(r))) {
        *pResOut = 0;
        return SQLITE_OK;
    }
    return unix_vfs->xAccess(unix_vfs, zName, flags, pResOut);
}

int pinned_full_pathname(sqlite3_vfs* vfs, const char* zName, int nOut, char* zOut) {
    // a name under the prefix is used as it is: it names no file of the file system
    if (is_under_prefix(zName)) {
        size_t len = strlen(zName);
        if (len >= static_cast<size_t>(nOut)) {
            return SQLITE_CANTOPEN;
        }
        memcpy(zOut, zName, len + 1);
        return SQLITE_OK;
    }
    return unix_vfs->xFullPathname(unix_vfs, zName, nOut, zOut);
}
}

int qore_sqlite3_pinned_vfs_init() {
    // the module is initialized once; the VFS delegates to the unix VFS, whose system calls map the names of pinned
    // databases, whatever the default VFS is
    assert(!pinned_vfs_registered);
    unix_vfs = sqlite3_vfs_find("unix");
    if (!unix_vfs) {
        return -1;
    }
    pinned_vfs = *unix_vfs;
    pinned_vfs.zName = QORE_SQLITE3_PINNED_VFS_NAME;
    pinned_vfs.pNext = nullptr;
    pinned_vfs.pAppData = nullptr;
    pinned_vfs.xOpen = pinned_open;
    pinned_vfs.xDelete = pinned_delete;
    pinned_vfs.xAccess = pinned_access;
    pinned_vfs.xFullPathname = pinned_full_pathname;
    if (sqlite3_vfs_register(&pinned_vfs, 0) != SQLITE_OK) {
        return -1;
    }
    pinned_vfs_registered = true;
    const char* why = install_system_calls();
    if (why) {
        // connections that a sandbox restricts are refused
        uninstall_system_calls();
        pinning_unavailable = why;
    } else {
        pinning_available = true;
    }
    return 0;
}

void qore_sqlite3_pinned_vfs_done() {
    if (pinned_vfs_registered) {
        pinning_available = false;
        uninstall_system_calls();
        sqlite3_vfs_unregister(&pinned_vfs);
        pinned_vfs_registered = false;
    }
}

int qore_sqlite3_pin_database(Datasource* ds, const char* path, std::string& name, ExceptionSink* xsink) {
    // a connection whose database cannot be opened in the directory checked is refused, never opened by its path
    if (!pinning_available || !system_calls_intact()) {
        xsink->raiseException("FILESYSTEM-ACCESS-DENIED", "the SQLite database '%s' cannot be opened in the directory "
            "checked by the sandbox, so the connection is refused: %s", qore_sqlite3_msg_path(path).c_str(),
            pinning_available ? "another component replaced a system call of the SQLite unix VFS"
                : pinning_unavailable);
        return -1;
    }
    try {
        pinned_ptr db = std::make_shared<PinnedDatabase>();
        // a database name that is a link: the name is checked for creating as any other database name, and the link
        // is followed, so that the file that it names is checked and pinned with its directory (a link would not be
        // opened through the directory pinned with the name, as the files of a pinned database are opened without
        // following a link); a link that appears or disappears after this test is refused or opened as checked
        struct stat lbuf;
        if (!lstat(path, &lbuf) && S_ISLNK(lbuf.st_mode)) {
            if (qore_dbi_check_connect_path(ds, path, QSEC_READ | QSEC_WRITE | QSEC_CREATE, xsink)) {
                return -1;
            }
            db->pin = qore_dbi_pin_connect_path(ds, path, QSEC_READ | QSEC_WRITE, xsink);
        } else {
            db->pin = qore_dbi_pin_connect_path(ds, path, QSEC_READ | QSEC_WRITE | QSEC_CREATE, xsink);
        }
        if (!db->pin) {
            return -1;
        }
        db->dirfd = qore_dbi_pinned_path_dirfd(db->pin);
        if (db->dirfd < 0) {
            // the library did not hold the directory: the connection is refused
            xsink->raiseException("FILESYSTEM-ACCESS-DENIED", "the SQLite database '%s' cannot be opened in the "
                "directory checked by the sandbox, so the connection is refused: the directory is not held",
                qore_sqlite3_msg_path(path).c_str());
            return -1;
        }
        db->leaf = qore_dbi_pinned_path_leaf(db->pin);
        // the token is random, so that only the connection has the name of its database
        std::string token;
        while (true) {
            if (make_token(token)) {
                xsink->raiseErrnoException("FILESYSTEM-ACCESS-DENIED", errno, "the SQLite database '%s' cannot be "
                    "opened in the directory checked by the sandbox, so the connection is refused: no random token "
                    "could be made for its name", qore_sqlite3_msg_path(path).c_str());
                return -1;
            }
            std::lock_guard<std::mutex> lock(pinned_lock);
            if (pinned_databases.emplace(token, db).second) {
                break;
            }
        }
        try {
            name = std::string(pinned_prefix) + "/" + token + "/" + db->leaf;
        } catch (std::bad_alloc&) {
            std::lock_guard<std::mutex> lock(pinned_lock);
            pinned_databases.erase(token);
            throw;
        }
    } catch (std::bad_alloc&) {
        name.clear();
        xsink->outOfMemory();
        return -1;
    }
    return 0;
}

bool qore_sqlite3_is_reserved_name(const char* name) {
    if (!name || !*name || !strcmp(name, ":memory:")) {
        return false;
    }
    // an absolute name whose first component, after any empty, "." and ".." components (which name the root
    // directory there), is the prefix directory: "//", "/./" and "/../" forms of the prefix; a directory of that name
    // elsewhere is an ordinary directory; this also refuses such a name that cannot be made absolute below (one longer
    // than the maximum path name, for example)
    if (*name == '/') {
        const char* reserved = pinned_prefix + 1;
        size_t reserved_len = pinned_prefix_len - 1;
        const char* p = name;
        while (true) {
            while (*p == '/') {
                ++p;
            }
            const char* end = strchr(p, '/');
            size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
            if ((len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.')) {
                p += len;
                continue;
            }
            if (len == reserved_len && !strncmp(p, reserved, len)) {
                return true;
            }
            break;
        }
    }
    // the name that SQLite opens: the absolute path, with the links in it followed, which can reach the prefix
    // without naming it
    if (unix_vfs) {
        try {
            std::string full(unix_vfs->mxPathname + 1, '\0');
            int rc = unix_vfs->xFullPathname(unix_vfs, name, static_cast<int>(full.size()), &full[0]);
            // SQLITE_OK_SYMLINK is SQLITE_OK with an extended code; a name that cannot be made absolute cannot be
            // opened either
            if ((rc & 0xff) == SQLITE_OK && is_under_prefix(full.c_str())) {
                return true;
            }
        } catch (std::bad_alloc&) {
            // a name that cannot be checked is refused
            return true;
        }
    }
    return false;
}

void qore_sqlite3_unpin_database(const std::string& name) {
    Resolved r;
    if (resolve(name.c_str(), r) != Pinned) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(pinned_lock);
        pinned_databases.erase(r.token);
    }
    // the directory is released with the last reference: here, or when a system call that uses it returns
}

#endif
