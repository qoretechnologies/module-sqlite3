/*
    sqlite3executor.cc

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

#include "sqlite3executor.h"

#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
#include <qore/QoreBufferNode.h>
#include <qore/QoreColumnarResult.h>

#include <memory>
#include <vector>
#endif

#include <algorithm>
#include <cctype>
#include <string>

#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
namespace {
struct SqliteColumnarStorage {
    std::vector<int64> int_values;
    std::vector<double> float_values;
    std::vector<uint8_t> validity;
};

static size_t sqlite_columnar_bitmap_size(size_t size) {
    return (size + 7) / 8;
}

static void sqlite_columnar_set_validity_bit(std::vector<uint8_t>& validity, size_t index, bool valid) {
    size_t byte = index / 8;
    if (byte >= validity.size()) {
        validity.resize(byte + 1, 0);
    }

    uint8_t mask = uint8_t(1) << (index % 8);
    if (valid) {
        validity[byte] |= mask;
    } else {
        validity[byte] &= ~mask;
    }
}

static bool sqlite_columnar_is_valid(const std::vector<uint8_t>& validity, size_t index) {
    if (validity.empty()) {
        return true;
    }
    size_t byte = index / 8;
    return byte < validity.size() && (validity[byte] & (uint8_t(1) << (index % 8)));
}

enum class SqliteColumnarKind {
    Empty,
    Int64,
    Float64,
    List,
};

class SqliteColumnarBuilder {
public:
    SqliteColumnarBuilder(const char* n_name, ExceptionSink* xsink) : name(n_name), list(xsink) {
    }

    const char* getName() const {
        return name.c_str();
    }

    int append(sqlite3_stmt* stmt, int column_index, ExceptionSink* xsink) {
        int type = sqlite3_column_type(stmt, column_index);
        if (kind == SqliteColumnarKind::List) {
            return appendList(stmt, column_index, xsink);
        }

        if (type == SQLITE_NULL) {
            appendNull();
            return 0;
        }

        switch (type) {
            case SQLITE_INTEGER:
                if (kind == SqliteColumnarKind::Empty) {
                    initDense(SqliteColumnarKind::Int64);
                } else if (kind != SqliteColumnarKind::Int64) {
                    if (fallbackToList(xsink)) {
                        return -1;
                    }
                    return appendList(stmt, column_index, xsink);
                }
                storage->int_values.push_back(sqlite3_column_int64(stmt, column_index));
                appendValid();
                return 0;

            case SQLITE_FLOAT:
                if (kind == SqliteColumnarKind::Empty) {
                    initDense(SqliteColumnarKind::Float64);
                } else if (kind != SqliteColumnarKind::Float64) {
                    if (fallbackToList(xsink)) {
                        return -1;
                    }
                    return appendList(stmt, column_index, xsink);
                }
                storage->float_values.push_back(sqlite3_column_double(stmt, column_index));
                appendValid();
                return 0;

            default:
                if (fallbackToList(xsink)) {
                    return -1;
                }
                return appendList(stmt, column_index, xsink);
        }
    }

    QoreValue finish(ExceptionSink* xsink) {
        if (kind == SqliteColumnarKind::List) {
            return list.release();
        }
        if (kind == SqliteColumnarKind::Empty) {
            ReferenceHolder<QoreListNode> rv(new QoreListNode(autoTypeInfo), xsink);
            for (size_t i = 0; i < row_count; ++i) {
                if (i && !(i % 100) && qore_check_cancel(xsink)) {
                    return QoreValue();
                }
                rv->push(null(), xsink);
                if (*xsink) {
                    return QoreValue();
                }
            }
            return rv.release();
        }

        assert(storage);
        QoreBufferElementType element_type = kind == SqliteColumnarKind::Float64
            ? QoreBufferElementType::Float64
            : QoreBufferElementType::Int64;
        const void* data = element_type == QoreBufferElementType::Float64
            ? static_cast<const void*>(storage->float_values.empty() ? nullptr : storage->float_values.data())
            : static_cast<const void*>(storage->int_values.empty() ? nullptr : storage->int_values.data());
        bool nullable = null_count > 0;
        const uint8_t* validity = nullable && !storage->validity.empty() ? storage->validity.data() : nullptr;
        return QoreBufferNode::wrapExternalStorage(element_type, nullable, row_count, data, validity, storage,
            null_count, xsink);
    }

private:
    void initDense(SqliteColumnarKind n_kind) {
        assert(kind == SqliteColumnarKind::Empty);
        kind = n_kind;
        storage.reset(new SqliteColumnarStorage);
        if (!row_count) {
            return;
        }

        storage->validity.resize(sqlite_columnar_bitmap_size(row_count), 0);
        if (kind == SqliteColumnarKind::Float64) {
            storage->float_values.resize(row_count, 0.0);
        } else {
            storage->int_values.resize(row_count, 0);
        }
    }

    void ensureValidity() {
        assert(storage);
        if (!storage->validity.empty()) {
            storage->validity.resize(sqlite_columnar_bitmap_size(row_count + 1), 0);
            return;
        }

        storage->validity.resize(sqlite_columnar_bitmap_size(row_count + 1), 0xff);
    }

    void appendNull() {
        if (kind == SqliteColumnarKind::Empty) {
            ++null_count;
            ++row_count;
            return;
        }

        ensureValidity();
        sqlite_columnar_set_validity_bit(storage->validity, row_count, false);
        if (kind == SqliteColumnarKind::Float64) {
            storage->float_values.push_back(0.0);
        } else {
            storage->int_values.push_back(0);
        }
        ++null_count;
        ++row_count;
    }

    void appendValid() {
        if (storage && !storage->validity.empty()) {
            sqlite_columnar_set_validity_bit(storage->validity, row_count, true);
        }
        ++row_count;
    }

    int fallbackToList(ExceptionSink* xsink) {
        if (kind == SqliteColumnarKind::List) {
            return 0;
        }

        list = new QoreListNode(autoTypeInfo);
        for (size_t i = 0; i < row_count; ++i) {
            if (i && !(i % 100) && qore_check_cancel(xsink)) {
                return -1;
            }

            if (kind == SqliteColumnarKind::Empty || !sqlite_columnar_is_valid(storage->validity, i)) {
                list->push(null(), xsink);
            } else if (kind == SqliteColumnarKind::Float64) {
                list->push(storage->float_values[i], xsink);
            } else {
                list->push(storage->int_values[i], xsink);
            }
            if (*xsink) {
                return -1;
            }
        }

        kind = SqliteColumnarKind::List;
        storage.reset();
        null_count = 0;
        return 0;
    }

    int appendList(sqlite3_stmt* stmt, int column_index, ExceptionSink* xsink) {
        ValueHolder value(QoreSqlite3ExecBase::columnValue(stmt, column_index, xsink), xsink);
        if (*xsink) {
            return -1;
        }

        list->push(value.release(), xsink);
        if (*xsink) {
            return -1;
        }
        ++row_count;
        return 0;
    }

    std::string name;
    SqliteColumnarKind kind = SqliteColumnarKind::Empty;
    std::shared_ptr<SqliteColumnarStorage> storage;
    ReferenceHolder<QoreListNode> list;
    size_t row_count = 0;
    int64_t null_count = 0;
};
}
#endif

//! Adds a list for each column key to the hash, and gives the list of each column by index
/** Columns with the same name share the list of their key.
*/
static int qore_sqlite3_key_lists(const std::vector<std::string>& keys, QoreHashNode& hash,
        std::vector<QoreListNode*>& lists, ExceptionSink* xsink) {
    lists.clear();
    lists.reserve(keys.size());
    for (const std::string& key : keys) {
        QoreListNode* list = hash.getKeyValue(key.c_str()).get<QoreListNode>();
        if (!list) {
            list = new QoreListNode(autoTypeInfo);
            hash.setKeyValue(key.c_str(), list, xsink);
            if (*xsink) {
                return -1;
            }
        }
        lists.push_back(list);
    }
    return 0;
}

