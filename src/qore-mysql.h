/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    qore-mysql.h

    Qore Programming Language

    Copyright (C) 2003 - 2026 Qore Technologies, s.r.o.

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

#ifndef _QORE_MYSQL_H

#define _QORE_MYSQL_H

#include <config.h>

#include <qore/Qore.h>
#include <qore/QoreSandboxManager.h>

#ifndef QORE_HAS_DBI_CONNECT_DENIED_MSG
#error "qore-mysql-module requires Qore headers providing qore_dbi_msg_restricted() and qore_dbi_raise_connect_denied() (QORE_HAS_DBI_CONNECT_DENIED_MSG)"
#endif

#include "MysqlHost.h"
#include "MysqlRedact.h"

#include <mysql.h>
#include <errmsg.h>

#include <memory>
#include <string>
#include <vector>
#include <limits>

#if defined(QDBI_METHOD_BULK_LOAD_BEGIN) && defined(HAVE_MYSQL_SET_LOCAL_INFILE_HANDLER) \
        && defined(HAVE_MYSQL_OPT_LOCAL_INFILE) && defined(HAVE_MYSQL_COMMIT)
#define QORE_MYSQL_HAVE_BULK_LOAD
#endif

class QoreColumnarResult;

#if defined(MYSQL_VERSION_ID) && MYSQL_VERSION_ID >= 80000 && !defined(LIBMARIADB) && !defined(MARIADB_BASE_VERSION)
typedef bool my_bool;
#endif

#ifndef MYSQL_PORT
#define MYSQL_PORT 3306
#endif

#define MYSQL_OPT_COLLATION "collation"
#define QORE_MYSQL_OPT_CONNECT_TIMEOUT "connect-timeout"
#define QORE_MYSQL_OPT_NO_PROCESS_DEFAULTS "no-process-defaults"
#define QORE_MYSQL_OPT_MAX_RESPONSE_SIZE "max_response_size"

//! Reads a value of the no-process-defaults option
/** An option in a datasource string is text, which the conversions of Qore do not read as a boolean, so the text is read
    here; a value with no clear meaning is an error, as it would otherwise decide which login is used.

    @param v the value: a boolean, 0 or 1, or one of these texts in any case: true, false, yes, no, on, off, 1, 0
    @param on set to the value of the option
    @param xsink exception sink

    @return 0 for OK, -1 if an exception was raised
*/
static inline int qore_mysql_parse_no_process_defaults(const QoreValue& v, bool& on, ExceptionSink* xsink) {
    switch (v.getType()) {
        case NT_NOTHING:
            on = false;
            return 0;
        case NT_BOOLEAN:
            on = v.getAsBool();
            return 0;
        case NT_INT: {
            int64 i = v.getAsBigInt();
            if (i == 0 || i == 1) {
                on = i;
                return 0;
            }
            break;
        }
        case NT_STRING: {
            QoreStringDataHelper value(v);
            QoreString str(value.c_str(), value.size(), value.getEncoding());
            str.trim();
            static const char* const on_text[] = {"true", "yes", "on", "1"};
            static const char* const off_text[] = {"false", "no", "off", "0"};
            for (const char* t : on_text) {
                if (!strcasecmp(str.c_str(), t)) {
                    on = true;
                    return 0;
                }
            }
            for (const char* t : off_text) {
                if (!strcasecmp(str.c_str(), t)) {
                    on = false;
                    return 0;
                }
            }
            break;
        }
        default:
            break;
    }
    // the value is not shown, as it can be a part of a datasource string that was split in another way than intended
    xsink->raiseException("DBI:MYSQL:OPTION-ERROR", "the value of the '" QORE_MYSQL_OPT_NO_PROCESS_DEFAULTS "' option "
        "must be a boolean or one of the texts true, false, yes, no, on, off, 1 and 0");
    return -1;
}

