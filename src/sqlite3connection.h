/*
  sqlite3connection.h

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

#ifndef SQLITE3CONNECTION_H
#define SQLITE3CONNECTION_H

#include <sqlite3.h>
#include <qore/Qore.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

//! Makes the keys of the columns of the current result of a statement
/** The keys are the names of the columns, which are UTF-8 in SQLite, in the default encoding.  They are made once
    for a result, after its first step: SQLite prepares a statement again at its first step if the schema has
    changed, which can change its columns.

    @return 0 for OK, -1 if an exception was raised (a name that the default encoding cannot represent)
*/
static inline int qore_sqlite3_column_keys(sqlite3_stmt* stmt, std::vector<std::string>& keys,
        ExceptionSink* xsink) {
    keys.clear();
    int n = sqlite3_column_count(stmt);
    keys.reserve(n);
    for (int i = 0; i < n; ++i) {
        const char* name = sqlite3_column_name(stmt, i);
        if (!name) {
            xsink->outOfMemory();
            return -1;
        }
        if (QCS_DEFAULT == QCS_UTF8) {
            keys.emplace_back(name);
            continue;
        }
        QoreString str(name, QCS_UTF8);
        TempEncodingHelper key(str, QCS_DEFAULT, xsink);
        if (!key) {
            return -1;
        }
        keys.emplace_back(key->c_str(), key->size());
    }
    return 0;
}

//! Returns a message of SQLite, which is UTF-8, after a prefix, as a string in UTF-8
static inline QoreStringNode* qore_sqlite3_message(const char* prefix, const char* msg) {
    QoreStringNode* rv = new QoreStringNode(prefix, QCS_UTF8);
    rv->concat(msg ? msg : "");
    return rv;
}

//! Raises an exception if the SQL text holds a zero byte
/** @return 0 for OK, -1 if an exception was raised
*/
static inline int qore_sqlite3_check_zero_byte(const QoreString& sql, ExceptionSink* xsink) {
    if (memchr(sql.c_str(), 0, sql.size())) {
        xsink->raiseException("SQLITE3-ZERO-BYTE", "the SQL text contains a zero byte and cannot be executed");
        return -1;
    }
    return 0;
}

#define QORE_SQLITE3_OPT_MAX_RESPONSE_SIZE "max_response_size"

//! Parses and validates the max_response_size option (non-negative integer or strict base-10 integer string; qore#10299)
static inline int qore_sqlite3_parse_max_response_size(const QoreValue& v, int64& limit, ExceptionSink* xsink) {
    if (v.getType() == NT_INT) {
        int64 val = v.getAsBigInt();
        if (val < 0) {
            xsink->raiseException("DBI:SQLITE3:OPTION-ERROR", "max_response_size must be >= 0 (got %lld)",
                static_cast<long long>(val));
            return -1;
        }
        limit = val;
        return 0;
    }
    if (v.getType() == NT_STRING) {
        QoreStringDataHelper value(v);
        QoreString str(value.c_str(), value.size(), value.getEncoding());
        str.trim();
        const char* s = str.c_str();
        if (!s || !*s) {
            xsink->raiseException("DBI:SQLITE3:OPTION-ERROR",
                "max_response_size must be a non-negative integer (got empty string)");
            return -1;
        }
        if (*s == '-') {
            xsink->raiseException("DBI:SQLITE3:OPTION-ERROR",
                "max_response_size must be >= 0 (got '%s')", s);
            return -1;
        }
        errno = 0;
        char* end = nullptr;
        long long val = strtoll(s, &end, 10);
        if (errno == ERANGE || !end || end == s || *end != '\0' || val < 0) {
            xsink->raiseException("DBI:SQLITE3:OPTION-ERROR",
                "max_response_size must be a non-negative integer (got '%s')", s);
            return -1;
        }
        limit = static_cast<int64>(val);
        return 0;
    }
    xsink->raiseException("DBI:SQLITE3:OPTION-ERROR",
        "max_response_size must be a non-negative integer (got type '%s')", v.getTypeName());
    return -1;
}