//! Makes the column keys of the current result of the statement and a list for each of them in the hash
static int qore_sqlite3_column_lists(sqlite3_stmt* stmt, QoreHashNode& hash, std::vector<QoreListNode*>& lists,
        ExceptionSink* xsink) {
    std::vector<std::string> keys;
    if (qore_sqlite3_column_keys(stmt, keys, xsink)) {
        return -1;
    }
    return qore_sqlite3_key_lists(keys, hash, lists, xsink);
}

int QoreSqlite3ExecBase::parseForBind(QoreString& str, const QoreListNode* args, ExceptionSink* xsink) {
    char quote = 0;
    const char *p = str.c_str();
    // values are pasted in the encoding of the statement text
    QoreString tmp(str.getEncoding());
    int index = 0;
    int nParams = 0;

    while (*p) {
        // Skip comments outside of quoted text; an unterminated comment runs to the end of the SQL
        if (!quote && p[0] == '-' && p[1] == '-') {
            p += 2;
            while (*p && *p != '\n') {
                ++p;
            }
            continue;
        }
        if (!quote && p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                ++p;
            }
            if (*p) {
                p += 2;
            }
            continue;
        }

        // Track quoted text (string literals and quoted identifiers) to avoid processing % inside it
        if (!quote && ((*p) == '\'' || (*p) == '\"' || (*p) == '`' || (*p) == '[')) {
            // Starting quoted text; a '[' identifier ends with ']'
            quote = (*p) == '[' ? ']' : *p;
            ++p;
            continue;
        }
        if (quote && (*p) == quote) {
            // Handle SQL-style escaped quotes by doubling (e.g., 'don''t'); ']' has no escape form
            if (quote != ']' && p[1] == quote) {
                p += 2;
                continue;
            }
            // Closing quote: leave quoted text
            quote = '\0';
            ++p;
            continue;
        }

        // Skip non-% characters and % inside quotes
        if (quote || (*p) != '%') {
            ++p;
            continue;
        }

        // found value marker outside quotes
        int offset = p - str.c_str();

        p++;
        const QoreValue v = args ? args->retrieveEntry(index++) : QoreValue();

        if ((*p) == 'd') {
            DBI_concat_numeric(&tmp, v);
            str.replace(offset, 2, tmp.c_str());
            p = str.c_str() + offset + tmp.strlen();
            tmp.clear();
            continue;
        }
        if ((*p) == 's') {
            if (DBI_concat_string(&tmp, v, xsink))
                return -1;
            // all of the value's bytes (text with a zero byte is refused before it is prepared)
            str.replace(offset, 2, &tmp, xsink);
            if (*xsink) {
                return -1;
            }
            p = str.c_str() + offset + tmp.size();
            tmp.clear();
            continue;
        }
        if ((*p) != 'v') {
            xsink->raiseException("SQLITE3-PARSE-EXCEPTION",
                                  "invalid value specification (expecting '%%v', '%%d', or '%%s', got %%%c)", *p);
            return -1;
        }
        ++p;
        if (isalpha(*p)) {
            xsink->raiseException("SQLITE3-PARSE-EXCEPTION",
                                  "invalid value specification (expecting '%%v', '%%d', or '%%s', got %%v%c*)", *p);
            return -1;
        }

        // replace value marker with "?<num>" - sqlite3 binding
        // find byte offset in case string buffer is reallocated with replace()
        ++nParams;
        tmp.sprintf("?%d", nParams);
        str.replace(offset, 2, tmp.c_str());
        p = str.c_str() + offset + tmp.strlen();
        tmp.clear();

        if (!m_realArgs) {
            m_realArgs = new QoreListNode(autoTypeInfo);
        }
        m_realArgs->push(v.refSelf(), xsink);
    }

    return 0;
}

