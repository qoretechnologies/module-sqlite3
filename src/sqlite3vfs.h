/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
  sqlite3vfs.h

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

#ifndef SQLITE3VFS_H
#define SQLITE3VFS_H

#include <sqlite3.h>
#include <qore/Qore.h>
#include <qore/QoreSandboxManager.h>

#include <string>

//! returns \a path for an error message: unchanged if it is valid in the default encoding, otherwise with each byte
//! that is not valid given as \c \\xNN and each \c '\\' doubled, cut after 256 bytes (qore#9064)
/** The form of the messages of the %Qore library, which does not export its helper to modules
*/
DLLLOCAL std::string qore_sqlite3_msg_path(const char* path);

#if defined(QORE_HAS_DBI_PIN_CONNECT_PATH) && !defined(_WIN32)
//! defined if a database of a connection that a sandbox restricts is opened in its pinned directory (qore#7605)
#define QORE_SQLITE3_PINNED_VFS 1

//! the name of the VFS that opens the files of pinned databases
#define QORE_SQLITE3_PINNED_VFS_NAME "qore-pinned"

//! the directory that the names of pinned databases are under; it does not exist: the system calls of the unix VFS
//! that take a name map a name under it to the directory held (see sqlite3vfs.cc)
#define QORE_SQLITE3_PINNED_PREFIX "/.qore-sqlite3-pinned"

//! the environment variable that makes the module behave as if SQLite could not map the names of pinned databases,
//! for the tests of that case only: connections that a sandbox restricts are then refused (module-sqlite3#23)
#define QORE_SQLITE3_TEST_NO_SYSTEM_CALLS_ENV "QORE_SQLITE3_TEST_NO_SYSTEM_CALLS"

//! registers the VFS that opens the files of pinned databases and maps their names in the system calls of the unix
//! VFS; returns 0 for OK, -1 if the VFS cannot be registered
/** If the system calls cannot be mapped (a unix VFS without xSetSystemCall(), for example), the VFS is registered and
    every connection that a sandbox restricts is refused (qore_sqlite3_pin_database())
*/
DLLLOCAL int qore_sqlite3_pinned_vfs_init();

//! unregisters the VFS that opens the files of pinned databases, when the module is deleted
DLLLOCAL void qore_sqlite3_pinned_vfs_done();

//! pins the database file of a connection that a sandbox restricts (qore#7605, module-sqlite3#23)
/** The file is checked against the sandbox of the code that chose the connection values and the directory that holds
    it is held (qore_dbi_pin_connect_path()); the database is then opened with the name returned in \a name (a name
    under QORE_SQLITE3_PINNED_PREFIX that the module maps to the directory held) and the VFS
    QORE_SQLITE3_PINNED_VFS_NAME, so that the database and the files that SQLite derives from its name (journal,
    super-journal) are opened in the directory checked; the database has no shared memory, so WAL mode is not
    available.  A connection whose database cannot be opened so is refused, never opened by its path.

    @return 0 for OK, -1 if an exception has been raised
*/
DLLLOCAL int qore_sqlite3_pin_database(Datasource* ds, const char* path, std::string& name, ExceptionSink* xsink);

//! returns true if \a name is a reserved internal name of the module: an absolute name under
//! QORE_SQLITE3_PINNED_PREFIX (also in its "//", "/./" and "/../" forms), or one that SQLite would open under it (its
//! absolute path, with links followed)
/** The names under the prefix are the module's own: a literal name given by code (the database of a connection, a
    file to ATTACH or VACUUM INTO, a temporary or data directory) that is reserved is refused before any sandbox
    check (module-sqlite3#23); a name that cannot be checked (out of memory) is reported as reserved.  A link replaced
    after the check is not stopped by it: the token of a pinned database is (see sqlite3vfs.cc)
*/
DLLLOCAL bool qore_sqlite3_is_reserved_name(const char* name);

//! releases a database pinned with qore_sqlite3_pin_database() and its directory, after the connection is closed
DLLLOCAL void qore_sqlite3_unpin_database(const std::string& name);
#endif

#endif