//! Installs the cancellation check of the statements that run on a connection
/** SQLite calls the check every few thousand instructions of a running statement, also while it compiles one and
    before a statement returns its first row, so that a statement that runs for a long time without returning a row
    ends when its thread is cancelled, its sandbox's time limit passes or its Program is interrupted; the statement
    then fails with \c SQLITE_INTERRUPT, and the driver raises the pending exception
    (qore_sqlite3_take_interrupt())
*/
DLLLOCAL void qore_sqlite3_set_progress_check(sqlite3* db);

//! Raises the pending cancellation exception if the last error of \a db is a statement that the check interrupted
/** @return -1 if an exception was raised, else 0
*/
DLLLOCAL int qore_sqlite3_take_interrupt(sqlite3* db, ExceptionSink* xsink);

/*! \brief A Qore ready wrapper for Sqlite3 API.
    There is only one instance of this class in this module.
    All select/exec depending stuff is located in QoreSqlite3Executor,
    the class with created instances on demand for each statement.

    \author Petr Vanek <petr.vanek@qoretechnologies.com>
*/
class QoreSqlite3Connection
{
public:
    /*! \brief Cosntruct a Sqlite3 driver for Qore module.

        \param sqlite3 * a reference to already inicialized sqlite3 handler.
    */
    DLLLOCAL QoreSqlite3Connection(sqlite3* handler, const QoreEncoding* enc);

    DLLLOCAL ~QoreSqlite3Connection() {};

    /*! \brief Public access to the DB conection handler.

        \retval sqlite3* sqlite3 handler.
    */
    DLLLOCAL sqlite3* handler() { return m_handler; };

    //! sets the name of the pinned database of the connection, released when the connection is closed (qore#7605)
    DLLLOCAL void setPinnedName(const std::string& name) { m_pinned = name; }

    /*! \brief Start a transaction.
        Error checking is left for sqlite3 engine.

        \retval bool true for success; false for any error.
    */
    DLLLOCAL bool begin(ExceptionSink* xsink);

    /*! \brief Preforms a COMMIT statement without any transaction checking.
        Error checking is left for sqlite3 engine.

        \retval bool true for success; false for any error.
    */
    DLLLOCAL bool commit(ExceptionSink* xsink);

    /*! \brief Preforms a ROLLBACK statement without any transaction checking.
        Error checking is left for sqlite3 engine.

        \retval bool true for success; false for any error.
    */
    DLLLOCAL bool rollback(ExceptionSink* xsink);

    /*! \brief Close active sqlite3 handler.

        \retval bool true on success; false on error.
    */
    DLLLOCAL bool close();

    /*! \brief Get sqlite3 backend version.

        Sqlite DB engine is "serverless" so there is only this method
        as we don't need any "client version". Qore DB API is using this
        method for both get*Version() methods.

        \retval char* A string with Sqlite3 library in use (format: X.Y.Z)
    */
    DLLLOCAL char* getServerVersion();

    //! Returns the Qore encoding to use for string data
    DLLLOCAL const QoreEncoding* getEncoding() {
        return enc;
    }

    //! Returns the maximum result size in bytes for a single query (0 = no limit; qore#10299)
    DLLLOCAL int64 getMaxResponseSize() const {
        return m_max_response_size;
    }

    DLLLOCAL int setOption(const char* opt, const QoreValue val, ExceptionSink* xsink) {
        if (!strcasecmp(opt, QORE_SQLITE3_OPT_MAX_RESPONSE_SIZE)) {
            return qore_sqlite3_parse_max_response_size(val, m_max_response_size, xsink);
        }
        xsink->raiseException("DBI:SQLITE3:OPTION-ERROR", "unknown option '%s'", opt);
        return -1;
    }

    DLLLOCAL QoreValue getOption(const char* opt) const {
        if (!strcasecmp(opt, QORE_SQLITE3_OPT_MAX_RESPONSE_SIZE)) {
            return m_max_response_size;
        }
        return QoreValue();
    }

private:
    //! The current sqlite3 connection.
    sqlite3* m_handler;
    //! the name of the pinned database, if any (qore#7605)
    std::string m_pinned;

    //! The character encoding touse for string data
    const QoreEncoding* enc;

    //! maximum result size in bytes for a single query (0 = no limit; qore#10299)
    int64 m_max_response_size = 0;
};

#endif