int QoreSqlite3ExecBase::bindParameters(sqlite3_stmt* stmt, ExceptionSink* xsink) {
    qore_type_t argType;
    QoreValue arg;

    for (int i = 0; i < sqlite3_bind_parameter_count(stmt); ++i)     {
        // SQL with SQLite's own placeholders and no %v has no list of values until bind() gives one: no value is NULL;
        // a value may be stored as a weak or opaque reference in the list of values; its target is bound
        arg = m_realArgs ? m_realArgs->retrieveEntry(i).resolveIndirect() : QoreValue();
        argType = arg.getType();

        switch (argType) {
            case NT_NOTHING:
            case NT_NULL:
                if (SQLITE_OK != sqlite3_bind_null(stmt, i+1)) {
                    xsink->raiseException("SQLITE3-BIND-EXCEPTION", "Failed to bind NULL");
                    return -1;
                }
                break;
            case NT_INT:
                if (SQLITE_OK != sqlite3_bind_int64(stmt, i+1, arg.getAsBigInt())) {
                    xsink->raiseException("SQLITE3-BIND-EXCEPTION", "Failed to bind integer");
                    return -1;
                }
                break;
            case NT_FLOAT:
                if (SQLITE_OK != sqlite3_bind_double(stmt, i+1, arg.getAsFloat())) {
                    xsink->raiseException("SQLITE3-BIND-EXCEPTION", "Failed to bind double/float");
                    return -1;
                }
                break;
            case NT_STRING: {
                // SQLite text is UTF-8
                TempEncodingHelper s(arg.get<const QoreStringNode>(), QCS_UTF8, xsink);
                if (!s) {
                    return -1;
                }
                if (SQLITE_OK != sqlite3_bind_text(stmt, i+1, s->c_str(), s->size(), SQLITE_TRANSIENT)) {
                    xsink->raiseException("SQLITE3-BIND-EXCEPTION", "Failed to bind string");
                    return -1;
                }
                break;
            }
            case NT_BOOLEAN:
                if (SQLITE_OK != sqlite3_bind_int64(stmt, i+1, arg.getAsBool())) {
                    xsink->raiseException("SQLITE3-BIND-EXCEPTION", "Failed to bind bool");
                    return -1;
                }
                break;
            case NT_DATE: {
                const DateTimeNode* d = arg.get<const DateTimeNode>();
                QoreString str;
                d->format(str, "IF");
                if (SQLITE_OK != sqlite3_bind_text(stmt, i+1, str.c_str(), str.strlen(), SQLITE_TRANSIENT)) {
                    xsink->raiseException("SQLITE3-BIND-EXCEPTION", "Failed to bind date '%s' as string",
                        str.c_str());
                    return -1;
                }
                break;
            }
            case NT_NUMBER: {
                const QoreNumberNode* n = arg.get<const QoreNumberNode>();
                QoreString str;
                n->toString(str);
                if (SQLITE_OK != sqlite3_bind_text(stmt, i+1, str.c_str(), str.strlen(), SQLITE_TRANSIENT)) {
                    xsink->raiseException("SQLITE3-BIND-EXCEPTION", "Failed to bind number '%s' as string",
                        str.c_str());
                    return -1;
                }
                break;
            }
            case NT_BINARY: {
                const BinaryNode* b = arg.get<const BinaryNode>();
                if (SQLITE_OK != sqlite3_bind_blob(stmt, i+1, b->getPtr(), b->size(), SQLITE_TRANSIENT)) {
                    xsink->raiseException("SQLITE3-BIND-EXCEPTION", "Failed to bind BLOB");
                    return -1;
                }
                break;
            }
            default:
                xsink->raiseException("SQLITE3-BIND-EXCEPTION", "Cannot bind unsupported type '%s'",
                    arg.getTypeName());
                return -1;
        } // switch
    } // for
    return 0;
}

QoreValue QoreSqlite3ExecBase::columnValue(sqlite3_stmt * stmt, int index, ExceptionSink* xsink) {
    int columnType = sqlite3_column_type(stmt, index);

    switch (columnType) {
        case SQLITE_INTEGER:
            return sqlite3_column_int64(stmt, index);

        case SQLITE_FLOAT:
            return sqlite3_column_double(stmt, index);

        case SQLITE_BLOB: {
            int nBlob = sqlite3_column_bytes(stmt, index);
            if (nBlob <= 0) {
                return new BinaryNode();
            }
            const void* src = sqlite3_column_blob(stmt, index);
            if (!src) {
                return new BinaryNode();
            }
            unsigned char *zBlob = (unsigned char *)malloc(static_cast<size_t>(nBlob));
            if (!zBlob) {
                if (xsink) {
                    xsink->outOfMemory();
                }
                return QoreValue();
            }
            memcpy(zBlob, src, static_cast<size_t>(nBlob));
            return new BinaryNode(zBlob, nBlob);
        }

        case SQLITE_NULL:
            return null();

        case SQLITE_TEXT:
        default:
            break;
    };

    // SQLite text is UTF-8
    const char* txt = (const char*)sqlite3_column_text(stmt, index);
    if (!txt) {
        return new QoreStringNode(QCS_UTF8);
    }
    return new QoreStringNode(txt, static_cast<size_t>(sqlite3_column_bytes(stmt, index)), QCS_UTF8);
}

