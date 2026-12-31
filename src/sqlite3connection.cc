/*
  sqlite3connection.cc

  Qore Programming Language

  Copyright 2003 - 2026 Qore Technologies, s.r.o <http://qore.org>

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

#include "sqlite3connection.h"
#include "sqlite3vfs.h"


//! The instructions of the SQLite virtual machine between two cancellation checks of a running statement
/** A check costs one atomic load when nothing is pending, which is small next to the instructions between two checks.
    The check runs after this many instructions of one statement, so BEGIN, COMMIT and ROLLBACK, which run a few
    instructions each, are never interrupted: a rollback, which is cleanup that must complete, also runs to its end on
    a cancelled thread
*/
static constexpr int QORE_SQLITE3_PROGRESS_INSTRUCTIONS = 1000;

//! Interrupts a running statement when its thread is cancelled, its sandbox's time limit passes or its Program is
//! interrupted
/** The check raises nothing here: none of these requests is cleared by a check (an external cancellation request
    stays pending until the thread clears it, the others until the thread leaves the call or the scope), so the driver
    raises the same exception with qore_check_cancel() when the statement returns \c SQLITE_INTERRUPT
    (qore_sqlite3_take_interrupt()).  No C++ exception may leave this function, which SQLite calls.
*/
static int qore_sqlite3_progress(void*) {
    try {
        ExceptionSink xsink;
        if (qore_check_cancel(&xsink, "running an SQLite statement")) {
            xsink.clear();
            return 1;
        }
    } catch (...) {
        // the statement continues; the next check or the driver's own checks report the request
    }
    return 0;
}

void qore_sqlite3_set_progress_check(sqlite3* db) {
    sqlite3_progress_handler(db, QORE_SQLITE3_PROGRESS_INSTRUCTIONS, qore_sqlite3_progress, nullptr);
}

int qore_sqlite3_take_interrupt(sqlite3* db, ExceptionSink* xsink) {
    if (sqlite3_errcode(db) != SQLITE_INTERRUPT) {
        return 0;
    }
    return qore_check_cancel(xsink, "running an SQLite statement") ? -1 : 0;
}

QoreSqlite3Connection::QoreSqlite3Connection(sqlite3* handler, const QoreEncoding* enc)
        : m_handler(handler), enc(enc) {
}

bool QoreSqlite3Connection::begin(ExceptionSink* xsink) {
    if (!sqlite3_get_autocommit(m_handler)) {
        return true;
    }
    char * zErrMsg = 0;
    int rc = sqlite3_exec(m_handler, "BEGIN;", NULL, 0, &zErrMsg);
    if (rc != SQLITE_OK) {
        xsink->raiseException("SQLITE3-BEGIN-ERROR", qore_sqlite3_message("", zErrMsg));
        sqlite3_free(zErrMsg);
        return false;
    }
    return true;
}

bool QoreSqlite3Connection::commit(ExceptionSink* xsink) {
    char * zErrMsg = 0;
    int rc = sqlite3_exec(m_handler, "COMMIT;", NULL, 0, &zErrMsg);
    if (rc != SQLITE_OK) {
        xsink->raiseException("SQLITE3-COMMIT-ERROR", qore_sqlite3_message("", zErrMsg));
        sqlite3_free(zErrMsg);
        return false;
    }
    return true;
}

bool QoreSqlite3Connection::rollback(ExceptionSink* xsink) {
    // SQLite rolls a transaction back itself when a statement in it is interrupted or fails with SQLITE_FULL,
    // SQLITE_IOERR, SQLITE_BUSY or SQLITE_NOMEM: then there is nothing to roll back, and the rollback succeeds, so
    // that the Datasource ends its transaction
    if (sqlite3_get_autocommit(m_handler)) {
        return true;
    }
    char * zErrMsg = 0;

    int rc = sqlite3_exec(m_handler, "ROLLBACK;", NULL, 0, &zErrMsg);
    if (rc != SQLITE_OK) {
        xsink->raiseException("SQLITE3-ROLLBACK-ERROR", qore_sqlite3_message("", zErrMsg));
        sqlite3_free(zErrMsg);
        return false;
    }
    return true;
}

bool QoreSqlite3Connection::close() {
    int rc = sqlite3_close(m_handler);
#ifdef QORE_SQLITE3_PINNED_VFS
    // the pinned database is released once its files are closed (qore#7605)
    if (rc == SQLITE_OK && !m_pinned.empty()) {
        qore_sqlite3_unpin_database(m_pinned);
        m_pinned.clear();
    }
#endif
    return (rc == SQLITE_OK);
}

char * QoreSqlite3Connection::getServerVersion() {
    return (char*)sqlite3_libversion();
}