//! Parses and validates the max_response_size option (integer >= 0, or strict base-10 integer string for datasource strings; qore#10299)
static inline int qore_mysql_parse_max_response_size(const QoreValue& v, int64& limit, ExceptionSink* xsink) {
    if (v.getType() == NT_INT) {
        int64 val = v.getAsBigInt();
        if (val < 0) {
            xsink->raiseException("DBI:MYSQL:OPTION-ERROR", "max_response_size must be >= 0 (got %lld)",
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
            xsink->raiseException("DBI:MYSQL:OPTION-ERROR",
                "max_response_size must be a non-negative integer (got empty string)");
            return -1;
        }
        if (*s == '-') {
            xsink->raiseException("DBI:MYSQL:OPTION-ERROR",
                "max_response_size must be >= 0 (got '%s')", s);
            return -1;
        }
        errno = 0;
        char* end = nullptr;
        long long val = strtoll(s, &end, 10);
        if (errno == ERANGE || !end || end == s || *end != '\0' || val < 0) {
            xsink->raiseException("DBI:MYSQL:OPTION-ERROR",
                "max_response_size must be a non-negative integer (got '%s')", s);
            return -1;
        }
        limit = static_cast<int64>(val);
        return 0;
    }
    xsink->raiseException("DBI:MYSQL:OPTION-ERROR",
        "max_response_size must be a non-negative integer (got type '%s')", v.getTypeName());
    return -1;
}

//! Determines if the options of a datasource ask for a login without any value of the process
/** The name of the option is compared without regard to case, as setOption() and the DBI layer do.  If it is given more
    than once in different spellings, one true value is enough.

    @param opts the options of the datasource; can be nullptr
    @param on set to true if the login must not use any value of the process
    @param xsink exception sink

    @return 0 for OK, -1 if an exception was raised
*/
static inline int qore_mysql_wants_no_process_defaults(const QoreHashNode* opts, bool& on, ExceptionSink* xsink) {
    on = false;
    if (opts) {
        ConstHashIterator hi(opts);
        while (hi.next()) {
            if (!strcasecmp(hi.getKey(), QORE_MYSQL_OPT_NO_PROCESS_DEFAULTS)) {
                bool value;
                if (qore_mysql_parse_no_process_defaults(hi.get(), value, xsink)) {
                    return -1;
                }
                on = on || value;
            }
        }
    }
    return 0;
}

class QoreMysqlConnection;
#ifdef QORE_MYSQL_HAVE_BULK_LOAD
class QoreMysqlBulkLoadState;
#endif

class MyResult {
private:
   //! what the driver uses of the description of a result column
   /** The array that mysql_fetch_fields() returns for a prepared statement belongs to the statement, not to the
       MYSQL_RES: the client library replaces or changes it when the statement is prepared or executed again, and frees
       it when the statement is closed.  The driver therefore works with a copy of its own.
   */
   struct Column {
      std::string name;
      unsigned long length;
      enum_field_types type;
      unsigned int flags;
      unsigned int decimals;
      unsigned int charsetnr;
   };
   std::vector<Column> field;
   int num_fields;
   MYSQL_BIND *bindbuf;
   struct bindInfo {
      my_bool mnull;
      long unsigned int mlen;
      //! true if a value of the unsigned integer column did not fit an int64 (issue #57)
      bool unsigned_overflow;
      //! set by mysql_stmt_fetch() when the value of the column does not fit its buffer (issue #59)
      my_bool merror;
   } *bi;
   QoreMysqlConnection* conn;
   const QoreEncoding* enc;
   uint64_t total_bytes = 0;
   int64 max_response_size = 0;
   bool limit_exceeded = false;

public:
   DLLLOCAL MyResult(QoreMysqlConnection* c, const QoreEncoding* n_enc)
      : num_fields(0), bindbuf(0), bi(0), conn(c), enc(n_enc) {
   }

   DLLLOCAL ~MyResult() {
      reset();
   }

   DLLLOCAL void reset() {
      if (bindbuf) {
      // delete buffer
         for (int i = 0; i < num_fields; i++) {
            switch (bindbuf[i].buffer_type) {
               case MYSQL_TYPE_DOUBLE:
               case MYSQL_TYPE_LONGLONG:
               case MYSQL_TYPE_STRING:
               case MYSQL_TYPE_BLOB:
                  if (bindbuf[i].buffer)
                     free(bindbuf[i].buffer);
                  break;

               case MYSQL_TYPE_DATETIME:
                  delete (MYSQL_TIME*)bindbuf[i].buffer;
                  break;

               // to avoid warnings
               default:
                  break;
            }
         }
         delete [] bindbuf;
         bindbuf = 0;
      }
      if (bi) {
         delete [] bi;
         bi = 0;
      }
      // after the buffers, which are freed by column
      field.clear();
      num_fields = 0;
      total_bytes = 0;
      max_response_size = 0;
      limit_exceeded = false;
   }

   //! copies the description of the statement's result columns; a statement without a result has none
   /** @return 0 = OK, -1 = the statement has result columns, but the client library did not describe them; the statement
       has the error, if the library reported one
   */
   DLLLOCAL int set(MYSQL_STMT* stmt) {
      reset();
      std::unique_ptr<MYSQL_RES, void (*)(MYSQL_RES*)> res(mysql_stmt_result_metadata(stmt), mysql_free_result);
      if (!res) {
         return mysql_stmt_field_count(stmt) ? -1 : 0;
      }
      const MYSQL_FIELD* fields = mysql_fetch_fields(res.get());
      const unsigned int count = mysql_num_fields(res.get());
      if (!fields && count) {
         return -1;
      }
      field.reserve(count);
      for (unsigned int i = 0; i < count; ++i) {
         const MYSQL_FIELD& f = fields[i];
         field.push_back({f.name ? f.name : "", f.length, f.type, f.flags, f.decimals, f.charsetnr});
      }
      num_fields = static_cast<int>(count);
      return 0;
   }

   DLLLOCAL operator bool() const {
      return (bool)num_fields;
   }

   DLLLOCAL int bind(MYSQL_STMT *stmt);
   //! Rebinds string/BLOB columns with zero-length buffers before draining unread rows so no previously stolen
   //! or freed buffer pointer can ever be written by mysql_stmt_fetch() (qore#10299).
   DLLLOCAL int bindZeroLengthForDrain(MYSQL_STMT* stmt) {
      if (!bindbuf || !num_fields) {
         return 0;
      }
      for (int i = 0; i < num_fields; ++i) {
         if (bindbuf[i].buffer_type == MYSQL_TYPE_STRING || bindbuf[i].buffer_type == MYSQL_TYPE_BLOB) {
            if (bindbuf[i].buffer) {
               free(bindbuf[i].buffer);
               bindbuf[i].buffer = nullptr;
            }
            bindbuf[i].buffer_length = 0;
         }
      }
      return mysql_stmt_bind_result(stmt, bindbuf) ? -1 : 0;
   }
   DLLLOCAL QoreValue getBoundColumnValue(int i, bool destructive = false);

   //! Counts server payload bytes plus 8 bytes per cell (minimum 8 bytes per row) for the current row (qore#10299)
   DLLLOCAL uint64_t currentRowBytes() const {
      if (num_fields <= 0) {
         return 8;
      }
      uint64_t row_bytes = 0;
      for (int i = 0; i < num_fields; ++i) {
         row_bytes += (bi[i].mnull ? 0 : static_cast<uint64_t>(bi[i].mlen)) + 8;
      }
      return row_bytes;
   }

   //! Checks and accumulates the current row's size against max_response_size (qore#10299)
   DLLLOCAL int checkResponseSize(ExceptionSink* xsink) {
      if (max_response_size <= 0) {
         return 0;
      }
      uint64_t row_bytes = currentRowBytes();
      uint64_t limit = static_cast<uint64_t>(max_response_size);
      if (row_bytes > limit - total_bytes) {
         limit_exceeded = true;
         xsink->raiseException("DBI:MYSQL:RESPONSE-SIZE-ERROR",
            "MySQL query result exceeded max_response_size limit of %lld bytes",
            static_cast<long long>(max_response_size));
         return -1;
      }
      total_bytes += row_bytes;
      return 0;
   }

   DLLLOCAL bool wasLimitExceeded() const {
      return limit_exceeded;
   }

   DLLLOCAL int64 getMaxResponseSize() const {
      return max_response_size;
   }

   DLLLOCAL bool isColumnNull(int i) const {
      return bi[i].mnull;
   }

   DLLLOCAL int64 getBoundInt64Value(int i) const {
      return *static_cast<int64*>(bindbuf[i].buffer);
   }

   //! returns true if the bound value of an unsigned integer column is too large for an int64, and records it for
   //! hasUnsignedOverflow() (issue #57)
   DLLLOCAL bool isBoundUnsignedOverInt64(int i) {
      if (bindbuf[i].is_unsigned
            && *static_cast<uint64_t*>(bindbuf[i].buffer) > static_cast<uint64_t>(std::numeric_limits<int64>::max())) {
         bi[i].unsigned_overflow = true;
         return true;
      }
      return false;
   }

   //! reads again each string or binary value of the current row that did not fit its buffer, into a buffer of its
   //! length, and binds the larger buffers for the next rows; returns -1 if another value was truncated (issue #59)
   DLLLOCAL int refetchTruncated(MYSQL_STMT* stmt, ExceptionSink* xsink);

   //! returns true if a value of the column read so far did not fit an int64 (issue #57)
   DLLLOCAL bool hasUnsignedOverflow(int i) const {
      return bi && bi[i].unsigned_overflow;
   }

   DLLLOCAL double getBoundDoubleValue(int i) const {
      return *static_cast<double*>(bindbuf[i].buffer);
   }

   DLLLOCAL const char* getBoundStringValue(int i) const {
      return static_cast<const char*>(bindbuf[i].buffer);
   }

   DLLLOCAL const char* getFieldName(int i) const {
      return field[i].name.c_str();
   }

   DLLLOCAL unsigned long getFieldMaxLength(int i) {
      return field[i].length;
   }

   DLLLOCAL enum_field_types getFieldType(int i) {
      return field[i].type;
   }

   DLLLOCAL unsigned int getFieldDecimals(int i) const {
      return field[i].decimals;
   }

   DLLLOCAL unsigned int getFieldFlags(int i) const {
      return field[i].flags;
   }

   // a charset number of 63 ("binary") marks BINARY/VARBINARY/BLOB columns;
   // see getBoundColumnValue(), which returns binary values for such columns
   DLLLOCAL unsigned int getFieldCharsetnr(int i) const {
      return field[i].charsetnr;
   }

   DLLLOCAL int getNumFields() {
      return num_fields;
   }

   DLLLOCAL QoreHashNode* getSingleRow(ExceptionSink* xsink);

   // returns a hash of empty lists keyed by column name
   DLLLOCAL void setupColumns(QoreHashNode& h);
};

// FIXME: do not assume byte widths
union my_val {
   MYSQL_TIME time;
   int i4;
   int64 i8;
   double f8;
   void *ptr;

   DLLLOCAL void assign(const QoreMysqlConnection& conn, const DateTime &d);
};

class QoreMysqlBindNode {
protected:
    DLLLOCAL ~QoreMysqlBindNode() {
        assert(!data.value);
        assert(!data.tstr);
    }

public:
    int bindtype;
    unsigned long len;

    struct {
        QoreValue value;   // value to be bound
        QoreStringNode *tstr;   // temporary string to be deleted
    } data;

    union my_val vbuf;
    QoreMysqlBindNode *next;

    // for value nodes
    DLLLOCAL QoreMysqlBindNode(QoreValue v) {
        bindtype = BN_VALUE;
        data.value = v.refSelf();
        data.tstr = 0;
        next = 0;
    }

    DLLLOCAL void del(ExceptionSink* xsink) {
        reset(xsink);
        delete this;
    }

    DLLLOCAL int reset(ExceptionSink* xsink) {
        if (data.tstr) {
            data.tstr->deref();
            data.tstr = 0;
        }
        if (data.value) {
            data.value.discard(xsink);
            data.value = QoreValue();
        }
        return *xsink ? -1 : 0;
    }

    DLLLOCAL int rebind(QoreValue v, ExceptionSink* xsink) {
        if (reset(xsink))
            return -1;
        data.value = v.refSelf();
        return 0;
    }

    DLLLOCAL int bindValue(const QoreMysqlConnection& conn, MYSQL_BIND *buf, ExceptionSink* xsink);

    //! returns true if a value of this type can be bound
    DLLLOCAL static bool canBind(const QoreValue& v) {
        switch (v.getType()) {
            case NT_NOTHING:
            case NT_NULL:
            case NT_STRING:
            case NT_DATE:
            case NT_BINARY:
            case NT_BOOLEAN:
            case NT_INT:
            case NT_FLOAT:
            case NT_NUMBER:
                return true;
            default:
                return false;
        }
    }
};

DLLLOCAL MYSQL* qore_mysql_init(Datasource *ds, ExceptionSink* xsink);
#ifdef QORE_MYSQL_HAVE_BULK_LOAD
//! Refuses every local file that the server asks for on a handle that no connection uses yet
DLLLOCAL void qore_mysql_deny_local_files(MYSQL* db);
#endif
//! Validates a connection timeout in seconds; zero selects the native client default.
DLLLOCAL int qore_mysql_connect_timeout(QoreValue value, unsigned int& timeout, ExceptionSink* xsink);
DLLLOCAL int mysql_set_collation(Datasource& ds, MYSQL* db, const char* collation_str, ExceptionSink* xsink);

//! exception argument key holding the SQLSTATE of a MySQL error
#define QORE_MYSQL_ALTERR "alterr"
//! exception argument key holding the MySQL-specific error number of a MySQL error
#define QORE_MYSQL_ALTERR_CODE "alterr_code"
//! exception argument key holding the diagnostic text of a MySQL error
#define QORE_MYSQL_ALTERR_DIAG "alterr_diag"

//! returns an exception argument hash describing a MySQL error
/** All three keys are always present, so that callers can classify an error from machine-readable
    codes without having to test for the presence of the keys first and without having to match the
    server's localized error text

    @param errnum the MySQL-specific error number (for example, 1213 for ER_LOCK_DEADLOCK)
    @param sqlstate the five-character SQLSTATE (for example, \c "40001"); may be null
    @param diag the diagnostic text for the error; may be null
    @param xsink the exception sink for the new hash

    @return the exception argument hash; always returns a value
*/
static inline QoreHashNode* qore_mysql_make_error_arg(unsigned int errnum, const char* sqlstate,
        const char* diag, ExceptionSink* xsink, bool include_diag = true, bool include_code = true) {
    ReferenceHolder<QoreHashNode> arg(new QoreHashNode(autoTypeInfo), xsink);
    arg->setKeyValue(QORE_MYSQL_ALTERR, new QoreStringNode(sqlstate ? sqlstate : ""), xsink);
    if (include_code) {
        arg->setKeyValue(QORE_MYSQL_ALTERR_CODE, static_cast<int64>(errnum), xsink);
    }
    if (include_diag) {
        arg->setKeyValue(QORE_MYSQL_ALTERR_DIAG, new QoreStringNode(diag ? diag : ""), xsink);
    }
    return arg.release();
}

//! returns true if the error of a request on an open connection says that the reply of the server was lost
/** The client library closes the connection with each of these errors.  With MariaDB Connector/C, a TLS connection that
    ends can be reported as CR_SSL_CONNECTION_ERROR instead of CR_SERVER_LOST, depending on the TLS library; on an open
    connection this code has no other meaning.
*/
static inline bool qore_mysql_reply_lost(unsigned int code) {
    switch (code) {
        case CR_SERVER_LOST:
        case CR_SSL_CONNECTION_ERROR:
#ifdef CR_SERVER_LOST_EXTENDED
        case CR_SERVER_LOST_EXTENDED:
#endif
#ifdef CR_ERR_NET_READ
        case CR_ERR_NET_READ:
#endif
            return true;
        default:
            return false;
    }
}

//! returns true if the connected (or handshaked) server reports itself as MariaDB (qore#10174)
static inline bool qore_mysql_is_mariadb(MYSQL* db) {
    const char* info = db ? mysql_get_server_info(db) : nullptr;
    return info && strstr(info, "MariaDB") != nullptr;
}

static inline bool qore_mysql_ds_is_mariadb(const Datasource& ds);

//! returns true if the MySQL/MariaDB error code belongs to the client library (not the server; qore#10174)
static inline bool qore_mysql_is_client_error(unsigned int code) {
    // MariaDB server error ER_SECURE_TRANSPORT_REQUIRED (2142) falls inside 2000..2999, outside all client codes
    // (CR_MIN_ERROR..2099); mysql_get_server_info() is cleared by Connector/C on failed connect, so classify 2142
    // directly as a server error
    if (code == 2142) {
        return false;
    }
    // standard MySQL/MariaDB client error range (2000..2999)
    if (code >= CR_MIN_ERROR && code <= CR_MAX_ERROR) {
        return true;
    }
    // MariaDB Connector/C client error range (5000..5999, e.g. CR_EVENT_CREATE_FAILED..CR_MARIADB_LAST_ERROR)
    if (code >= 5000 && code <= 5999) {
        return true;
    }
    return false;
}

//! returns true if the MySQL/MariaDB error code or SQLSTATE indicates a broken or lost connection (qore#10174)
static inline bool qore_mysql_connection_lost(unsigned int code, const char* state, bool is_mariadb) {
    if (qore_mysql_reply_lost(code)) {
        return true;
    }
    switch (code) {
        case CR_SERVER_GONE_ERROR:
        case CR_CONNECTION_ERROR:
        case CR_CONN_HOST_ERROR:
        case CR_UNKNOWN_HOST:
        case CR_IPSOCK_ERROR:
        case CR_SOCKET_CREATE_ERROR:
#ifdef CR_ERR_NET_WRITE
        case CR_ERR_NET_WRITE:
#endif
#ifdef CR_ERR_NET_UNCOMPRESS
        case CR_ERR_NET_UNCOMPRESS:
#endif
        case 1053: // ER_SERVER_SHUTDOWN
        case 1077: // ER_NORMAL_SHUTDOWN
        case 1079: // ER_SHUTDOWN_COMPLETE
        case 1080: // ER_FORCING_CLOSE
        case 1152: // ER_ABORTING_CONNECTION
        case 1158: // ER_NET_READ_ERROR
        case 1159: // ER_NET_READ_INTERRUPTED
        case 1160: // ER_NET_ERROR_ON_WRITE
        case 1161: // ER_NET_WRITE_INTERRUPTED
        case 1184: // ER_NEW_ABORTING_CONNECTION
            return true;
        case 1927: // ER_CONNECTION_KILLED (MariaDB, SQLSTATE 70100)
            return is_mariadb;
        case 3169: // ER_SESSION_WAS_KILLED (MySQL 8, SQLSTATE HY000)
        case 4031: // ER_CLIENT_INTERACTION_TIMEOUT (MySQL 8, SQLSTATE HY000; in MariaDB 4031 is ER_REFERENCED_TRG_DOES_NOT_EXIST)
            return !is_mariadb;
        default:
            break;
    }
    // SQLSTATE class "08" is Connection Exception (e.g. 08S01, 08004, 08003)
    if (state && state[0] == '0' && state[1] == '8') {
        return true;
    }
    return false;
}

//! Snapshot the native diagnostic before formatting the exception description or its structured argument.
struct MysqlDiagnostic {
    unsigned int code;
    const char* state;
    std::string text;
    bool omit_diag = false;
    bool omit_code = false;

    MysqlDiagnostic(const Datasource& ds, MYSQL* db, bool connecting = false)
        : code(mysql_errno(db)), state(mysql_sqlstate(db)) {
        init(ds, mysql_error(db), connecting, qore_mysql_is_mariadb(db));
    }

    MysqlDiagnostic(const Datasource& ds, MYSQL_STMT* stmt, MYSQL* db = nullptr)
        : code(mysql_stmt_errno(stmt)), state(mysql_stmt_sqlstate(stmt)) {
        init(ds, mysql_stmt_error(stmt), false, db ? qore_mysql_is_mariadb(db) : qore_mysql_ds_is_mariadb(ds));
    }

    void init(const Datasource& ds, const char* raw_msg, bool connecting, bool is_mariadb) {
        // for restricted callers whose connect failed or whose working connection was lost, emit fixed neutral text
        // with machine-readable error code / SQLSTATE and omit alterr_diag so no client library or server text is
        // exposed; when no connection was made and the code comes from the client library, omit alterr_code too
        // (qore#10174)
        if (qore_dbi_msg_restricted() && (connecting || qore_mysql_connection_lost(code, state, is_mariadb))) {
            omit_diag = true;
            bool has_server_code = code > 0 && !qore_mysql_is_client_error(code);
            bool has_state = state && *state && strcmp(state, "00000");
            if (connecting) {
                if (has_server_code) {
                    if (has_state) {
                        QoreStringMaker msg("the mysql server refused the connection (error %u, SQLSTATE %s)",
                            code, state);
                        text = msg.c_str();
                    } else {
                        QoreStringMaker msg("the mysql server refused the connection (error %u)", code);
                        text = msg.c_str();
                    }
                } else {
                    omit_code = true;
                    text = "cannot connect to the mysql server";
                }
            } else {
                if (has_server_code) {
                    if (has_state) {
                        QoreStringMaker msg("the connection to the mysql server was lost (error %u, SQLSTATE %s)",
                            code, state);
                        text = msg.c_str();
                    } else {
                        QoreStringMaker msg("the connection to the mysql server was lost (error %u)", code);
                        text = msg.c_str();
                    }
                } else {
                    text = "the connection to the mysql server was lost";
                }
            }
            return;
        }
        text = mysql_mask_diagnostic(raw_msg, ds.getUsername(), ds.getPassword(), ds.getDBName());
    }

    QoreHashNode* arg(ExceptionSink* xsink) const {
        return qore_mysql_make_error_arg(code, state, text.c_str(), xsink, !omit_diag, !omit_code);
    }

    void raise(ExceptionSink* xsink, const char* id, const char* prefix = "") const {
        xsink->raiseExceptionArg(id, arg(xsink), "%s%s", prefix, text.c_str());
    }

    void raiseNumbered(ExceptionSink* xsink, const char* id) const {
        if (omit_diag) {
            xsink->raiseExceptionArg(id, arg(xsink), "%s", text.c_str());
            return;
        }
        xsink->raiseExceptionArg(id, arg(xsink), "error %u: %s", code, text.c_str());
    }
};

//! fetches the next row of a statement's result set (qore#6497)
/** An error that the server reports while the rows are read, such as an error raised by a recursive query that
    reaches its recursion limit, is raised as an exception, so that a select does not return the rows read before it
    as its whole result.  The error is read from the statement and, if the statement reports none, from the
    connection.

    @param ds the datasource of the statement
    @param stmt the statement whose result set is read
    @param db the connection of the statement
    @param xsink the exception sink for the error
    @param res the result whose bound columns receive the row: a string or binary value longer than the buffer of
    its column is read again whole into it (issue #59); without it, such a value raises an error

    @return 1 if a row was fetched, 0 if there are no more rows, -1 if an error was raised
*/
static inline int qore_mysql_stmt_fetch(const Datasource& ds, MYSQL_STMT* stmt, MYSQL* db, ExceptionSink* xsink,
        MyResult* res = nullptr) {
    int rc = mysql_stmt_fetch(stmt);
    if (!rc) {
        if (res && res->checkResponseSize(xsink)) {
            return -1;
        }
        return 1;
    }
    if (rc == MYSQL_NO_DATA) {
        return 0;
    }
    if (rc == MYSQL_DATA_TRUNCATED) {
        // a string or binary value longer than its buffer is read again whole (issue #59)
        if (res) {
            if (!res->refetchTruncated(stmt, xsink)) {
                if (res->checkResponseSize(xsink)) {
                    return -1;
                }
                return 1;
            }
            if (*xsink) {
                return -1;
            }
        }
        // a value of the row does not fit the buffer that it is fetched into: the row and the rows after it would be
        // lost without an error (issue #57)
        xsink->raiseException("DBI:MYSQL:FETCH-ERROR", "a value of a row of the result does not fit the type that "
            "it is fetched as (data truncated)");
        return -1;
    }
    if (mysql_stmt_errno(stmt)) {
        MysqlDiagnostic(ds, stmt).raise(xsink, "DBI:MYSQL:FETCH-ERROR", "error fetching a row: ");
    } else if (db && mysql_errno(db)) {
        MysqlDiagnostic(ds, db).raise(xsink, "DBI:MYSQL:FETCH-ERROR", "error fetching a row: ");
    } else {
        xsink->raiseException("DBI:MYSQL:FETCH-ERROR", "error fetching a row; the server reported no error "
            "message");
    }
    return -1;
}

static inline bool wasInTransaction(Datasource *ds) {
#ifdef _QORE_HAS_DATASOURCE_ACTIVETRANSACTION
   return ds->activeTransaction();
#else
   return ds->isInTransaction();
#endif
}

#define OPT_NUM_OPTIMAL 0  // return numeric as int64 if it fits or "number" if not
#define OPT_NUM_STRING  1  // always return numeric types as strings
#define OPT_NUM_NUMERIC 2  // always return numeric types as "number"

#ifdef _QORE_HAS_DBI_OPTIONS
// return optimal numeric values if options are supported
#define OPT_NUM_DEFAULT OPT_NUM_OPTIMAL
#else
// return numeric values as strings if options are not supported -- for backwards-compatibility
#define OPT_NUM_DEFAULT OPT_NUM_STRING
#endif

class QoreMysqlConnection {
public:
    MYSQL* db;
    Datasource& ds;
    const AbstractQoreZoneInfo* server_tz;
    int numeric_support;
    std::string collation;
    unsigned int connect_timeout = 0;
    //! maximum result size in bytes for a single query (0 = no limit; qore#10299)
    int64 max_response_size = 0;
    //! true when a statement close aborted the socket because an unread rest exceeded the drain cap (qore#10299)
    bool aborted = false;
    //! the number of the connection to the server: it changes when the driver connects again
    /** a statement prepared on another connection has a statement handle that the client library detached when it
        closed that connection; it is prepared again before it is executed
    */
    unsigned connection_number = 0;
    //! true when the connection was lost in a transaction and made again: the transaction is lost
    /** cleared when the transaction ends (a rollback, or a commit, which is refused); while it is set, no statement
        is executed and no row is loaded, and a statement prepared in the lost transaction is not prepared again on
        the new connection, so that no part of the transaction runs outside of it
    */
    bool transaction_lost = false;
    //! the login uses no value of the process; applies when opening or reconnecting
    bool no_process_defaults = false;
#ifdef QORE_MYSQL_HAVE_BULK_LOAD
    QoreMysqlBulkLoadState* bulk_load;
#endif

    DLLLOCAL QoreMysqlConnection(MYSQL* d, Datasource& n_ds)
        : db(d), ds(n_ds),
        server_tz(currentTZ()),
        numeric_support(OPT_NUM_DEFAULT)
#ifdef QORE_MYSQL_HAVE_BULK_LOAD
        , bulk_load(nullptr)
#endif
        {
#ifdef QORE_MYSQL_HAVE_BULK_LOAD
        installLocalInfileHandler();
#endif
    }

    DLLLOCAL ~QoreMysqlConnection() {
#ifdef QORE_MYSQL_HAVE_BULK_LOAD
        if (bulk_load) {
            ExceptionSink xsink;
            bulkLoadEnd(false, &xsink);
        }
#endif
        mysql_close(db);
    }

    //! makes the lost connection again and replaces the statement handle with one of the new connection
    /** @return 0 for OK, -1 if an exception was raised; a transaction in progress is lost, which is an error also when
        there is a new connection
    */
    DLLLOCAL int reconnect(Datasource *ds, MYSQL_STMT *&stmt, ExceptionSink* xsink) {
        // throw an exception if a transaction is in progress
        if (wasInTransaction(ds)) {
            ReferenceHolder<QoreHashNode> arg(
                aborted ? new QoreHashNode(autoTypeInfo) : MysqlDiagnostic(*ds, stmt).arg(xsink), xsink);
            if (aborted) {
                arg->setKeyValue("transaction_lost", true, xsink);
            }
            xsink->raiseExceptionArg("DBI:MYSQL:CONNECTION-ERROR", arg.release(),
                "connection to MySQL database server lost while in a transaction; transaction has been lost");
            transaction_lost = true;
        }

#ifdef QORE_HAS_DBI_CHECK_RECONNECT
        // the reconnect is decided with the sandbox policies in force now, as an open of the connection would be
        // (qore#8669); a refused reconnect makes no connection, and the next use of the datasource reopens it
        // through Datasource::open(), which checks it again
        if (qore_dbi_check_reconnect(ds, xsink)) {
            // note: closes the connection and deletes this object; no member may be used after it
            ds->connectionAborted();
            return -1;
        }
#endif

        MYSQL *new_db = qore_mysql_init(ds, xsink);
        if (!new_db) {
            ds->connectionAborted();
            return -1;
        }
        if (!collation.empty() && mysql_set_collation(*ds, new_db, collation.c_str(), xsink)) {
            // the new connection is not used: it is closed, and the lost one is left for the next use to reconnect
            mysql_close(new_db);
            return -1;
        }

        printd(5, "mysql datasource %p reconnected after its connection was lost\n", ds);
        mysql_close(db);
        db = new_db;
        ++connection_number;
        aborted = false;
#ifdef QORE_MYSQL_HAVE_BULK_LOAD
        installLocalInfileHandler();
#endif

        if (wasInTransaction(ds))
            return -1;

        // reinitialize statement
        mysql_stmt_close(stmt);
        stmt = stmt_init(xsink);
        return stmt ? 0 : -1;
    }

    //! Reconnects a connection marked aborted by a prior SQLStatement close before a non-prepared query (qore#10299).
    DLLLOCAL int reconnectIfAborted(Datasource* ds, ExceptionSink* xsink) {
        if (!aborted) {
            return 0;
        }
        // a transaction in progress is lost; the connection is made again, and the transaction stays lost until it is
        // rolled back, as after reconnect()
        const bool in_transaction = wasInTransaction(ds);
        if (in_transaction) {
            ReferenceHolder<QoreHashNode> arg(new QoreHashNode(autoTypeInfo), xsink);
            arg->setKeyValue("transaction_lost", true, xsink);
            xsink->raiseExceptionArg("DBI:MYSQL:CONNECTION-ERROR", arg.release(),
                "connection to MySQL database server lost while in a transaction; transaction has been lost");
            transaction_lost = true;
        }
#ifdef QORE_HAS_DBI_CHECK_RECONNECT
        if (qore_dbi_check_reconnect(ds, xsink)) {
            ds->connectionAborted();
            return -1;
        }
#endif
        MYSQL* new_db = qore_mysql_init(ds, xsink);
        if (!new_db) {
            ds->connectionAborted();
            return -1;
        }
        if (!collation.empty() && mysql_set_collation(*ds, new_db, collation.c_str(), xsink)) {
            mysql_close(new_db);
            return -1;
        }
        mysql_close(db);
        db = new_db;
        ++connection_number;
        aborted = false;
#ifdef QORE_MYSQL_HAVE_BULK_LOAD
        installLocalInfileHandler();
#endif
        return in_transaction ? -1 : 0;
    }

    DLLLOCAL int commit() {
        return mysql_commit(db);
    }

    DLLLOCAL int rollback() {
        return mysql_rollback(db);
    }

    //! raises DBI:MYSQL:CONNECTION-ERROR with transaction_lost = True if the transaction was lost
    /** @return 0 if the transaction was not lost, -1 if an exception was raised
    */
    DLLLOCAL int checkTransactionLost(ExceptionSink* xsink) const {
        if (!transaction_lost) {
            return 0;
        }
        ReferenceHolder<QoreHashNode> arg(new QoreHashNode(autoTypeInfo), xsink);
        arg->setKeyValue("transaction_lost", true, xsink);
        xsink->raiseExceptionArg("DBI:MYSQL:CONNECTION-ERROR", arg.release(),
            "the connection to the MySQL database server was lost in the transaction, which has been lost; no "
            "statement is executed until the transaction is rolled back");
        return -1;
    }

    DLLLOCAL int q_errno() {
        return mysql_errno(db);
    }

    DLLLOCAL MYSQL_STMT *stmt_init(ExceptionSink* xsink) {
        MYSQL_STMT *stmt = mysql_stmt_init(db);
        if (!stmt)
            xsink->raiseException("DBI:MYSQL:ERROR", "error creating MySQL statement handle: out of memory");
        return stmt;
    }

    DLLLOCAL unsigned long getServerVersion() {
        return mysql_get_server_version(db);
    }

    DLLLOCAL int setOption(const char* opt, const QoreValue val, ExceptionSink* xsink) {
        if (!strcasecmp(opt, QORE_MYSQL_OPT_CONNECT_TIMEOUT)) {
            return qore_mysql_connect_timeout(val, connect_timeout, xsink);
        }
        if (!strcasecmp(opt, QORE_MYSQL_OPT_NO_PROCESS_DEFAULTS)) {
            return qore_mysql_parse_no_process_defaults(val, no_process_defaults, xsink);
        }
        if (!strcasecmp(opt, QORE_MYSQL_OPT_MAX_RESPONSE_SIZE)) {
            return qore_mysql_parse_max_response_size(val, max_response_size, xsink);
        }
        if (!strcasecmp(opt, DBI_OPT_NUMBER_OPT)) {
            numeric_support = OPT_NUM_OPTIMAL;
            return 0;
        }
        if (!strcasecmp(opt, DBI_OPT_NUMBER_STRING)) {
            numeric_support = OPT_NUM_STRING;
            return 0;
        }
        if (!strcasecmp(opt, DBI_OPT_NUMBER_NUMERIC)) {
            numeric_support = OPT_NUM_NUMERIC;
            return 0;
        }

        if (!strcasecmp(opt, MYSQL_OPT_COLLATION)) {
            assert(val.getType() == NT_STRING);
            QoreStringValueHelper str(val);
            std::string new_collation;
            if (str->empty()) {
                xsink->raiseException("MYSQL-OPTION-ERROR", "the 'collation' option requires a value; leaving with " \
                    "the current value: '%s'", collation.c_str());
                return -1;
            }
            new_collation = str->c_str();
            int rc = mysql_set_collation(ds, db, new_collation.c_str(), xsink);
            if (!rc) {
                collation = new_collation;
            }
            return rc;
        }

        assert(!strcasecmp(opt, DBI_OPT_TIMEZONE));
        assert(val.getType() == NT_STRING);
        QoreStringValueHelper str(val);
        const AbstractQoreZoneInfo* tz = find_create_timezone(str->c_str(), xsink);
        if (*xsink)
            return -1;
        server_tz = tz;
        return 0;
    }

    DLLLOCAL QoreValue getOption(const char* opt) {
        if (!strcasecmp(opt, QORE_MYSQL_OPT_CONNECT_TIMEOUT)) {
            return static_cast<int64>(connect_timeout);
        }
        if (!strcasecmp(opt, QORE_MYSQL_OPT_NO_PROCESS_DEFAULTS)) {
            return no_process_defaults;
        }
        if (!strcasecmp(opt, QORE_MYSQL_OPT_MAX_RESPONSE_SIZE)) {
            return max_response_size;
        }
        if (!strcasecmp(opt, DBI_OPT_NUMBER_OPT))
            return numeric_support == OPT_NUM_OPTIMAL;

        if (!strcasecmp(opt, DBI_OPT_NUMBER_STRING))
            return numeric_support == OPT_NUM_STRING;

        if (!strcasecmp(opt, DBI_OPT_NUMBER_NUMERIC))
            return numeric_support == OPT_NUM_NUMERIC;

        if (!strcasecmp(opt, MYSQL_OPT_COLLATION)) {
            if (collation.empty()) {
                return QoreValue();
            }
            return QoreValue(new QoreStringNode(collation));
        }

        assert(!strcasecmp(opt, DBI_OPT_TIMEZONE));
        return new QoreStringNode(tz_get_region_name(server_tz));
    }

    DLLLOCAL int64 getMaxResponseSize() const {
        return max_response_size;
    }

    DLLLOCAL int getNumeric() const {
        return numeric_support;
    }

    DLLLOCAL const AbstractQoreZoneInfo* getTZ() const {
        return server_tz;
    }

#ifdef QORE_MYSQL_HAVE_BULK_LOAD
    /** Installs the deny-by-default LOCAL INFILE callback dispatcher. */
    DLLLOCAL void installLocalInfileHandler();

    /** Starts a callback-driven native bulk load.
        @param table target table name
        @param columns ordered target column names
        @param options native bulk-load options, or `nullptr`
        @param xsink exception sink
        @return 0 when native loading started, 1 when dynamically unavailable, -1 on error
        @throw DBI:MYSQL:BULK-LOAD-ERROR for invalid input or MySQL failures
    */
    DLLLOCAL int bulkLoadBegin(const QoreString* table, const QoreListNode* columns,
        const QoreHashNode* options, ExceptionSink* xsink);

    /** Loads one hash-of-columns block with an in-memory LOCAL INFILE callback.
        @param rows hash of column names to equally-sized lists or broadcast scalar values
        @param xsink exception sink
        @return 0 on success, -1 on error
        @throw DBI:MYSQL:BULK-LOAD-ERROR for invalid rows, callback refusal, or MySQL failures
    */
    DLLLOCAL int bulkLoadRows(const QoreHashNode* rows, ExceptionSink* xsink);

    /** Releases or rolls back the internal native-load savepoint.
        @param success `true` to keep the loaded rows, `false` to roll them back
        @param xsink exception sink
        @return 0 on success, -1 on error
        @throw DBI:MYSQL:BULK-LOAD-ERROR when savepoint cleanup fails
    */
    DLLLOCAL int bulkLoadEnd(bool success, ExceptionSink* xsink);
#endif
};

class QoreMysqlBindGroup {
protected:
    QoreMysqlBindNode *head, *tail;
    QoreString *str;
    MYSQL_STMT *stmt;
    //! the number of the connection that the statement was prepared on (QoreMysqlConnection::connection_number)
    unsigned prepared_connection = 0;
    bool hasOutput;
    MYSQL_BIND *bind;
    //! true while the last bind failed: the statement is not executed until a whole bind succeeds
    /** set while the last bind has not succeeded; the statement is not executed until it is bound again
    */
    bool bind_failed = false;
    Datasource *ds;
    QoreMysqlConnection* mydata;
    int len;
    cstr_vector_t phl;
    MyResult myres;

    // returns -1 = error, 0 = OK, 1 = server doesn't support prepared statements
    DLLLOCAL int prepare(bool unsupported_ok, ExceptionSink* xsink);

    //! prepares and binds the statement again on the connection, which is not the one it was prepared on
    /** does not connect again: an error is raised, the statement keeps its handle, and the next execution prepares
        it again

        @return 0 for OK, -1 if an exception was raised
    */
    DLLLOCAL int prepareAgain(ExceptionSink* xsink);

    // returns -1 = error, 0 = OK
    DLLLOCAL int rebindArgs(const QoreListNode* args, ExceptionSink* xsink);
    DLLLOCAL int bindArgs(ExceptionSink* xsink);

    // returns -1 = error, 0 = OK
    DLLLOCAL inline int parse(const QoreListNode *args, ExceptionSink* xsink);
    DLLLOCAL inline void add(class QoreMysqlBindNode *c) {
        len++;
        if (!tail)
            head = c;
        else
            tail->next = c;
        tail = c;
    }

    DLLLOCAL int execIntern(ExceptionSink* xsink);

    //! reads the description of the statement's result columns; returns -1 = error, 0 = OK
    /** After an error, the result of a statement that was executed stays unread on the connection, which runs no other
        command until the statement is closed
    */
    DLLLOCAL int setResult(ExceptionSink* xsink);

    DLLLOCAL int getDataRows(QoreListNode& l, ExceptionSink* xsink, int max = -1);
    DLLLOCAL int getDataColumns(QoreHashNode& h, ExceptionSink* xsink, int max = -1, bool cols = false);
    //! describes an unsigned integer column with a value that an int cannot hold as a DECIMAL(20,0) number (issue #57)
    DLLLOCAL int describeUnsignedOverflow(QoreHashNode& desc, ExceptionSink* xsink);
#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
    DLLLOCAL QoreColumnarResult* getDataColumnar(int max, ExceptionSink* xsink);
#endif

    DLLLOCAL ~QoreMysqlBindGroup() {
        assert(!head);
        assert(!str);
        assert(!stmt);
        assert(!bind);
    }

public:
    DLLLOCAL QoreMysqlBindGroup(Datasource *ods)
    : head(0), tail(0), str(0), stmt(0), hasOutput(false), bind(0),
        ds(ods), mydata((QoreMysqlConnection *)ds->getPrivateData()), len(0),
        myres(mydata, ds->getQoreEncoding()) {
    }

    DLLLOCAL void del(ExceptionSink* xsink) {
        reset(xsink);
        delete this;
    }

    DLLLOCAL void reset(ExceptionSink* xsink, bool allow_abort_conn = true);

    // returns 0=OK, -1=error and exception raised, 1=statement cannot be prepared
    DLLLOCAL int prepareAndBind(const QoreString *ostr, const QoreListNode *args, ExceptionSink* xsink);

    DLLLOCAL void add(QoreValue v) {
        add(new QoreMysqlBindNode(v));
        printd(5, "QoreMysqlBindGroup::add() value: '%s'\n", v.getTypeName());
    }

    DLLLOCAL void add(char *name) {
        phl.push_back(name);
        hasOutput = true;
    }

    DLLLOCAL int affectedRows() const {
        assert(stmt);
        return mysql_stmt_affected_rows(stmt);
    }

    // also can be used like "select"
    DLLLOCAL QoreValue exec(ExceptionSink* xsink, bool cols = false);
#ifdef QDBI_METHOD_SELECT_TYPED
    DLLLOCAL QoreValue execTyped(ExceptionSink* xsink);
    DLLLOCAL QoreValue selectRowsTyped(ExceptionSink* xsink);
#endif
#ifdef QDBI_METHOD_SELECT_COLUMNAR
    DLLLOCAL QoreColumnarResult* selectColumnar(ExceptionSink* xsink);
#endif
    DLLLOCAL QoreValue selectRows(ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* selectRow(ExceptionSink* xsink);

    DLLLOCAL QoreHashNode* getOutputHash(ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* describe(ExceptionSink* xsink);
};

class QoreMysqlBindGroupHelper : public QoreMysqlBindGroup {
protected:
    ExceptionSink* xsink;

public:
    DLLLOCAL QoreMysqlBindGroupHelper(Datasource* ds, ExceptionSink* xs) : QoreMysqlBindGroup(ds), xsink(xs) {
    }

    DLLLOCAL ~QoreMysqlBindGroupHelper() {
        reset(xsink);
    }
};

class QoreMysqlPreparedStatement : public QoreMysqlBindGroup {
public:
    DLLLOCAL QoreMysqlPreparedStatement(Datasource* ds) : QoreMysqlBindGroup(ds) {
    }

    DLLLOCAL ~QoreMysqlPreparedStatement() {
    }

    // returns 0 for OK, -1 for error
    DLLLOCAL int prepare(const QoreString& sql, const QoreListNode* args, bool parse, ExceptionSink* xsink);
    DLLLOCAL int bind(const QoreListNode& l, ExceptionSink* xsink);
    DLLLOCAL int define(ExceptionSink* xsink);
    DLLLOCAL int exec(ExceptionSink* xsink);
    // describes the result columns of the prepared statement without executing it
    DLLLOCAL int execDescribe(ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* fetchRow(ExceptionSink* xsink);
    DLLLOCAL QoreListNode* fetchRows(int rows, ExceptionSink* xsink);
    DLLLOCAL QoreHashNode* fetchColumns(int rows, ExceptionSink* xsink);
#ifdef QDBI_METHOD_STMT_FETCH_COLUMNAR
    DLLLOCAL QoreColumnarResult* fetchColumnar(int rows, ExceptionSink* xsink);
#endif
    DLLLOCAL bool next(ExceptionSink* xsink);

private:
    //! true while next() has fetched a row into the result buffers that fetchRow() returns (issue #67)
    bool have_row = false;
};

static inline bool qore_mysql_ds_is_mariadb(const Datasource& ds) {
    const QoreMysqlConnection* conn = static_cast<const QoreMysqlConnection*>(ds.getPrivateData());
    return conn ? qore_mysql_is_mariadb(conn->db) : false;
}

#endif // _QORE_MYSQL_H