//! Raises an SQLite error with its result codes in the exception argument
/** The description keeps the engine's message; the argument carries \c code (the primary result code) and
    \c extended_code (the extended result code), so callers can tell a constraint violation from any other
    error without matching the message text.
*/
static void raise_sqlite3_error(ExceptionSink* xsink, const char* err, sqlite3* db) {
    // a statement refused by the sandbox
    if (qore_sqlite3_take_auth_error(db, xsink)) {
        return;
    }
    // a statement interrupted by a cancellation, a sandbox limit or a Program interrupt
    if (qore_sqlite3_take_interrupt(db, xsink)) {
        return;
    }
    ReferenceHolder<QoreHashNode> arg(new QoreHashNode(autoTypeInfo), xsink);
    arg->setKeyValue("code", sqlite3_errcode(db), xsink);
    arg->setKeyValue("extended_code", sqlite3_extended_errcode(db), xsink);
    xsink->raiseExceptionArg(err, arg.release(), qore_sqlite3_message("sqlite3 error: ", sqlite3_errmsg(db)));
}

//! Raises an exception if a statement follows the first statement of the SQL
/** sqlite3_prepare_v2() compiles only the first statement of its SQL and returns the rest in its tail; the driver
    runs that one statement, so a statement in the tail would never run.  The tail is compiled statement by statement
    here, without running anything: whitespace, comments and empty statements (\c ;) compile to no statement, and
    anything else, including SQL that fails to compile, is an error.

    @param db the database handle
    @param tail the tail that sqlite3_prepare_v2() returned for the first statement
    @param err the exception code to raise
    @param xsink if an error occurs, the Qore-language exception info is added here

    @return 0 if no statement follows the first one, -1 if an exception was raised
*/
static int check_no_trailing_statement(sqlite3* db, const char* tail, const char* err, ExceptionSink* xsink) {
    while (tail && *tail) {
        if (qore_check_cancel(xsink)) {
            return -1;
        }
        sqlite3_stmt* next = nullptr;
        const char* rest = nullptr;
        int rc = sqlite3_prepare_v2(db, tail, -1, &next, &rest);
        if (next) {
            sqlite3_finalize(next);
        }
        if (rc != SQLITE_OK || next) {
            // a statement that the sandbox refused is reported as a statement that would not be run
            if (rc != SQLITE_OK) {
                ExceptionSink ignored;
                qore_sqlite3_take_auth_error(nullptr, &ignored);
            }
            while (isspace(static_cast<unsigned char>(*tail))) {
                ++tail;
            }
            xsink->raiseException(err, qore_sqlite3_message("the SQL has more than one statement, but the sqlite3 "
                "driver runs only one statement at a time; the SQL after the first statement would not be run: ",
                tail));
            return -1;
        }
        // whitespace, comments or an empty statement: nothing more to compile, or the rest of the tail
        if (!rest || rest == tail) {
            break;
        }
        tail = rest;
    }
    return 0;
}

//! Counts payload bytes plus 8 bytes per cell (minimum 8 bytes per row) for the current SQLite3 row (qore#10299)
static inline uint64_t qore_sqlite3_row_bytes(sqlite3_stmt* stmt) {
    int ncols = sqlite3_column_count(stmt);
    if (ncols <= 0) {
        return 8;
    }
    uint64_t row_bytes = 0;
    for (int i = 0; i < ncols; ++i) {
        uint64_t cell_bytes = 0;
        switch (sqlite3_column_type(stmt, i)) {
            case SQLITE_NULL:
                cell_bytes = 0;
                break;
            case SQLITE_INTEGER:
                cell_bytes = sizeof(int64);
                break;
            case SQLITE_FLOAT:
                cell_bytes = sizeof(double);
                break;
            default: {
                int n = sqlite3_column_bytes(stmt, i);
                cell_bytes = n > 0 ? static_cast<uint64_t>(n) : 0;
                break;
            }
        }
        row_bytes += cell_bytes + 8;
    }
    return row_bytes;
}

QoreSqlite3Executor::QoreSqlite3Executor(sqlite3* handler, const QoreEncoding* enc, ExceptionSink* xsink,
        int64 max_response_size)
        : QoreSqlite3ExecBase(enc, new QoreListNode(autoTypeInfo)), m_handler(handler),
          m_max_response_size(max_response_size) {
}

QoreSqlite3Executor::~QoreSqlite3Executor() {
}

QoreValue QoreSqlite3Executor::exec(
        Datasource *ds,
        const QoreString *qstr,
        const QoreListNode *args,
        ExceptionSink* xsink) {
    ReferenceHolder<QoreHashNode> hash(reinterpret_cast<QoreHashNode*>(select_internal(ds, qstr, args, true,
        "SQLITE3-EXEC", xsink)), xsink);
    if (*xsink) {
        return QoreValue();
    }

    if (hash->size() > 0) {
        return hash.release();
    }

    return sqlite3_changes(m_handler);
}

QoreValue QoreSqlite3Executor::execRaw(
    Datasource *ds,
    const QoreString *qstr,
    ExceptionSink* xsink) {
    ReferenceHolder<QoreHashNode> hash(reinterpret_cast<QoreHashNode*>(select_internal(ds, qstr, 0, false,
        "SQLITE3-EXECRAW", xsink)), xsink);
    if (*xsink) {
        return QoreValue();
    }

    if (hash->size() > 0) {
        return hash.release();
    }

    return sqlite3_changes(m_handler);
}

QoreValue QoreSqlite3Executor::select(
    Datasource *ds,
    const QoreString *qstr,
    const QoreListNode *args,
    ExceptionSink* xsink) {
    ReferenceHolder<QoreHashNode> hash(reinterpret_cast<QoreHashNode*>(select_internal(ds, qstr, args, true,
            "SQLITE3-SELECT", xsink)), xsink);
    if (*xsink) {
        return QoreValue();
    }

    if (hash->size() > 0) {
        return hash.release();
    }

    return sqlite3_changes(m_handler);
}

QoreListNode* QoreSqlite3Executor::select_rows(
    Datasource *ds,
    const QoreString *qstr,
    const QoreListNode *args,
    ExceptionSink* xsink) {
    TempEncodingHelper qstr0(qstr, enc, xsink);
    if (*xsink) {
        return nullptr;
    }
    size_t len = qstr0->strlen();
    QoreString statement(qstr0.giveBuffer(), len, len + 1, enc);
    if (parseForBind(statement, args, xsink)) {
        xsink->raiseException("SQLITE3-SELECT-ROWS", "failed to parse bind variables");
        return nullptr;
    }

    // Check for interrupt before statement preparation
    if (qore_check_cancel(xsink)) {
        return nullptr;
    }

    sqlite3_stmt *stmt;
    const char* tail = nullptr;
    if (qore_sqlite3_check_zero_byte(statement, xsink)) {
        return nullptr;
    }
    int rc = sqlite3_prepare_v2(m_handler, statement.c_str(), -1, &stmt, &tail);
    if (rc != SQLITE_OK) {
        raise_sqlite3_error(xsink, "SQLITE3-SELECT-ROWS", m_handler);
        return nullptr;
    }
    ON_BLOCK_EXIT(sqlite3_finalize, stmt);
    if (check_no_trailing_statement(m_handler, tail, "SQLITE3-SELECT-ROWS", xsink)) {
        return nullptr;
    }

    if (bindParameters(stmt, xsink)) {
        xsink->raiseException("SQLITE3-SELECT-ROWS", "failed to bind variables");
        return nullptr;
    }

    ReferenceHolder<QoreListNode> res(new QoreListNode(autoTypeInfo), xsink);
    int row_count = 0;
    uint64_t total_bytes = 0;
    // the keys of the columns, made after the first step
    std::vector<std::string> keys;
    bool have_keys = false;

    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        // Check for interrupt periodically during fetch (every 100 rows)
        if ((row_count % 100) == 0 && qore_check_cancel(xsink)) {
            return nullptr;
        }
        if (m_max_response_size > 0) {
            uint64_t row_bytes = qore_sqlite3_row_bytes(stmt);
            uint64_t limit = static_cast<uint64_t>(m_max_response_size);
            if (row_bytes > limit - total_bytes) {
                xsink->raiseException("DBI:SQLITE3:RESPONSE-SIZE-ERROR",
                    "SQLite3 query result exceeded max_response_size limit of %lld bytes",
                    static_cast<long long>(m_max_response_size));
                return nullptr;
            }
            total_bytes += row_bytes;
        }
        ++row_count;

        if (!have_keys) {
            if (qore_sqlite3_column_keys(stmt, keys, xsink)) {
                return nullptr;
            }
            have_keys = true;
        }

        ReferenceHolder<QoreHashNode> head(new QoreHashNode(autoTypeInfo), xsink);

        for (int i = 0, e = static_cast<int>(keys.size()); i < e; ++i) {
            ValueHolder val(columnValue(stmt, i, xsink), xsink);
            if (*xsink) {
                return nullptr;
            }
            head->setKeyValue(keys[i].c_str(), val.release(), xsink);
        }
        res->push(head.release(), xsink);
    }

    if (rc != SQLITE_DONE) {
        raise_sqlite3_error(xsink, "SQLITE3-SELECT-ROWS", m_handler);
        return nullptr;
    }

    return res.release();
}

QoreHashNode* QoreSqlite3Executor::select_internal(
            Datasource *ds,
            const QoreString *qstr,
            const QoreListNode *args,
            bool binding,
            const char * calltype,
            ExceptionSink* xsink) {
    TempEncodingHelper qstr0(qstr, enc, xsink);
    if (*xsink) {
        return nullptr;
    }
    size_t len = qstr0->strlen();
    QoreString statement(qstr0.giveBuffer(), len, len + 1, enc);
    if (binding) {
        if (parseForBind(statement, args, xsink)) {
            xsink->raiseException(calltype, "failed to parse bind variables");
            return nullptr;
        }
    }

    // Check for interrupt before statement preparation
    if (qore_check_cancel(xsink)) {
        return nullptr;
    }

    sqlite3_stmt* stmt;
    const char* tail = nullptr;
    if (qore_sqlite3_check_zero_byte(statement, xsink)) {
        return nullptr;
    }
    int rc = sqlite3_prepare_v2(m_handler, statement.c_str(), -1, &stmt, &tail);
    if (rc != SQLITE_OK) {
        raise_sqlite3_error(xsink, calltype, m_handler);
        return nullptr;
    }
    ON_BLOCK_EXIT(sqlite3_finalize, stmt);
    if (check_no_trailing_statement(m_handler, tail, calltype, xsink)) {
        return nullptr;
    }

    if (binding && bindParameters(stmt, xsink)) {
        xsink->raiseException(calltype, "failed to bind variables");
        return nullptr;
    }

    // columns as keys, made after the first step, also for a result without rows
    ReferenceHolder<QoreHashNode> hash(new QoreHashNode(autoTypeInfo), xsink);
    std::vector<QoreListNode*> lists;
    rc = sqlite3_step(stmt);
    if ((rc == SQLITE_ROW || rc == SQLITE_DONE) && qore_sqlite3_column_lists(stmt, **hash, lists, xsink)) {
        return nullptr;
    }

    // fetch the results
    int row_count = 0;
    uint64_t total_bytes = 0;
    for (; rc == SQLITE_ROW; rc = sqlite3_step(stmt)) {
        // Check for interrupt periodically during fetch (every 100 rows)
        if ((row_count % 100) == 0 && qore_check_cancel(xsink)) {
            return nullptr;
        }
        if (m_max_response_size > 0) {
            uint64_t row_bytes = qore_sqlite3_row_bytes(stmt);
            uint64_t limit = static_cast<uint64_t>(m_max_response_size);
            if (row_bytes > limit - total_bytes) {
                xsink->raiseException("DBI:SQLITE3:RESPONSE-SIZE-ERROR",
                    "SQLite3 query result exceeded max_response_size limit of %lld bytes",
                    static_cast<long long>(m_max_response_size));
                return nullptr;
            }
            total_bytes += row_bytes;
        }
        ++row_count;

        for (int i = 0, e = static_cast<int>(lists.size()); i < e; ++i) {
            ValueHolder val(columnValue(stmt, i, xsink), xsink);
            if (*xsink) {
                return nullptr;
            }
            lists[i]->push(val.release(), xsink);
        }
    }

    if (rc != SQLITE_DONE) {
        raise_sqlite3_error(xsink, calltype, m_handler);
        return nullptr;
    }

    return hash.release();
}

int QoreSqlite3PreparedStatement::prepare(const QoreString& sql, const QoreListNode* args, bool parse,
        ExceptionSink* xsink) {
    assert(!this->sql);
    // create copy of string and convert encoding if necessary
    this->sql = sql.convertEncoding(enc, xsink);
    if (*xsink) {
        return -1;
    }

    assert(!m_realArgs);
    if (args) {
        assert(parse);
    }

    if (parse && parseForBind(*this->sql, args, xsink)) {
        xsink->raiseException("SQLITE3-PREPARE-ERROR", "failed to parse bind variables");
        return -1;
    }

    // Check for interrupt before statement preparation
    if (qore_check_cancel(xsink)) {
        return -1;
    }

    assert(!stmt);
    const char* tail = nullptr;
    if (qore_sqlite3_check_zero_byte(*this->sql, xsink)) {
        return -1;
    }
    int rc = sqlite3_prepare_v2(conn->handler(), this->sql->c_str(), -1, &stmt, &tail);
    if (rc != SQLITE_OK) {
        if (!qore_sqlite3_take_auth_error(conn->handler(), xsink)
            && !qore_sqlite3_take_interrupt(conn->handler(), xsink)) {
            xsink->raiseException("SQLITE3-PREPARE-ERROR", qore_sqlite3_message("", sqlite3_errmsg(conn->handler())));
        }
        return -1;
    }
    if (check_no_trailing_statement(conn->handler(), tail, "SQLITE3-PREPARE-ERROR", xsink)) {
        return -1;
    }

    if (sqlite3_bind_parameter_count(stmt) && bindParameters(stmt, xsink)) {
        bindFailed();
        xsink->raiseException("SQLITE3-PREPARE-ERROR", "failed to bind variables");
        return -1;
    }

    return 0;
}

void QoreSqlite3PreparedStatement::bindFailed() {
    // the positions bound before the failure have values of this bind, the others those of the last one
    sqlite3_clear_bindings(stmt);
    bind_failed = true;
}

int QoreSqlite3PreparedStatement::bind(const QoreListNode& l, ExceptionSink* xsink) {
    assert(stmt);

    int rc = sqlite3_reset(stmt);
    if (rc != SQLITE_OK) {
        xsink->raiseException("SQLITE3-STATEMENT-BIND-ERROR", qore_sqlite3_message(
            "failed to reset statement before binding: ", sqlite3_errmsg(conn->handler())));
        return -1;
    }

    // parseForBind() records the arguments supplied to prepare(); replace them with the values supplied to bind().
    // Without this assignment, prepare(sql) followed by bind(values) keeps the NOTHING placeholders captured during
    // prepare and silently binds NULL instead of the caller's values.
    m_realArgs = l.copy();
    if (sqlite3_bind_parameter_count(stmt) && bindParameters(stmt, xsink)) {
        bindFailed();
        xsink->raiseException("SQLITE3-STATEMENT-BIND-ERROR", "failed to bind variables");
        return -1;
    }
    bind_failed = false;
    return 0;
}

int QoreSqlite3PreparedStatement::exec(bool autocommit, ExceptionSink* xsink) {
    assert(sql);
    assert(stmt);
    assert(!sql_active);
    if (bind_failed) {
        xsink->raiseException("SQLITE3-STATEMENT-EXEC-ERROR", "the last bind of the statement's values failed: the "
            "statement is not executed until its values are bound again");
        return -1;
    }
    // Older cores leave the implicit BEGIN to the driver. begin() checks SQLite's transaction state
    // and does nothing if the core or the caller already started the transaction.
    if (!autocommit && !conn->begin(xsink)) {
        return -1;
    }
    int rc = sqlite3_reset(stmt);
    if (rc != SQLITE_OK) {
        xsink->raiseException("SQLITE3-STATEMENT-EXEC-ERROR", qore_sqlite3_message(
            "failed to reset statement before execution: ", sqlite3_errmsg(conn->handler())));
        return -1;
    }
    row_count = -1;
    response_bytes = 0;
    column_keys_set = false;

    // DML and DDL statements without results must be stepped by exec(); result-producing statements are stepped lazily
    // by next() and the fetch APIs. When count_changes is enabled, ordinary DML exposes one synthetic result column;
    // consume that result here while preserving actual RETURNING clauses and result-producing pragmas.
    int column_count = sqlite3_column_count(stmt);
    bool count_changes_result = false;
    if (!sqlite3_stmt_readonly(stmt) && column_count == 1) {
        const char* name = sqlite3_column_name(stmt, 0);
        count_changes_result = name && (!strcmp(name, "rows inserted") || !strcmp(name, "rows updated")
            || !strcmp(name, "rows deleted"));
    }
    if (!column_count || count_changes_result) {
        do {
            if (qore_check_cancel(xsink, "executing SQLite statement")) {
                return -1;
            }
            rc = sqlite3_step(stmt);
        } while (rc == SQLITE_ROW);
        if (rc != SQLITE_DONE) {
            raise_sqlite3_error(xsink, "SQLITE3-STATEMENT-EXEC-ERROR", conn->handler());
            return -1;
        }
        return 0;
    }
    sql_active = true;
    return 0;
}

bool QoreSqlite3PreparedStatement::next(ExceptionSink* xsink) {
    if (!sql_active) {
        return false;
    }
    assert(sql_active);

    // Check for interrupt before fetching next row
    if (xsink && qore_check_cancel(xsink)) {
        sql_active = false;
        return false;
    }

    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sql_active = false;
        // an error is not the end of the results
        if (rc != SQLITE_DONE && xsink) {
            raise_sqlite3_error(xsink, "SQLITE3-STATEMENT-FETCH-ERROR", conn->handler());
        }
        return false;
    }
    int64 max_limit = conn ? conn->getMaxResponseSize() : 0;
    if (max_limit > 0) {
        uint64_t row_bytes = qore_sqlite3_row_bytes(stmt);
        uint64_t limit = static_cast<uint64_t>(max_limit);
        if (response_bytes >= limit || row_bytes > limit - response_bytes) {
            sql_active = false;
            if (xsink) {
                xsink->raiseException("DBI:SQLITE3:RESPONSE-SIZE-ERROR",
                    "SQLite3 query result exceeded max_response_size limit of %lld bytes",
                    static_cast<long long>(max_limit));
            }
            return false;
        }
        response_bytes += row_bytes;
    }
    if (row_count == -1) {
        row_count = 1;
    } else {
        ++row_count;
    }
    return true;
}

QoreHashNode* QoreSqlite3PreparedStatement::getOutputHash(ExceptionSink* xsink, int maxrows) {
    assert(sql);
    assert(stmt);
    assert(sql_active);
    assert(row_count != -1);

    int end = maxrows > 0 ? row_count + maxrows : -1;

    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(autoTypeInfo), xsink);
    // the columns are made after the first step: for all rows also without a row, else with the first row
    bool have_row = next(xsink);
    if (*xsink) {
        return nullptr;
    }
    std::vector<QoreListNode*> lists;
    if (maxrows < 0 || have_row) {
        const std::vector<std::string>* keys = getColumnKeys(xsink);
        if (!keys || qore_sqlite3_key_lists(*keys, **rv, lists, xsink)) {
            return nullptr;
        }
    }

    // fetch the results
    while (have_row) {
        for (int i = 0, e = static_cast<int>(lists.size()); i < e; ++i) {
            ValueHolder val(columnValue(stmt, i, xsink), xsink);
            if (*xsink) {
                return nullptr;
            }
            lists[i]->push(val.release(), xsink);
        }

        if (maxrows > 0 && row_count == end) {
            break;
        }
        have_row = next(xsink);
        if (*xsink) {
            return nullptr;
        }
    }

    return rv.release();
}

QoreListNode* QoreSqlite3PreparedStatement::getOutputList(ExceptionSink* xsink, int maxrows) {
    assert(sql);
    assert(stmt);
    assert(sql_active);
    assert(row_count != -1);

    int end = maxrows > 0 ? row_count + maxrows : -1;

    ReferenceHolder<QoreListNode> rv(new QoreListNode(autoHashTypeInfo), xsink);
    while (next(xsink)) {
        if (*xsink) {
            return nullptr;
        }

        const std::vector<std::string>* keys = getColumnKeys(xsink);
        if (!keys) {
            return nullptr;
        }

        ReferenceHolder<QoreHashNode> head(new QoreHashNode(autoTypeInfo), xsink);

        for (int i = 0, e = static_cast<int>(keys->size()); i < e; ++i) {
            ValueHolder val(columnValue(stmt, i, xsink), xsink);
            if (*xsink) {
                return nullptr;
            }
            head->setKeyValue((*keys)[i].c_str(), val.release(), xsink);
        }
        rv->push(head.release(), xsink);

        if (maxrows > 0 && row_count == end) {
            break;
        }
    }
    if (*xsink) {
        return nullptr;
    }

    return rv.release();
}

QoreHashNode* QoreSqlite3PreparedStatement::fetchRow(ExceptionSink* xsink) {
    assert(sql);
    assert(stmt);

    if (!sql_active || row_count == -1) {
        xsink->raiseException("SQLITE3-FETCH-ROW-ERROR", "SQLStatement::next() must be called and return True before "
            " calling SQLStatement::fetchRow()");
        return nullptr;
    }

    const std::vector<std::string>* keys = getColumnKeys(xsink);
    if (!keys) {
        return nullptr;
    }

    ReferenceHolder<QoreHashNode> rv(new QoreHashNode(autoTypeInfo), xsink);

    for (int i = 0, e = static_cast<int>(keys->size()); i < e; ++i) {
        ValueHolder val(columnValue(stmt, i, xsink), xsink);
        if (*xsink) {
            return nullptr;
        }
        rv->setKeyValue((*keys)[i].c_str(), val.release(), xsink);
    }

    return rv.release();
}

QoreListNode* QoreSqlite3PreparedStatement::fetchRows(int rows, ExceptionSink* xsink) {
    assert(sql);
    assert(stmt);

    if (!sql_active) {
        xsink->raiseException("SQLITE3-FETCH-ROWS-ERROR", "SQL statement is inactive or has reached the end of the "
            "result set");
        return nullptr;
    }

    if (row_count == -1) {
        row_count = 0;
    }

    return getOutputList(xsink, rows);
}

QoreHashNode* QoreSqlite3PreparedStatement::fetchColumns(int rows, ExceptionSink* xsink) {
    assert(sql);
    assert(stmt);

    if (!sql_active) {
        xsink->raiseException("SQLITE3-FETCH-COLUMNS-ERROR", "SQL statement is inactive or has reached the end of "
            "the result set");
        return nullptr;
    }

    if (row_count == -1) {
        row_count = 0;
    }

    return getOutputHash(xsink, rows);
}

#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
QoreColumnarResult* QoreSqlite3PreparedStatement::fetchColumnar(int rows, ExceptionSink* xsink) {
    assert(sql);
    assert(stmt);

    if (!sql_active) {
        xsink->raiseException("SQLITE3-FETCH-COLUMNAR-ERROR", "SQL statement is inactive or has reached the end of "
            "the result set");
        return nullptr;
    }

    if (row_count == -1) {
        row_count = 0;
    }

    int end = rows > 0 ? row_count + rows : -1;

    // the columns are made after the first step
    bool have_row = next(xsink);
    if (*xsink) {
        return nullptr;
    }
    const std::vector<std::string>* keys = getColumnKeys(xsink);
    if (!keys) {
        return nullptr;
    }
    int column_count = static_cast<int>(keys->size());

    std::vector<std::unique_ptr<SqliteColumnarBuilder>> builders;
    builders.reserve(column_count);
    for (int i = 0; i < column_count; ++i) {
        if (i && !(i % 100) && qore_check_cancel(xsink, "initializing SQLite columnar result")) {
            return nullptr;
        }
        builders.emplace_back(new SqliteColumnarBuilder((*keys)[i].c_str(), xsink));
    }

    for (; have_row; have_row = next(xsink)) {
        for (int i = 0; i < column_count; ++i) {
            if (i && !(i % 100) && qore_check_cancel(xsink, "fetching SQLite columnar row")) {
                return nullptr;
            }
            if (builders[i]->append(stmt, i, xsink)) {
                return nullptr;
            }
        }

        if (rows > 0 && row_count == end) {
            break;
        }
    }
    if (*xsink) {
        return nullptr;
    }

    ReferenceHolder<QoreHashNode> columns(new QoreHashNode(autoTypeInfo), xsink);
    for (int i = 0; i < column_count; ++i) {
        if (i && !(i % 100) && qore_check_cancel(xsink, "finalizing SQLite columnar result")) {
            return nullptr;
        }
        columns->setKeyValue(builders[i]->getName(), builders[i]->finish(xsink), xsink);
        if (*xsink) {
            return nullptr;
        }
    }

    ReferenceHolder<QoreHashNode> desc(describe(xsink), xsink);
    if (*xsink) {
        return nullptr;
    }
    return QoreColumnarResult::fromColumnHash(*columns, *desc, xsink);
}
#endif

int QoreSqlite3PreparedStatement::rowsAffected() {
    return sqlite3_changes(conn->handler());
}

QoreHashNode* QoreSqlite3PreparedStatement::describe(ExceptionSink* xsink) {
    // set up hash for row
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);
    QoreString namestr("name");
    QoreString maxsizestr("maxsize");
    QoreString typestr("type");
    QoreString dbtypestr("native_type");
    QoreString internalstr("internal_id");
    QoreString nullablestr("nullable");

    // the names in the default encoding: the name of each column and its key
    std::vector<std::string> keys;
    if (qore_sqlite3_column_keys(stmt, keys, xsink)) {
        return nullptr;
    }

    for (int i = 0, e = static_cast<int>(keys.size()); i < e; ++i) {
        if (i && !(i % 100) && qore_check_cancel(xsink)) {
            return nullptr;
        }
        const char* declared_type = sqlite3_column_decltype(stmt, i);
        std::string normalized_type = declared_type ? declared_type : "";
        std::transform(normalized_type.begin(), normalized_type.end(), normalized_type.begin(),
            [](unsigned char c) { return std::toupper(c); });

        ReferenceHolder<QoreHashNode> col(new QoreHashNode(autoTypeInfo), xsink);
        col->setKeyValue(namestr, new QoreStringNode(keys[i].c_str(), keys[i].size(), QCS_DEFAULT), xsink);

        // SQLite uses dynamic typing, but sqlite3_column_decltype() exposes the declared type for direct table
        // columns without stepping (and therefore without consuming) the statement.  Apply SQLite's documented
        // affinity rules to provide the closest Qore type; expressions without a declared type remain untyped.
        const char* native_type = declared_type ? declared_type : "unknown";
        qore_type_t qtype = -1;
        int affinity = SQLITE_NULL;
        if (normalized_type.find("INT") != std::string::npos) {
            qtype = NT_INT;
            affinity = SQLITE_INTEGER;
        } else if (normalized_type.find("CHAR") != std::string::npos
                || normalized_type.find("CLOB") != std::string::npos
                || normalized_type.find("TEXT") != std::string::npos) {
            qtype = NT_STRING;
            affinity = SQLITE_TEXT;
        } else if (normalized_type.empty() || normalized_type.find("BLOB") != std::string::npos) {
            if (!normalized_type.empty()) {
                qtype = NT_BINARY;
                affinity = SQLITE_BLOB;
            }
        } else if (normalized_type.find("REAL") != std::string::npos
                || normalized_type.find("FLOA") != std::string::npos
                || normalized_type.find("DOUB") != std::string::npos) {
            qtype = NT_FLOAT;
            affinity = SQLITE_FLOAT;
        } else {
            qtype = NT_NUMBER;
            affinity = SQLITE_FLOAT;
        }

        col->setKeyValue(typestr, qtype, xsink);
        col->setKeyValue(dbtypestr, new QoreStringNode(native_type, QCS_UTF8), xsink);
        col->setKeyValue(maxsizestr, -1, xsink);
        col->setKeyValue(internalstr, affinity, xsink);
        // SQLite does not expose result-column nullability through the statement metadata API.  Conservatively
        // advertise nullable columns so consumers do not reject valid NULL results.
        col->setKeyValue(nullablestr, true, xsink);

        h->setKeyValue(keys[i].c_str(), col.release(), xsink);
        if (*xsink) {
            return nullptr;
        }
    }

    return h.release();
}

void QoreSqlite3PreparedStatement::reset(ExceptionSink* xsink) {
    if (stmt) {
        sqlite3_finalize(stmt);
        stmt = nullptr;
    }

    if (sql) {
        delete sql;
        sql = nullptr;
    }

    // ReferenceHolder handles deref automatically when assigned nullptr
    m_realArgs = nullptr;

    sql_active = false;
    row_count = -1;
    response_bytes = 0;
    column_keys_set = false;
}
