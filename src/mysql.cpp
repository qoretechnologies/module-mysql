/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    mysql.cpp

    Mysql Interface to Qore DBI layer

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

#include "qore-mysql.h"

#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
#include <qore/QoreBufferNode.h>
#include <qore/QoreColumnarResult.h>

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cctype>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <utility>
#endif
#include "qore-mysql-module.h"
#include "MysqlProcessDefaults.h"

#include <errmsg.h>

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <strings.h>

#include <mysqld_error.h>

#include <vector>
#include <string>
#include <climits>
#include <algorithm>
#include <cerrno>
#include <poll.h>
#include <cinttypes>
#include <limits>

typedef std::vector<std::string> strvec_t;

static void qore_mysql_module_init(QoreModuleInitContext& ctx, ExceptionSink& xsink);
static void qore_mysql_module_ns_init(QoreNamespace* rns, QoreNamespace* qns, ExceptionSink& xsink);
static void qore_mysql_module_delete();

extern "C" DLLEXPORT void mysql_qore_module_desc(QoreModuleInfo& mod_info) {
    mod_info.name = "mysql";
    mod_info.version = PACKAGE_VERSION;
#if defined(MARIADB_BASE_VERSION)
    mod_info.desc = "Mariadb/MySQL database driver";
#else
    mod_info.desc = "Mysql database driver";
#endif
    mod_info.author = "David Nichols <david@qore.org>";
    mod_info.url = "http://qore.org";
    mod_info.api_major = QORE_MODULE_API_MAJOR;
    mod_info.api_minor = QORE_MODULE_API_MINOR;
    mod_info.init = qore_mysql_module_init;
    mod_info.ns_init = qore_mysql_module_ns_init;
    mod_info.del = qore_mysql_module_delete;
#if defined(HAVE_MYSQL_CLIENT_LICENSE) || defined(MARIADB_BASE_VERSION)
    mod_info.license = QL_LGPL;
    mod_info.license_str = "LGPL 2.1";
#else
    mod_info.license = QL_GPL;
    mod_info.license_str = "GPL 2.1";
#endif
}

// driver capabilities
static int mysql_caps = DBI_CAP_NONE
#ifdef QORE_HAVE_DBI_DESTINATION_OPTIONS
   // the driver declares the options that choose the connection: only no-process-defaults does, so the setters of its
   // other options are not counted as code that chose the connection in the sandbox checks of the Qore library
   // (qore#8346)
   | DBI_CAP_DESTINATION_OPTIONS
#endif
#ifdef HAVE_MYSQL_COMMIT
   | DBI_CAP_TRANSACTION_MANAGEMENT
#endif
#ifdef HAVE_MYSQL_SET_CHARACTER_SET
   | DBI_CAP_CHARSET_SUPPORT
#endif
   | DBI_CAP_STORED_PROCEDURES | DBI_CAP_LOB_SUPPORT | DBI_CAP_BIND_BY_VALUE
   | DBI_CAP_HAS_NUMBER_SUPPORT
   | DBI_CAP_HAS_EXECRAW
   | DBI_CAP_SERVER_TIME_ZONE
#ifdef QDBI_METHOD_SELECT_TYPED
   | DBI_CAP_HAS_TYPED_SELECT
#endif
#ifdef QDBI_METHOD_SELECT_COLUMNAR
   | DBI_CAP_HAS_COLUMNAR_SELECT
#endif
;

DBIDriver* DBID_MYSQL = 0;

// this is the thread key that will tell us if the current thread has been initialized for mysql threading
static pthread_key_t ptk_mysql;

static struct mapEntry {
      char *mysql;
      const QoreEncoding* id;
} mapList[] =
{
   { (char*)"utf8", QCS_UTF8 },
   { (char*)"latin1", QCS_ISO_8859_1 },
   { (char*)"latin2", QCS_ISO_8859_2 },
   { (char*)"ascii", QCS_USASCII },
   { (char*)"koi8r", QCS_KOI8_R },
   { (char*)"koi8u", QCS_KOI8_U },
   { (char*)"greek", QCS_ISO_8859_7 },
   { (char*)"hebrew", QCS_ISO_8859_8 },
   { (char*)"latin5", QCS_ISO_8859_9 },
   { (char*)"latin7", QCS_ISO_8859_13 },
   //{ "", "big5_chinese_ci" },
   //{ "", "dec8_swedish_ci" },
   //{ "", "cp850_general_ci" },
   //{ "", "hp8_english_ci" },
   //{ "", "swe7_swedish_ci" },
   //{ "", "ujis_japanese_ci" },
   //{ "", "sjis_japanese_ci" },
   //{ "", "tis620_thai_ci" },
   //{ "", "euckr_korean_ci" },
   //{ "", "gb2312_chinese_ci" },
   //{ "", "cp1250_general_ci" },
   //{ "", "gbk_chinese_ci" },
   //{ "", "armscii8_general_ci" },
   //{ "", "ucs2_general_ci" },
   //{ "", "cp866_general_ci" },
   //{ "", "keybcs2_general_ci" },
   //{ "", "macce_general_ci" },
   //{ "", "macroman_general_ci" },
   //{ "", "cp852_general_ci" },
   //{ "", "cp1251_general_ci" },
   //{ "", "cp1256_general_ci" }, iso-8859-6 ?
   //{ "", "cp1257_general_ci" },
   //{ "", "binary" },
   //{ "", "geostd8_general_ci" },
   //{ "", "cp932_japanese_ci" },
};

#define NUM_CHARMAPS (sizeof(mapList) / sizeof(struct mapEntry))

static const QoreEncoding* get_qore_cs(char *cs) {
    int end;
    // get end of charset name
    char *p = strchr(cs, '_');
    if (p)
        end = p - cs;
    else
        end = strlen(cs);

    for (unsigned i = 0; i < NUM_CHARMAPS; ++i)
        if (!strncasecmp(cs, mapList[i].mysql, end))
            return mapList[i].id;

    QoreString cset;
    cset.concat(cs, end);
    return QEM.findCreate(&cset);
}

static char* get_mysql_cs(const QoreEncoding* id) {
    for (unsigned i = 0; i < NUM_CHARMAPS; ++i) {
        if (mapList[i].id == id) {
            return mapList[i].mysql;
        }
    }

    return nullptr;
}

void my_val::assign(const QoreMysqlConnection& conn, const DateTime &d) {
   qore_tm tm;
   d.getInfo(conn.getTZ(), tm);

   time.year = tm.year;
   time.month = tm.month;
   time.day = tm.day;
   time.hour = tm.hour;
   time.minute = tm.minute;
   time.second = tm.second;
   time.second_part = tm.us;
   time.neg = false;
}

static void assign_column_value(QoreString& str, const QoreEncoding* enc, const char* name, QoreHashNode& h, QoreValue v, strvec_t* strvec = 0) {
    str.set(name, enc);
    str.tolwr();

    HashAssignmentHelper hah(h, str.c_str());
    if (*hah) {
        // find a unique column name
        unsigned num = 1;
        while (true) {
            QoreStringMaker tmp("%s_%d", str.c_str(), num);
            hah.reassign(tmp.c_str());
            if (*hah) {
                ++num;
                continue;
            }
            if (strvec)
                strvec->push_back(tmp.c_str());
            break;
        }
    }
    else if (strvec)
        strvec->push_back(name);

    hah.assign(v, 0);
}

static void check_init() {
    if (!pthread_getspecific(ptk_mysql)) {
        mysql_thread_init();
        pthread_setspecific(ptk_mysql, (void*)1);
    }
}

static void mysql_thread_cleanup(void* unused) {
    if (pthread_getspecific(ptk_mysql))
        mysql_thread_end();
}

static DateTimeNode* qore_mysql_makedt(const QoreMysqlConnection& conn, int year, int month, int day, int hour = 0, int minute = 0, int second = 0, int us = 0) {
    // we have to ensure that time values with no date component are created with 1970-01-01 (the start of the UNIX epoch)
    if (!year && !month && !day) {
        year = 1970;
        month = 01;
        day = 01;
    }
    return DateTimeNode::makeAbsolute(conn.getTZ(), year, month, day, hour, minute, second, us);
}

int qore_mysql_connect_timeout(QoreValue value, unsigned int& timeout, ExceptionSink* xsink) {
    int64 seconds = value.getAsBigInt();
    if (value.getType() != NT_INT || seconds < 0 || seconds > INT_MAX / 1000) {
        xsink->raiseException("MYSQL-OPTION-ERROR", "'connect-timeout' must be an integer between 0 and %d seconds",
            INT_MAX / 1000);
        return -1;
    }
    timeout = static_cast<unsigned int>(seconds);
    return 0;
}

// MariaDB exposes the socket and readiness direction throughout connection and initialization.
// Wait together with Qore's cancellation descriptor, without periodic timeout slices.
#if defined(HAVE_MYSQL_REAL_CONNECT_START) && defined(_QORE_HAS_CANCELLABLE_POLL)
template <typename Resume>
static bool mysql_finish_connect_operation(MYSQL* db, int status, Resume resume, ExceptionSink* xsink) {
    while (status) {
        pollfd fd = {static_cast<int>(mysql_get_socket(db)), 0, 0};
        if (status & MYSQL_WAIT_READ) {
            fd.events |= POLLIN;
        }
        if (status & MYSQL_WAIT_WRITE) {
            fd.events |= POLLOUT;
        }
        if (status & MYSQL_WAIT_EXCEPT) {
            fd.events |= POLLPRI;
        }
        if (fd.fd < 0 && fd.events) {
            xsink->raiseException("DBI:MYSQL:CONNECT-ERROR", "invalid MySQL connection socket");
            return false;
        }
        unsigned int timeout = mysql_get_timeout_value_ms(db);
        int timeout_ms = status & MYSQL_WAIT_TIMEOUT
            ? static_cast<int>(std::min(timeout, static_cast<unsigned int>(INT_MAX))) : -1;
        int rc = qore_cancellable_poll(&fd, 1, timeout_ms, xsink, "connecting to the MySQL server");
        if (rc == QORE_POLL_CANCELLED) {
            return false;
        }
        if (rc < 0) {
            xsink->raiseErrnoException("DBI:MYSQL:CONNECT-ERROR", errno, "connection poll failed");
            return false;
        }
        int ready = 0;
        if (!rc) {
            ready = MYSQL_WAIT_TIMEOUT;
        } else {
            if (fd.revents & (POLLIN | POLLHUP | POLLERR)) {
                ready |= MYSQL_WAIT_READ;
            }
            if (fd.revents & (POLLOUT | POLLERR)) {
                ready |= MYSQL_WAIT_WRITE;
            }
            if (fd.revents & POLLPRI) {
                ready |= MYSQL_WAIT_EXCEPT;
            }
            if (fd.revents & POLLNVAL) {
                xsink->raiseException("DBI:MYSQL:CONNECT-ERROR", "invalid MySQL connection socket");
                return false;
            }
        }
        status = resume(ready);
    }
    if (qore_check_cancel(xsink, "connecting to the MySQL server")) {
        return false;
    }
    return true;
}
#endif

static MYSQL* mysql_connect_cancellable(MYSQL* db, Datasource* ds, const char* host, unsigned int port,
        const char* unix_socket, ExceptionSink* xsink) {
    bool host_values;
    if (qore_mysql_check_chooser(ds, host_values, xsink)
        || (!host_values && qore_mysql_restrict_login(db, ds, xsink))) {
        return nullptr;
    }
    // without a password, the client library uses the one in the environment of the process
    const char* password = ds->getPassword();
    if (!host_values) {
        if (!password) {
            password = "";
        }
        if (unix_socket) {
            // the destination of such a connection is no socket (see mysql_uses_socket()), unless the policies of the
            // code that chose the connection have changed since the destination was read
            xsink->raiseException("DBI:MYSQL:OPTION-ERROR", "a connection that cannot use the defaults of the process "
                "cannot be made to a local socket");
            return nullptr;
        }
        host = qore_mysql_get_tcp_host(host);
        if (!port) {
            port = MYSQL_PORT;
        }
    }
#if defined(HAVE_MYSQL_REAL_CONNECT_START) && defined(_QORE_HAS_CANCELLABLE_POLL)
    if (mysql_options(db, MYSQL_OPT_NONBLOCK, nullptr)) {
        xsink->raiseException("DBI:MYSQL:INIT-ERROR", "could not enable nonblocking connection: %s",
            MysqlDiagnostic(*ds, db, true).text.c_str());
        return nullptr;
    }
    MYSQL* result = nullptr;
    int status = mysql_real_connect_start(&result, db, host, ds->getUsername(), password,
        ds->getDBName(), port, unix_socket, CLIENT_FOUND_ROWS);
    if (!mysql_finish_connect_operation(db, status, [&](int ready) {
            return mysql_real_connect_cont(&result, db, ready);
        }, xsink)) {
        return nullptr;
    }
    return result;
#else
    MYSQL* result = mysql_real_connect(db, host, ds->getUsername(), password,
        ds->getDBName(), port, unix_socket, CLIENT_FOUND_ROWS);
    return qore_check_cancel(xsink, "connecting to the MySQL server") ? nullptr : result;
#endif
}

//! Returns a new client handle with the connection options of the datasource, or nullptr if an exception was raised
/** @note the automatic reconnect of the client library (\c MYSQL_OPT_RECONNECT) is off by default and must stay off:
    the library would connect again without the driver, so that the reconnect would not be checked against the
    sandbox; the driver reconnects itself (QoreMysqlConnection::reconnect()) after checking it (qore#8669)
*/
static MYSQL* qore_mysql_new_handle(Datasource* ds, ExceptionSink* xsink) {
    MYSQL* db = mysql_init(NULL);
    if (!db) {
        xsink->outOfMemory();
        return nullptr;
    }
    const QoreHashNode* options = ds->getConnectOptions();
    if (options) {
        QoreValue value = options->getKeyValue(QORE_MYSQL_OPT_CONNECT_TIMEOUT);
        if (!value.isNothing()) {
            unsigned int timeout;
            if (qore_mysql_connect_timeout(value, timeout, xsink)) {
                mysql_close(db);
                return nullptr;
            }
            if (mysql_options(db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout)) {
                xsink->raiseException("DBI:MYSQL:INIT-ERROR", "could not set connection timeout: %s",
                    MysqlDiagnostic(*ds, db, true).text.c_str());
                mysql_close(db);
                return nullptr;
            }
        }
    }
#ifdef QORE_MYSQL_HAVE_BULK_LOAD
    unsigned int local_infile = 1;
    if (mysql_options(db, MYSQL_OPT_LOCAL_INFILE, &local_infile)) {
        MysqlDiagnostic(*ds, db, true).raise(xsink, "DBI:MYSQL:INIT-ERROR",
            "could not enable guarded LOCAL INFILE support: ");
        mysql_close(db);
        return nullptr;
    }
    // the statements that prepare the connection run before it has its own handler
    qore_mysql_deny_local_files(db);
#endif
    return db;
}

//! Refuses a host that the client library could read as something else than a host
/** The host is not repeated in the error, as such a string can contain a password.

    @return 0 if the host can be used, -1 if an exception was raised
*/
static int mysql_check_host(const Datasource* ds, ExceptionSink* xsink) {
    const char* host = ds->getHostName();
    const char* invalid = mysql_find_invalid_host_char(host);
    if (!invalid) {
        return 0;
    }
    if (qore_dbi_msg_restricted()) {
        xsink->raiseException("DBI:MYSQL:HOST-ERROR", "the host name of the MySQL connection is not valid");
    } else {
        xsink->raiseException("DBI:MYSQL:HOST-ERROR", "the host name of the MySQL connection contains the character "
            "0x%02x at byte offset %d; a host name cannot contain a semicolon, an equals sign, or a control character",
            static_cast<unsigned int>(static_cast<unsigned char>(*invalid)), static_cast<int>(invalid - host));
    }
    return -1;
}

#ifdef QDBI_METHOD_GET_CONNECT_TARGETS
//! the UNIX socket that the client library connects to for a connection without a host or with \c localhost
static std::string mysql_default_unix_socket;

//! Saves the UNIX socket that the client library uses by default, as the library determined it when it was
//! initialized
/** The library reads the environment once, in mysql_library_init(), and does not export the result; a connection
    checked against a sandbox passes this path explicitly, so that the checked socket is the one it connects to
*/
static void mysql_save_default_socket() {
    const char* env = getenv("MYSQL_UNIX_PORT");
#ifdef MARIADB_UNIX_ADDR
    if (!env) {
        env = getenv("MARIADB_UNIX_PORT");
    }
#endif
    mysql_default_unix_socket = env ? env : MYSQL_UNIX_ADDR;
}

//! Returns true if the client library connects to the UNIX socket for the host
static bool mysql_host_is_socket(const char* host) {
    // the library compares the host with "localhost" exactly
    return !host || !*host || !strcmp(host, "localhost");
}

//! Determines if a connection of the datasource is made to the UNIX socket
/** @return 0 for OK, -1 if an exception was raised
*/
static int mysql_uses_socket(const Datasource* ds, bool& socket, ExceptionSink* xsink) {
    socket = mysql_host_is_socket(ds->getHostName());
    // a connection without values of the process is made by TCP only, see qore_mysql_restrict_login()
    return socket ? qore_mysql_check_chooser(ds, socket, xsink) : 0;
}

//! Returns the destination that the client library connects to for a datasource, for the sandbox (qore#5747)
/** A connection without a host or with the host \c localhost connects to the UNIX socket (\c MYSQL_UNIX_PORT or the
    library's default) unless it cannot use values of the process, any other host by TCP to the port of the datasource
    or the default port; the driver reads no option file, which could name another destination.
*/
static QoreListNode* mysql_get_connect_targets(Datasource* ds, ExceptionSink* xsink) {
#ifdef _WIN32
    // localhost by TCP, named pipes and shared memory
    xsink->raiseException("NETWORK-ACCESS-DENIED", "the destinations of a MySQL connection on Windows cannot be "
        "checked against the sandbox");
    return nullptr;
#endif
    if (mysql_check_host(ds, xsink)) {
        return nullptr;
    }
    ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);
    const char* host = ds->getHostName();
    bool is_socket;
    if (mysql_uses_socket(ds, is_socket, xsink)) {
        return nullptr;
    }
    if (is_socket) {
        // an abstract socket is not a file that the filesystem policy can decide
        if (mysql_default_unix_socket[0] == '@') {
            xsink->raiseException("NETWORK-ACCESS-DENIED", "the MySQL connection uses an abstract UNIX socket "
                "which cannot be checked against the sandbox");
            return nullptr;
        }
        h->setKeyValue("socket", new QoreStringNode(mysql_default_unix_socket), xsink);
    } else if (host && strstr(host, "://")) {
        // a connection handler plugin (MariaDB Connector/C), which chooses its own destinations
        xsink->raiseException("NETWORK-ACCESS-DENIED", "the MySQL connection uses a connection handler whose "
            "destinations cannot be checked against the sandbox");
        return nullptr;
    } else {
        h->setKeyValue("host", new QoreStringNode(qore_mysql_get_tcp_host(host)), xsink);
        h->setKeyValue("port", ds->getPort() ? ds->getPort() : MYSQL_PORT, xsink);
    }
    ReferenceHolder<QoreListNode> rv(new QoreListNode(autoTypeInfo), xsink);
    rv->push(h.release(), xsink);
    return rv.release();
}

//! Returns true if a connection error means that the server could not be reached, so that the next address is tried
static bool mysql_unreachable(MYSQL* db) {
    switch (mysql_errno(db)) {
        case CR_CONNECTION_ERROR:
        case CR_CONN_HOST_ERROR:
            return true;
        default:
            return false;
    }
}

//! Connects to the destination that was checked against the sandbox
/** A UNIX socket is passed to the library explicitly, and a TCP host is connected to by its checked addresses in turn
    (as the library tries the addresses of a host name), so that a name that resolves to another address after the
    check cannot redirect the connection; the next address is tried only if the server could not be reached.

    @note the library then knows the server by its address, so a TLS certificate is verified against the address

    @return 0 for success (\a db is the connected handle, which can be another one than the one given), -1 if an
    exception was raised (\a db has been closed)
*/
static int mysql_connect_checked(MYSQL*& db, Datasource* ds, const QoreListNode* checked, ExceptionSink* xsink) {
    const QoreHashNode* t = checked->size() == 1 ? checked->retrieveEntry(0).get<const QoreHashNode>() : nullptr;
    QoreValue socket = t ? t->getKeyValue("socket") : QoreValue();
    bool is_socket;
    if (mysql_uses_socket(ds, is_socket, xsink)) {
        mysql_close(db);
        db = nullptr;
        return -1;
    }
    if (!t || is_socket != (socket.getType() == NT_STRING)) {
        xsink->raiseException("NETWORK-ACCESS-DENIED", "the destination of the MySQL connection changed after it was "
            "checked against the sandbox");
        mysql_close(db);
        db = nullptr;
        return -1;
    }
    if (socket.getType() == NT_STRING) {
        QoreStringDataHelper socket_path(socket);
        const char* path = socket_path.c_str();
#if defined(QORE_HAS_DBI_PIN_CONNECT_PATH) && defined(__linux__)
        // the socket is pinned and connected to in the directory checked, whatever its path names after the check
        // (qore#7604); the library uses the path only to connect (a reconnect is a new connection, checked again)
        std::unique_ptr<QoreDbiPinnedPath, decltype(&qore_dbi_pinned_path_free)> pin(
            qore_dbi_pin_connect_path(ds, path, QSEC_READ | QSEC_WRITE, xsink), qore_dbi_pinned_path_free);
        if (!pin) {
            mysql_close(db);
            db = nullptr;
            return -1;
        }
        // the socket file itself is opened without following a link (O_PATH opens no file) and connected to through
        // its descriptor, so that a socket name replaced after the check is not followed either
        int sfd = -1;
        std::string fd_path;
        if (qore_dbi_pinned_path_dirfd(pin.get()) != AT_FDCWD) {
            sfd = qore_dbi_pinned_path_open(pin.get(), nullptr, O_PATH, 0);
            struct stat sbuf;
            bool have_stat = sfd >= 0 && !fstat(sfd, &sbuf);
            if (!have_stat || !S_ISSOCK(sbuf.st_mode)) {
                int e = errno;
                bool link = have_stat ? S_ISLNK(sbuf.st_mode) : e == ELOOP;
                if (sfd >= 0) {
                    close(sfd);
                }
                if (link) {
                    QoreStringMaker full_desc("Access to '%s' denied: the path changed while it was checked", path);
                    qore_dbi_raise_connect_denied(xsink, "FILESYSTEM-ACCESS-DENIED",
                        "the MySQL connection socket path was denied by the filesystem policy", full_desc.c_str());
                } else if (qore_dbi_msg_restricted()) {
                    xsink->raiseException("DBI:MYSQL:CONNECT-ERROR", "cannot connect to the mysql server");
                } else if (have_stat) {
                    xsink->raiseException("DBI:MYSQL:CONNECT-ERROR", "'%s' is not a UNIX socket", path);
                } else {
                    xsink->raiseErrnoException("DBI:MYSQL:CONNECT-ERROR", e, "cannot connect to the UNIX socket "
                        "'%s'", path);
                }
                mysql_close(db);
                db = nullptr;
                return -1;
            }
            fd_path = "/proc/self/fd/" + std::to_string(sfd);
            path = fd_path.c_str();
        }
        // the descriptor is closed once the connection is made (or has failed)
        struct FdCloser {
            int fd;
            ~FdCloser() {
                if (fd >= 0) {
                    close(fd);
                }
            }
        } sfd_closer{sfd};
#endif
        if (mysql_connect_cancellable(db, ds, "localhost", 0, path, xsink)) {
            return 0;
        }
    } else {
        QoreValue av = t->getKeyValue("addresses");
        const QoreListNode* addresses = av.getType() == NT_LIST ? av.get<const QoreListNode>() : nullptr;
        if (!addresses || addresses->empty()) {
            // Qore gives every checked TCP destination its addresses
            assert(false);
            xsink->raiseException("NETWORK-ACCESS-DENIED", "a checked destination of a MySQL connection has no "
                "address");
            mysql_close(db);
            db = nullptr;
            return -1;
        }
        unsigned int port = (unsigned int)t->getKeyValue("port").getAsBigInt();
        for (size_t i = 0, e = addresses->size(); i < e; ++i) {
            if (i) {
                // a failed connection attempt leaves the handle unusable for another one
                mysql_close(db);
                db = qore_mysql_new_handle(ds, xsink);
                if (!db) {
                    return -1;
                }
            }
            QoreStringDataHelper addr(addresses->retrieveEntry(i));
            assert(addr);
            if (mysql_connect_cancellable(db, ds, addr.c_str(), port, nullptr, xsink)) {
                return 0;
            }
            if (*xsink || !mysql_unreachable(db)) {
                break;
            }
        }
    }
    if (!*xsink) {
        MysqlDiagnostic(*ds, db, true).raise(xsink, "DBI:MYSQL:CONNECT-ERROR");
    }
    mysql_close(db);
    db = nullptr;
    return -1;
}
#endif

MYSQL* qore_mysql_init(Datasource* ds, ExceptionSink* xsink) {
    printd(5, "qore_mysql_init() datasource %p\n", ds);

    if (!ds->getDBName()) {
        xsink->raiseException("DATASOURCE-MISSING-DBNAME", "Datasource has an empty dbname parameter");
        return 0;
    }

    // every connection of the driver is made here, also when it reconnects
    if (mysql_check_host(ds, xsink)) {
        return nullptr;
    }

    if (ds->getDBEncoding()) {
        ds->setQoreEncoding(get_qore_cs((char*)ds->getDBEncoding()));
    } else {
        char *enc = get_mysql_cs(QCS_DEFAULT);
        if (!enc) {
            xsink->raiseException("DBI:MYSQL:UNKNOWN-CHARACTER-SET", "cannot find the mysql character set equivalent for '%s'", QCS_DEFAULT->getCode());
            return 0;
        }

        ds->setDBEncoding(enc);
        ds->setQoreEncoding(QCS_DEFAULT);
    }

    // Check for interrupt before connection attempt
    if (qore_check_cancel(xsink)) {
        return nullptr;
    }

    MYSQL* db = qore_mysql_new_handle(ds, xsink);
    if (!db) {
        return nullptr;
    }
    int port = ds->getPort();

    if (!port && ds->getHostName()) {
        port = MYSQL_PORT;
    }

    printd(3, "qore_mysql_init(): datasource %p port %d\n", ds, port);

#ifdef QDBI_METHOD_GET_CONNECT_TARGETS
    if (const QoreListNode* checked = ds->getCheckedConnectTargets()) {
        // a connection checked against a sandbox connects to the checked destination only
        if (mysql_connect_checked(db, ds, checked, xsink)) {
            return nullptr;
        }
    } else
#endif
    if (!mysql_connect_cancellable(db, ds, ds->getHostName(), port, nullptr, xsink)) {
        if (!*xsink) {
            MysqlDiagnostic(*ds, db, true).raise(xsink, "DBI:MYSQL:CONNECT-ERROR");
        }
        mysql_close(db);
        return nullptr;
    }

    // Initialization is part of opening the connection and can block on server responses too.
    int init_error = 0;
#ifdef HAVE_MYSQL_SET_CHARACTER_SET
#if defined(HAVE_MYSQL_REAL_CONNECT_START) && defined(_QORE_HAS_CANCELLABLE_POLL)
    int status = mysql_set_character_set_start(&init_error, db, ds->getDBEncoding());
    if (!mysql_finish_connect_operation(db, status, [&](int ready) {
            return mysql_set_character_set_cont(&init_error, db, ready);
        }, xsink)) {
        mysql_close(db);
        return nullptr;
    }
#else
    init_error = mysql_set_character_set(db, ds->getDBEncoding());
#endif
#endif
#ifdef HAVE_MYSQL_COMMIT
    if (!init_error) {
#if defined(HAVE_MYSQL_REAL_CONNECT_START) && defined(_QORE_HAS_CANCELLABLE_POLL)
        my_bool error = false;
        int status = mysql_autocommit_start(&error, db, false);
        if (!mysql_finish_connect_operation(db, status, [&](int ready) {
                return mysql_autocommit_cont(&error, db, ready);
            }, xsink)) {
            mysql_close(db);
            return nullptr;
        }
        init_error = error;
#else
        init_error = mysql_autocommit(db, false);
#endif
    }
    if (!init_error) {
        const char* sql = "set session transaction isolation level read committed";
#if defined(HAVE_MYSQL_REAL_CONNECT_START) && defined(_QORE_HAS_CANCELLABLE_POLL)
        int status = mysql_real_query_start(&init_error, db, sql, strlen(sql));
        if (!mysql_finish_connect_operation(db, status, [&](int ready) {
                return mysql_real_query_cont(&init_error, db, ready);
            }, xsink)) {
            mysql_close(db);
            return nullptr;
        }
#else
        init_error = mysql_query(db, sql);
#endif
    }
#endif
    if (qore_check_cancel(xsink, "initializing the MySQL connection") || init_error) {
        if (!*xsink) {
            MysqlDiagnostic(*ds, db, true).raise(xsink, "DBI:MYSQL:INIT-ERROR");
        }
        mysql_close(db);
        return nullptr;
    }

    return db;
}

#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
namespace {
struct MysqlColumnarStorage {
    std::vector<int64> int_values;
    std::vector<double> float_values;
    std::vector<QoreBufferDecimal128> decimal_values;
    std::vector<uint8_t> validity;
};

static size_t mysql_columnar_bitmap_size(size_t size) {
    return (size + 7) / 8;
}

static void mysql_columnar_set_validity_bit(std::vector<uint8_t>& validity, size_t index, bool valid) {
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

static bool mysql_columnar_is_valid(const std::vector<uint8_t>& validity, size_t index) {
    if (validity.empty()) {
        return true;
    }
    size_t byte = index / 8;
    return byte < validity.size() && (validity[byte] & (uint8_t(1) << (index % 8)));
}

static bool mysql_columnar_decimal_metadata_supported(unsigned long display_width, unsigned int decimals,
        unsigned int flags, int32_t& precision, int32_t& scale) {
    if (!display_width || decimals > display_width) {
        return false;
    }

    unsigned long p = display_width;
    if (!(flags & UNSIGNED_FLAG)) {
        if (!p) {
            return false;
        }
        --p;
    }
    if (decimals) {
        if (!p) {
            return false;
        }
        --p;
    }
    if (!p || p > 38 || decimals > p) {
        return false;
    }

    precision = static_cast<int32_t>(p);
    scale = static_cast<int32_t>(decimals);
    return true;
}

static bool mysql_columnar_parse_int64(const char* str, int64& value) {
    if (!str || !*str || strchr(str, '.') || strchr(str, 'e') || strchr(str, 'E')) {
        return false;
    }

    errno = 0;
    char* end = nullptr;
    long long rv = strtoll(str, &end, 10);
    if (errno == ERANGE || !end || *end) {
        return false;
    }

    value = static_cast<int64>(rv);
    return true;
}

static __int128 mysql_columnar_decimal_abs(__int128 value) {
    return value < 0 ? -value : value;
}

static __int128 mysql_columnar_decimal_pow10(int32_t exponent) {
    __int128 rv = 1;
    for (int32_t i = 0; i < exponent; ++i) {
        rv *= 10;
    }
    return rv;
}

static int32_t mysql_columnar_decimal_precision(__int128 value) {
    value = mysql_columnar_decimal_abs(value);
    int32_t rv = 1;
    while (value >= 10) {
        value /= 10;
        ++rv;
    }
    return rv;
}

static QoreBufferDecimal128 mysql_columnar_decimal_storage(__int128 value) {
    unsigned __int128 bits = static_cast<unsigned __int128>(value);
    return QoreBufferDecimal128{static_cast<uint64_t>(bits), static_cast<int64_t>(bits >> 64)};
}

static int mysql_columnar_parse_decimal128(const char* input, int32_t target_precision, int32_t target_scale,
        const char* column_name, QoreBufferDecimal128& out, ExceptionSink* xsink) {
    assert(target_precision > 0 && target_precision <= 38 && target_scale >= 0 && target_scale <= target_precision);
    if (!input) {
        xsink->raiseException("MYSQL-COLUMNAR-DECIMAL-ERROR",
            "cannot convert DECIMAL(%d,%d) column '%s' to decimal128; value is not available",
            target_precision, target_scale, column_name);
        return -1;
    }

    size_t begin = 0;
    size_t input_size = strlen(input);
    while (begin < input_size && std::isspace(static_cast<unsigned char>(input[begin]))) {
        ++begin;
    }

    size_t end = input_size;
    while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1]))) {
        --end;
    }
    if (begin == end) {
        xsink->raiseException("MYSQL-COLUMNAR-DECIMAL-ERROR",
            "cannot convert DECIMAL(%d,%d) column '%s' empty value to decimal128",
            target_precision, target_scale, column_name);
        return -1;
    }

    bool negative = false;
    size_t pos = begin;
    if (input[pos] == '+' || input[pos] == '-') {
        negative = input[pos] == '-';
        ++pos;
    }

    bool seen_digit = false;
    bool seen_dot = false;
    int64_t fractional_digits = 0;
    std::string digits;
    for (; pos < end; ++pos) {
        unsigned char c = static_cast<unsigned char>(input[pos]);
        if (std::isdigit(c)) {
            seen_digit = true;
            digits.push_back(static_cast<char>(c));
            if (seen_dot) {
                ++fractional_digits;
            }
            continue;
        }
        if (input[pos] == '.' && !seen_dot) {
            seen_dot = true;
            continue;
        }
        break;
    }

    if (!seen_digit) {
        xsink->raiseException("MYSQL-COLUMNAR-DECIMAL-ERROR",
            "cannot convert DECIMAL(%d,%d) column '%s' value '%s' to decimal128; expected at least one digit",
            target_precision, target_scale, column_name, input);
        return -1;
    }

    int64_t exponent = 0;
    if (pos < end && (input[pos] == 'e' || input[pos] == 'E')) {
        ++pos;
        bool exponent_negative = false;
        if (pos < end && (input[pos] == '+' || input[pos] == '-')) {
            exponent_negative = input[pos] == '-';
            ++pos;
        }
        if (pos == end || !std::isdigit(static_cast<unsigned char>(input[pos]))) {
            xsink->raiseException("MYSQL-COLUMNAR-DECIMAL-ERROR",
                "cannot convert DECIMAL(%d,%d) column '%s' value '%s' to decimal128; invalid exponent",
                target_precision, target_scale, column_name, input);
            return -1;
        }
        while (pos < end && std::isdigit(static_cast<unsigned char>(input[pos]))) {
            exponent = (exponent * 10) + (input[pos] - '0');
            if (exponent > 76) {
                xsink->raiseException("MYSQL-COLUMNAR-DECIMAL-ERROR",
                    "cannot convert DECIMAL(%d,%d) column '%s' value '%s' to decimal128; exponent is too large",
                    target_precision, target_scale, column_name, input);
                return -1;
            }
            ++pos;
        }
        if (exponent_negative) {
            exponent = -exponent;
        }
    }

    if (pos != end) {
        xsink->raiseException("MYSQL-COLUMNAR-DECIMAL-ERROR",
            "cannot convert DECIMAL(%d,%d) column '%s' value '%s' to decimal128; unexpected character '%c'",
            target_precision, target_scale, column_name, input, input[pos]);
        return -1;
    }

    int64_t source_scale = fractional_digits - exponent;
    if (source_scale < 0) {
        digits.append(static_cast<size_t>(-source_scale), '0');
        source_scale = 0;
    }

    size_t first_non_zero = digits.find_first_not_of('0');
    if (first_non_zero == std::string::npos) {
        out = mysql_columnar_decimal_storage(0);
        return 0;
    }

    size_t significant_digits = digits.size() - first_non_zero;
    if (significant_digits > 38) {
        xsink->raiseException("MYSQL-COLUMNAR-DECIMAL-ERROR",
            "cannot convert DECIMAL(%d,%d) column '%s' value '%s' to decimal128; precision %zu"
            " exceeds decimal128 maximum precision 38", target_precision, target_scale, column_name, input,
            significant_digits);
        return -1;
    }

    __int128 unscaled = 0;
    for (size_t i = first_non_zero; i < digits.size(); ++i) {
        unscaled = (unscaled * 10) + (digits[i] - '0');
    }
    if (negative) {
        unscaled = -unscaled;
    }

    if (source_scale < target_scale) {
        unscaled *= mysql_columnar_decimal_pow10(static_cast<int32_t>(target_scale - source_scale));
    } else if (source_scale > target_scale) {
        __int128 divisor = mysql_columnar_decimal_pow10(static_cast<int32_t>(source_scale - target_scale));
        if (unscaled % divisor) {
            xsink->raiseException("MYSQL-COLUMNAR-DECIMAL-ERROR",
                "cannot convert DECIMAL(%d,%d) column '%s' value '%s' to decimal128 without losing precision",
                target_precision, target_scale, column_name, input);
            return -1;
        }
        unscaled /= divisor;
    }

    if (mysql_columnar_decimal_precision(unscaled) > target_precision) {
        xsink->raiseException("MYSQL-COLUMNAR-DECIMAL-ERROR",
            "cannot convert DECIMAL(%d,%d) column '%s' value '%s' to decimal128; value exceeds declared precision",
            target_precision, target_scale, column_name, input);
        return -1;
    }

    out = mysql_columnar_decimal_storage(unscaled);
    return 0;
}

static std::string mysql_columnar_unique_name(const char* name, const QoreEncoding* enc,
        std::unordered_map<std::string, unsigned>& seen) {
    QoreString lower;
    lower.set(name, enc);
    lower.tolwr();

    std::string key(lower.c_str());
    unsigned index = seen[key]++;
    if (!index) {
        return key;
    }

    QoreStringMaker tmp("%s_%u", key.c_str(), index);
    return tmp.c_str();
}

enum class MysqlColumnarKind {
    Int64,
    Float64,
    Decimal128,
    NumberOptimalInt64,
    List,
};

class MysqlColumnarBuilder {
public:
    MysqlColumnarBuilder(MyResult& n_result, int n_index, std::string n_name, int number_option, ExceptionSink* xsink)
        : result(n_result), index(n_index), name(std::move(n_name)), list(xsink) {
        switch (result.getFieldType(index)) {
            case FIELD_TYPE_SHORT:
            case FIELD_TYPE_LONG:
            case FIELD_TYPE_LONGLONG:
            case FIELD_TYPE_INT24:
            case FIELD_TYPE_TINY:
                kind = MysqlColumnarKind::Int64;
                storage.reset(new MysqlColumnarStorage);
                break;

            case FIELD_TYPE_FLOAT:
            case FIELD_TYPE_DOUBLE:
                kind = MysqlColumnarKind::Float64;
                storage.reset(new MysqlColumnarStorage);
                break;

            case FIELD_TYPE_DECIMAL:
#ifdef FIELD_TYPE_NEWDECIMAL
            case FIELD_TYPE_NEWDECIMAL:
#endif
                if (number_option != OPT_NUM_STRING
                        && mysql_columnar_decimal_metadata_supported(result.getFieldMaxLength(index),
                            result.getFieldDecimals(index), result.getFieldFlags(index), precision, scale)) {
                    kind = number_option == OPT_NUM_OPTIMAL && !scale && precision <= 18
                        ? MysqlColumnarKind::NumberOptimalInt64
                        : MysqlColumnarKind::Decimal128;
                    storage.reset(new MysqlColumnarStorage);
                    break;
                }
                // fall through

            default:
                kind = MysqlColumnarKind::List;
                list = new QoreListNode(autoTypeInfo);
                break;
        }
    }

    const char* getName() const {
        return name.c_str();
    }

    int append(ExceptionSink* xsink) {
        if (kind == MysqlColumnarKind::List) {
            return appendList(xsink);
        }

        if (result.isColumnNull(index)) {
            appendNull();
            return 0;
        }

        switch (kind) {
            case MysqlColumnarKind::Int64:
                // an unsigned value that an int64 cannot hold: the column becomes a list, which holds it as a number
                // (issue #57)
                if (result.isBoundUnsignedOverInt64(index)) {
                    if (fallbackToList(xsink)) {
                        return -1;
                    }
                    return appendList(xsink);
                }
                storage->int_values.push_back(result.getBoundInt64Value(index));
                appendValid();
                return 0;

            case MysqlColumnarKind::Float64:
                storage->float_values.push_back(result.getBoundDoubleValue(index));
                appendValid();
                return 0;

            case MysqlColumnarKind::Decimal128: {
                QoreBufferDecimal128 value;
                if (mysql_columnar_parse_decimal128(result.getBoundStringValue(index), precision, scale,
                        name.c_str(), value, xsink)) {
                    return -1;
                }
                storage->decimal_values.push_back(value);
                appendValid();
                return 0;
            }

            case MysqlColumnarKind::NumberOptimalInt64: {
                int64 value;
                if (mysql_columnar_parse_int64(result.getBoundStringValue(index), value)) {
                    storage->int_values.push_back(value);
                    appendValid();
                    return 0;
                }

                if (fallbackToList(xsink)) {
                    return -1;
                }
                return appendList(xsink);
            }

            case MysqlColumnarKind::List:
                break;
        }

        assert(false);
        return -1;
    }

    QoreValue finish(ExceptionSink* xsink) {
        if (kind == MysqlColumnarKind::List) {
            return list.release();
        }

        assert(storage);
        QoreBufferElementType element_type = kind == MysqlColumnarKind::Float64
            ? QoreBufferElementType::Float64
            : (kind == MysqlColumnarKind::Decimal128 ? QoreBufferElementType::Decimal128
                : QoreBufferElementType::Int64);
        bool nullable = null_count > 0;
        const void* data;
        switch (element_type) {
            case QoreBufferElementType::Float64:
                data = storage->float_values.empty() ? nullptr : storage->float_values.data();
                break;
            case QoreBufferElementType::Decimal128:
                data = storage->decimal_values.empty() ? nullptr : storage->decimal_values.data();
                break;
            default:
                data = storage->int_values.empty() ? nullptr : storage->int_values.data();
                break;
        }
        const uint8_t* validity = nullable && !storage->validity.empty() ? storage->validity.data() : nullptr;
        if (element_type == QoreBufferElementType::Decimal128) {
            return QoreBufferNode::wrapExternalStorage(element_type, nullable, row_count, data, validity, storage,
                null_count, precision, scale, xsink);
        }
        return QoreBufferNode::wrapExternalStorage(element_type, nullable, row_count, data, validity, storage,
            null_count, xsink);
    }

private:
    void ensureValidity() {
        if (!storage->validity.empty()) {
            storage->validity.resize(mysql_columnar_bitmap_size(row_count + 1), 0);
            return;
        }

        storage->validity.resize(mysql_columnar_bitmap_size(row_count + 1), 0xff);
    }

    void appendNull() {
        ensureValidity();
        mysql_columnar_set_validity_bit(storage->validity, row_count, false);
        switch (kind) {
            case MysqlColumnarKind::Float64:
                storage->float_values.push_back(0.0);
                break;
            case MysqlColumnarKind::Decimal128:
                storage->decimal_values.push_back(QoreBufferDecimal128{0, 0});
                break;
            default:
                storage->int_values.push_back(0);
                break;
        }
        ++null_count;
        ++row_count;
    }

    void appendValid() {
        if (!storage->validity.empty()) {
            mysql_columnar_set_validity_bit(storage->validity, row_count, true);
        }
        ++row_count;
    }

    int fallbackToList(ExceptionSink* xsink) {
        assert(kind == MysqlColumnarKind::NumberOptimalInt64 || kind == MysqlColumnarKind::Int64);
        assert(storage);

        list = new QoreListNode(autoTypeInfo);
        for (size_t i = 0; i < row_count; ++i) {
            if (i && !(i % 100) && qore_check_cancel(xsink)) {
                return -1;
            }

            if (mysql_columnar_is_valid(storage->validity, i)) {
                list->push(storage->int_values[i], xsink);
            } else {
                list->push(null(), xsink);
            }
            if (*xsink) {
                return -1;
            }
        }

        kind = MysqlColumnarKind::List;
        storage.reset();
        null_count = 0;
        return 0;
    }

    int appendList(ExceptionSink* xsink) {
        ValueHolder value(result.getBoundColumnValue(index), xsink);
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

    MyResult& result;
    int index;
    std::string name;
    MysqlColumnarKind kind = MysqlColumnarKind::List;
    std::shared_ptr<MysqlColumnarStorage> storage;
    ReferenceHolder<QoreListNode> list;
    size_t row_count = 0;
    int64_t null_count = 0;
    int32_t precision = 0;
    int32_t scale = 0;
};
}
#endif

// a collation name is a MySQL identifier of letters, digits and underscores (ex: utf8mb4_unicode_ci); any other
// value is rejected before it is used (qore#8577)
static bool mysql_valid_collation_name(const char* collation_str) {
    if (!*collation_str) {
        return false;
    }
    for (const char* p = collation_str; *p; ++p) {
        unsigned char c = static_cast<unsigned char>(*p);
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

int mysql_set_collation(Datasource& ds, MYSQL* db, const char* collation_str, ExceptionSink* xsink) {
    if (!mysql_valid_collation_name(collation_str)) {
        xsink->raiseException("MYSQL-COLLATION-ERROR", "invalid collation name in the \"collation\" option; a "
            "collation name may contain only ASCII letters, digits and underscores");
        return -1;
    }
    QoreStringMaker sql("set collation_connection = '%s'", collation_str);
    if (mysql_query(db, sql.c_str())) {
        MysqlDiagnostic(ds, db).raise(xsink, "MYSQL-COLLATION-ERROR");
        return -1;
    }

    return 0;
}

// Read leading keywords only on an execution error. Skip ordinary comments, not quoted SQL text.
static std::string mysql_sql_word(const char*& sql) {
    for (;;) {
        sql += strspn(sql, " \t\r\n\f\v");
        if (*sql == '#' || (!strncmp(sql, "--", 2) && isspace(static_cast<unsigned char>(sql[2])))) {
            sql += strcspn(sql, "\r\n");
        } else if (!strncmp(sql, "/*", 2)) {
            const char* end = strstr(sql + 2, "*/");
            if (!end) {
                return {};
            }
            sql = end + 2;
        } else {
            break;
        }
    }
    std::string word;
    while (isalnum(static_cast<unsigned char>(*sql)) || *sql == '_') {
        word += toupper(static_cast<unsigned char>(*sql++));
    }
    return word;
}

// A CTE can introduce either a query or a write. Ignore words inside the parenthesized
// definitions. For syntax we cannot classify safely (including mode-dependent quoting),
// return an unknown verb rather than assuming a read.
static std::string mysql_with_verb(const char*& sql) {
    unsigned depth = 0;
    while (*sql) {
        std::string word = mysql_sql_word(sql);
        if (!word.empty()) {
            if (!depth && (word == "SELECT" || word == "UPDATE" || word == "DELETE"
                    || word == "INSERT" || word == "REPLACE")) {
                return word;
            }
        } else if (*sql == '(') {
            ++depth;
            ++sql;
        } else if (*sql == ')' && depth) {
            --depth;
            ++sql;
        } else if (!*sql || strchr("'\"`;", *sql)) {
            break;
        } else {
            ++sql;
        }
    }
    return {};
}

static bool mysql_may_commit(const char* sql, unsigned status) {
    // An executable comment can contain an entire statement or modify its meaning.
    if (strstr(sql, "/*!") || strstr(sql, "/*M!")) {
        return true;
    }
    std::string word = mysql_sql_word(sql);
    if (word == "WITH") {
        word = mysql_with_verb(sql);
    }
    if (word == "XA") {
        return mysql_sql_word(sql) == "COMMIT";
    }
    if (word == "COMMIT" || word.empty()) {
        return true;
    }
    if (word == "SELECT" || word == "SHOW" || word == "DESCRIBE" || word == "EXPLAIN"
            || word == "ROLLBACK" || word == "SAVEPOINT" || word == "RELEASE" || word == "DO") {
        return false;
    }
    if (word == "CREATE" || word == "DROP") {
        return mysql_sql_word(sql) != "TEMPORARY";
    }

    // Use the last reply, captured before execution. An explicit transaction takes precedence
    // over the server autocommit flag. Qore's own autocommit uses the driver's commit hook.
    bool pending = status & SERVER_STATUS_IN_TRANS;
    if (word == "SET") {
        // Includes scoped, quoted and multi-assignment forms of SET autocommit.
        while (pending && *sql) {
            if (!strncasecmp(sql++, "autocommit", 10)) {
                return true;
            }
        }
        return false;
    }
    if (word == "BEGIN" || (word == "START" && mysql_sql_word(sql) == "TRANSACTION")) {
        return pending;
    }
    if (word == "INSERT" || word == "UPDATE" || word == "DELETE" || word == "REPLACE") {
        return !pending && (status & SERVER_STATUS_AUTOCOMMIT);
    }
    // Other statements can commit implicitly (DDL, LOCK TABLES, engine-specific LOAD DATA)
    // or run code that commits (CALL). A missing marker must not suggest they are safe to retry.
    return true;
}

// A lost reply leaves the result unknown. CR_SERVER_GONE_ERROR means the request could not be sent.
// Do not mark a server's refusal, a prepare error or an error before execution (qore#9796).
static void mysql_raise_execution_error(const MysqlDiagnostic& diag, ExceptionSink* xsink, const char* id,
        const char* sql, unsigned status) {
    ReferenceHolder<QoreHashNode> arg(diag.arg(xsink), xsink);
    if (qore_mysql_reply_lost(diag.code) && mysql_may_commit(sql, status)) {
        arg->setKeyValue("commit_outcome_unknown", true, xsink);
    }
    xsink->raiseExceptionArg(id, arg.release(), "%s", diag.text.c_str());
}

static int qore_mysql_commit(Datasource* ds, ExceptionSink* xsink) {
#ifdef HAVE_MYSQL_COMMIT
    check_init();
    QoreMysqlConnection* d_mysql = (QoreMysqlConnection*)ds->getPrivateData();

#ifdef QORE_MYSQL_HAVE_BULK_LOAD
    if (d_mysql->bulk_load) {
        xsink->raiseException("DBI:MYSQL:BULK-LOAD-ERROR",
            "cannot commit while a native MySQL bulk load is active");
        return -1;
    }
#endif

    // the commit of a lost transaction is refused, as only a part of it would be committed; the commit ends the
    // transaction in every case, as the commit of the core does
    const bool transaction_lost = d_mysql->transaction_lost;
    d_mysql->transaction_lost = false;

    if (d_mysql->aborted) {
        ReferenceHolder<QoreHashNode> arg(new QoreHashNode(autoTypeInfo), xsink);
        arg->setKeyValue("transaction_lost", true, xsink);
        xsink->raiseExceptionArg("DBI:MYSQL:COMMIT-ERROR", arg.release(),
            "connection to MySQL database server was closed; transaction has been lost");
        return -1;
    }

    if (transaction_lost) {
        ReferenceHolder<QoreHashNode> arg(new QoreHashNode(autoTypeInfo), xsink);
        arg->setKeyValue("transaction_lost", true, xsink);
        xsink->raiseExceptionArg("DBI:MYSQL:COMMIT-ERROR", arg.release(),
            "the connection to the MySQL database server was lost in the transaction, which has been lost; nothing "
            "is committed");
        return -1;
    }

    // calls mysql_commit() on the connection
    if (d_mysql->commit()) {
        mysql_raise_execution_error(MysqlDiagnostic(*ds, d_mysql->db), xsink, "DBI:MYSQL:COMMIT-ERROR", "COMMIT", 0);
        return -1;
    }
    return 0;
#else
    xsink->raiseException("DBI:MYSQL:NOT-IMPLEMENTED", "this version of the Mysql client API does not support transaction management");
    return -1;
#endif
}

static int qore_mysql_rollback(Datasource* ds, ExceptionSink* xsink) {
#ifdef HAVE_MYSQL_COMMIT
    check_init();
    QoreMysqlConnection *d_mysql =(QoreMysqlConnection *)ds->getPrivateData();
    // a lost transaction ends with the rollback, also when the rollback fails
    d_mysql->transaction_lost = false;

#ifdef QORE_MYSQL_HAVE_BULK_LOAD
    if (d_mysql->bulk_load && d_mysql->bulkLoadEnd(false, xsink)) {
        return -1;
    }
#endif

    if (d_mysql->aborted) {
        xsink->raiseException("DBI:MYSQL:ROLLBACK-ERROR",
            "connection to MySQL database server was closed");
        return -1;
    }

    // calls mysql_rollback() on the connection
    if (d_mysql->rollback()) {
        MysqlDiagnostic(*ds, d_mysql->db).raise(xsink, "DBI:MYSQL:ROLLBACK-ERROR");
        return -1;
    }
    return 0;
#else
    xsink->raiseException("DBI:MYSQL:NOT-IMPLEMENTED", "this version of the Mysql client API does not support transaction management");
    return -1;
#endif
}

QoreHashNode* MyResult::getSingleRow(ExceptionSink* xsink) {
   QoreHashNode* h = new QoreHashNode;

   QoreString tstr;
   for (int i = 0; i < num_fields; i++)
      assign_column_value(tstr, enc, field[i].name.c_str(), *h, getBoundColumnValue(i));

   return h;
}

// returns a hash of empty lists keyed by column name
void MyResult::setupColumns(QoreHashNode& h) {
   QoreString tstr;
   for (int i = 0; i < num_fields; i++)
      assign_column_value(tstr, enc, field[i].name.c_str(), h, new QoreListNode);
}

// Cap initial pre-allocated bind buffer size for BLOB/string columns; larger column declarations
// (such as LONGBLOB/LONGTEXT, where field.length is up to 4 GiB) bind a 0-length buffer and allocate
// the exact value size on demand in refetchTruncated() after checking bounds (qore#10299).
static constexpr unsigned long QORE_MYSQL_INITIAL_BIND_BUF_MAX = 65536;

// Maximum unread bytes drained from an unbuffered result set (mysql_use_result) or unfinished prepared
// statement before aborting the connection instead of draining an unbounded rest (qore#10299).
static constexpr uint64_t QORE_MYSQL_MAX_DRAIN_BYTES = 1024 * 1024;

//! Shuts down the underlying socket of a MySQL connection so mysql_free_result()/mysql_stmt_close()
//! returns immediately without draining a large remaining result over the wire (qore#10299).
static void qore_mysql_shutdown_socket(MYSQL* db) {
    if (!db) {
        return;
    }
#ifdef HAVE_MYSQL_GET_SOCKET
    int fd = static_cast<int>(mysql_get_socket(db));
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
    }
#elif defined(HAVE_MYSQL_NET_FD)
    // Oracle's libmysqlclient does not provide MariaDB's mysql_get_socket(), but exposes the socket
    // descriptor in MYSQL::net.fd (declared in <mysql_com.h> for DBI/DBD drivers).
    if (db->net.vio) {
        int fd = static_cast<int>(db->net.fd);
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
        }
    }
#else
    // Neither mysql_get_socket() nor MYSQL::net.fd is exposed by this client library; cannot force-close
    // the socket before mysql_free_result()/mysql_stmt_close() drains any remaining unread result.
    (void)db;
#endif
}

int MyResult::bind(MYSQL_STMT *stmt) {
    if (bindbuf)
        return 0;

    max_response_size = conn ? conn->getMaxResponseSize() : 0;
    total_bytes = 0;
    limit_exceeded = false;
    unsigned long init_buf_max = QORE_MYSQL_INITIAL_BIND_BUF_MAX;
    if (max_response_size > 0 && static_cast<uint64_t>(max_response_size) < init_buf_max) {
        init_buf_max = static_cast<unsigned long>(max_response_size);
    }

    bindbuf = new MYSQL_BIND[num_fields];
    bi      = new bindInfo[num_fields];

    // zero out bind memory
    memset(bindbuf, 0, sizeof(MYSQL_BIND) * num_fields);

    for (int i = 0; i < num_fields; i++) {
        bi[i].unsigned_overflow = false;
        // setup bind structure
        //printd(5, "%d type=%d (%d %d %d)\n", field[i].type, FIELD_TYPE_TINY_BLOB, FIELD_TYPE_MEDIUM_BLOB, FIELD_TYPE_BLOB);
        switch (field[i].type) {
            // for integer values
            case FIELD_TYPE_SHORT:
            case FIELD_TYPE_LONG:
            case FIELD_TYPE_LONGLONG:
            case FIELD_TYPE_INT24:
            case FIELD_TYPE_TINY:
            case FIELD_TYPE_YEAR:
                bindbuf[i].buffer_type = MYSQL_TYPE_LONGLONG;
                bindbuf[i].buffer = malloc(sizeof(int64));
                if (!bindbuf[i].buffer) {
                    reset();
                    return -1;
                }
                // an unsigned column is fetched as unsigned: a BIGINT UNSIGNED value of 2^63 or more does not fit
                // a signed buffer, and the truncation ended the rows of the result (issue #57)
                bindbuf[i].is_unsigned = (field[i].flags & UNSIGNED_FLAG) ? 1 : 0;
                break;

                // for floating point values
            case FIELD_TYPE_FLOAT:
            case FIELD_TYPE_DOUBLE:
                bindbuf[i].buffer_type = MYSQL_TYPE_DOUBLE;
                bindbuf[i].buffer = malloc(sizeof(double));
                if (!bindbuf[i].buffer) {
                    reset();
                    return -1;
                }
                break;

                // for datetime values
            case FIELD_TYPE_DATETIME:
            case FIELD_TYPE_DATE:
            case FIELD_TYPE_TIME:
            case FIELD_TYPE_TIMESTAMP:
                bindbuf[i].buffer_type = MYSQL_TYPE_DATETIME;
                bindbuf[i].buffer = new MYSQL_TIME;
                break;

                // for binary types
            case FIELD_TYPE_TINY_BLOB:
            case FIELD_TYPE_MEDIUM_BLOB:
            case FIELD_TYPE_BLOB:
            case FIELD_TYPE_LONG_BLOB:
                // this is only binary data if charsetnr == 63
                if (field[i].charsetnr == 63) {
                    bindbuf[i].buffer_type = MYSQL_TYPE_BLOB;
                    if (field[i].length > 0 && field[i].length <= init_buf_max) {
                        void* buf = malloc(static_cast<size_t>(field[i].length));
                        bindbuf[i].buffer = buf;
                        bindbuf[i].buffer_length = buf ? field[i].length : 0;
                    } else {
                        // larger or zero-length BLOB column: bind 0-length buffer so refetchTruncated()
                        // checks the actual value length and allocates on demand
                        bindbuf[i].buffer = nullptr;
                        bindbuf[i].buffer_length = 0;
                    }
                    break;
                }

                // for all other types (treated as string)
            default:
                bindbuf[i].buffer_type = MYSQL_TYPE_STRING;
                if (field[i].length <= init_buf_max) {
                    // the byte after the buffer that the library is given holds the terminator, which the library
                    // never writes over: a value of the column's length + 1 bytes (MySQL 8 can give a longer value
                    // than the column's length) is read again (see refetchTruncated()), not given without its
                    // terminator
                    unsigned long blen = field[i].length;
                    void* buf = malloc(static_cast<size_t>(blen) + 1);
                    bindbuf[i].buffer = buf;
                    if (buf) {
                        static_cast<char*>(buf)[blen] = '\0';
                        bindbuf[i].buffer_length = blen;
                    } else {
                        // the library writes nothing into a buffer of no length: every value of the column is read
                        // again, which reports an allocation that fails
                        bindbuf[i].buffer_length = 0;
                    }
                } else {
                    // larger string/TEXT column: bind 0-length buffer so refetchTruncated() allocates on demand
                    bindbuf[i].buffer = nullptr;
                    bindbuf[i].buffer_length = 0;
                }
                break;
        }
        bi[i].mnull = 0;
        bindbuf[i].is_null = &bi[i].mnull;
        bi[i].mlen = 0;
        bindbuf[i].length = &bi[i].mlen;
        bi[i].merror = 0;
        bindbuf[i].error = &bi[i].merror;
    }

    if (mysql_stmt_bind_result(stmt, bindbuf)) {
        // return error code; caller should check mysql_stmt_error() for details
        return -1;
    }
    return 0;
}

// a string or binary value longer than the buffer that the column was bound with (ex: MySQL 8 gives a select-list
// parameter a length of 64 KB) did not fit it: it is read again into a buffer of its length, and the larger buffer is
// bound for the next rows (issue #59)
int MyResult::refetchTruncated(MYSQL_STMT* stmt, ExceptionSink* xsink) {
    // another value that does not fit its type: an error (checked first, so that nothing is changed then)
    for (int i = 0; i < num_fields; ++i) {
        if (bi[i].merror && bindbuf[i].buffer_type != MYSQL_TYPE_STRING
                && bindbuf[i].buffer_type != MYSQL_TYPE_BLOB) {
            return -1;
        }
    }
    // Check max_response_size BEFORE reallocating buffers for any truncated column (qore#10299):
    // mysql_stmt_fetch() has already populated bi[i].mlen with the full length of every column.
    if (max_response_size > 0) {
        uint64_t row_bytes = currentRowBytes();
        uint64_t limit = static_cast<uint64_t>(max_response_size);
        if (row_bytes > limit - total_bytes) {
            limit_exceeded = true;
            xsink->raiseException("DBI:MYSQL:RESPONSE-SIZE-ERROR",
                "MySQL query result exceeded max_response_size limit of %lld bytes",
                static_cast<long long>(max_response_size));
            return -1;
        }
    }
    // the buffers are bound again once the values are read (binding them before would reset the fetch of the
    // row); after a buffer was reallocated, every exit binds them, so that the library never keeps a freed buffer
    bool rebind = false;
    auto bind = [&]() -> int {
        return rebind && mysql_stmt_bind_result(stmt, bindbuf) ? -1 : 0;
    };
    for (int i = 0; i < num_fields; ++i) {
        if (!bi[i].merror) {
            continue;
        }
        unsigned long len = bi[i].mlen;
        if (len == ULONG_MAX) {
            bind();
            xsink->raiseException("DBI:MYSQL:FETCH-ERROR", "column %d value length exceeds maximum buffer size", i);
            return -1;
        }
        // a string is terminated after its length: the byte after the buffer that the library is given holds the
        // terminator, which the library never writes over, so that a later value of the whole length is terminated
        // too (the library terminates only a value shorter than the buffer)
        unsigned long size = len + 1;
        void* nb = realloc(bindbuf[i].buffer, size);
        if (!nb) {
            bind();
            xsink->raiseException("DBI:MYSQL:FETCH-ERROR", "cannot allocate %lu bytes for the value of column %d of "
                "the row", size, i);
            return -1;
        }
        static_cast<char*>(nb)[len] = '\0';
        bindbuf[i].buffer = nb;
        bindbuf[i].buffer_length = len;
        rebind = true;
        if (mysql_stmt_fetch_column(stmt, &bindbuf[i], i, 0)) {
            bind();
            return -1;
        }
        bi[i].mlen = len;
        bi[i].merror = 0;
    }
    if (bind()) {
        return -1;
    }
    return 0;
}

QoreValue MyResult::getBoundColumnValue(int i, bool destructive) {
    QoreValue n;

    unsigned long len = *bindbuf[i].length;

    if (bi[i].mnull)
        n = null();
    else if (bindbuf[i].buffer_type == MYSQL_TYPE_LONGLONG) {
        if (bindbuf[i].is_unsigned) {
            uint64_t u = *((uint64_t*)bindbuf[i].buffer);
            if (isBoundUnsignedOverInt64(i)) {
                // returned exactly as a number, as an int cannot hold it
                char buf[24];
                snprintf(buf, sizeof(buf), "%" PRIu64, u);
                n = new QoreNumberNode(buf);
            } else {
                n = (int64)u;
            }
        } else {
            n = *((int64*)bindbuf[i].buffer);
        }
    }
    else if (bindbuf[i].buffer_type == MYSQL_TYPE_DOUBLE)
        n = *((double*)bindbuf[i].buffer);
    else if (bindbuf[i].buffer_type == MYSQL_TYPE_STRING) {
        const char* p = (const char *)bindbuf[i].buffer;
        // see if this was originally a decimal/numeric type
        if (p && (field[i].type == FIELD_TYPE_DECIMAL
#ifdef FIELD_TYPE_NEWDECIMAL
            || field[i].type == FIELD_TYPE_NEWDECIMAL
#endif
            )) {
            switch (conn->getNumeric()) {
                case OPT_NUM_OPTIMAL: {
                    size_t len = strlen(p);
                    bool has_decimal = (bool)strchr(p, '.');
                    if (has_decimal) {
                        char* c = (char*)p;
                        // trim off trailing zeros
                        while (len && c[len - 1] == '0') {
                            --len;
                            c[len] = '\0';
                        }
                        if (c[len - 1] == '.') {
                            --len;
                            c[len] = '\0';
                            has_decimal = false;
                        }
                    }
                    if (!has_decimal) {
                        bool sign = p[0] == '-';
                        if (sign)
                            --len;
                        if (!strchr(p, '.')
                            && (len < 19
                                || (len == 19 &&
                                    ((!sign && strcmp(p, "9223372036854775807") <= 0)
                                    ||(sign && strcmp(p, "-9223372036854775808") >= 0)))))
                            return strtoll(p, 0, 10);
                    }
                    return new QoreNumberNode(p);
                }
                case OPT_NUM_NUMERIC:
                    return new QoreNumberNode(p);
            }
            // fall through and return as a string
        }

        //printd(5, "string destr: %d (%ld): '%s' flen: %ld blen: %ld charsetnr: %d\n", destructive, strlen(p), p, field[i].length, len, field[i].charsetnr);

        // return a binary object for binary values
        if (field[i].charsetnr == 63) {
            if (!p || !len) {
                n = new BinaryNode();
            } else if (destructive) {
                n = new BinaryNode((void*)p, len);
                bindbuf[i].buffer = 0;
            } else {
                BinaryNode* b = new BinaryNode();
                b->append(p, len);
                n = b;
            }
        } else {
            //printd(5, "string destr: %d (%ld): '%s'\n", destructive, strlen(p), p);
            if (!p || !len) {
                n = new QoreStringNode(enc);
            } else if (destructive) {
                n = new QoreStringNode((char*)p, len, len + 1, enc);
                bindbuf[i].buffer = 0;
            } else {
                n = new QoreStringNode(p, len, enc);
            }
        }
    } else if (bindbuf[i].buffer_type == MYSQL_TYPE_DATETIME) {
        MYSQL_TIME *t = (MYSQL_TIME*)bindbuf[i].buffer;
        n = qore_mysql_makedt(*conn, t->year, t->month, t->day, t->hour, t->minute, t->second, t->second_part);
    } else if (bindbuf[i].buffer_type == MYSQL_TYPE_BLOB) {
        if (!bindbuf[i].buffer || !len) {
            n = new BinaryNode();
        } else if (destructive) {
            n = new BinaryNode(bindbuf[i].buffer, len);
            bindbuf[i].buffer = 0;
        } else {
            BinaryNode* b = new BinaryNode;
            b->append(bindbuf[i].buffer, len);
            n = b;
        }
    }

    //printd(5, "MyResult::getBoundColumnValue(%d) this: %p returning: %p (%s)\n", i, this, n, get_type_name(n));
    return n;
}

//! Returns true if the current error on \a db is a client or connection-ending error that requires aborting
//! the connection rather than a server-side SQL error where the server ended the result cleanly (qore#10299).
static bool qore_mysql_error_aborts_conn(MYSQL* db) {
    unsigned int err = mysql_errno(db);
    if (!err) {
        return false;
    }
    return qore_mysql_is_client_error(err)
        || qore_mysql_connection_lost(err, mysql_sqlstate(db), qore_mysql_is_mariadb(db));
}

//! Returns true if the current error on \a stmt (falling back to \a db) is a client or connection-ending error
//! that requires aborting the connection rather than a server-side SQL error (qore#10299).
static bool qore_mysql_stmt_error_aborts_conn(MYSQL_STMT* stmt, MYSQL* db) {
    unsigned int err = mysql_stmt_errno(stmt);
    if (err) {
        return qore_mysql_is_client_error(err)
            || qore_mysql_connection_lost(err, mysql_stmt_sqlstate(stmt), qore_mysql_is_mariadb(db));
    }
    return qore_mysql_error_aborts_conn(db);
}

void QoreMysqlBindGroup::reset(ExceptionSink* xsink, bool allow_abort_conn) {
   if (bind) {
      delete [] bind;
      bind = 0;
   }

   bool abort_conn = false;
   if (stmt) {
      // If a response-size limit was exceeded on an unbuffered prepared statement, drain up to
      // QORE_MYSQL_MAX_DRAIN_BYTES so small remaining results keep the connection and any open transaction
      // intact; if the unread rest exceeds the cap, shut down the socket before mysql_stmt_close() so it
      // returns immediately without draining an unbounded rest (qore#10299).
      if (myres.wasLimitExceeded() && mydata && mydata->db) {
         // Rebind string/BLOB columns with 0-length buffers so libmysqlclient never writes into any
         // buffer that may have been stolen or freed (qore#10299).
         if (myres.bindZeroLengthForDrain(stmt)) {
            abort_conn = true;
         } else {
            uint64_t drained = 0;
            while (drained <= QORE_MYSQL_MAX_DRAIN_BYTES) {
               int frc = mysql_stmt_fetch(stmt);
               if (frc == MYSQL_NO_DATA) {
                  break;
               }
               if (frc && frc != MYSQL_DATA_TRUNCATED) {
                  abort_conn = qore_mysql_stmt_error_aborts_conn(stmt, mydata->db);
                  break;
               }
               drained += myres.currentRowBytes();
               if (drained > QORE_MYSQL_MAX_DRAIN_BYTES) {
                  abort_conn = true;
                  break;
               }
            }
         }
         if (abort_conn) {
            qore_mysql_shutdown_socket(mydata->db);
            if (!allow_abort_conn) {
               mydata->aborted = true;
            }
         }
      }
      mysql_stmt_close(stmt);
      stmt = 0;
   }

   // Free all members before calling ds->connectionAborted(), which may close active statements and destroy
   // QoreMysqlConnection (mydata); do not touch any member of this after connectionAborted() (qore#10299).
   myres.reset();
   mydata = nullptr;

   if (str) {
      delete str;
      str = 0;
   }

   if (head) {
      QoreMysqlBindNode* w = head;
      while (w) {
         head = w->next;
         w->del(xsink);
         w = head;
      }
      tail = 0;
   }

   if (abort_conn && ds) {
      Datasource* abort_ds = ds;
      if (wasInTransaction(abort_ds) && xsink) {
         ReferenceHolder<QoreHashNode> arg(new QoreHashNode(autoTypeInfo), nullptr);
         arg->setKeyValue("transaction_lost", true, nullptr);
         xsink->raiseExceptionArg("DBI:MYSQL:CONNECTION-ERROR", arg.release(),
            "connection to MySQL database server closed while in a transaction; transaction has been lost");
      }
      // For SQLStatement::close(), the caller may already hold the datasource's non-recursive lock m (e.g.
      // inside ds.rollback() or ds.close() -> transactionDone()), so never call connectionAborted() here; the
      // shut-down socket makes the next operation take the standard lost-connection path (qore#10299).
      if (allow_abort_conn) {
         abort_ds->connectionAborted();
      }
   }
}

int QoreMysqlBindGroup::prepare(bool unsupported_ok, ExceptionSink* xsink) {
   assert(!stmt);
   if (qore_check_cancel(xsink)) {
      return -1;
   }
   stmt = mydata->stmt_init(xsink);
   if (!stmt) {
      return -1;
   }

   bool reconnected = false;
   if (mydata->aborted) {
      if (qore_check_cancel(xsink) || mydata->reconnect(ds, stmt, xsink)) {
         return -1;
      }
      reconnected = true;
   }
   while (mysql_stmt_prepare(stmt, str->getBuffer(), str->strlen())) {
      // read the error from the statement; a client-side statement error is not reported on the
      // connection at all
      unsigned int en = mysql_stmt_errno(stmt);
      // the request could not be sent, or its reply was lost, which is the only error of a lost connection that
      // libmysqlclient reports; nothing has been executed in either case
      if (!reconnected && (en == CR_SERVER_GONE_ERROR || qore_mysql_reply_lost(en))) {
         if (qore_check_cancel(xsink) || mydata->reconnect(ds, stmt, xsink)) {
            return -1;
         }
         // prepare the statement again on the new connection
         reconnected = true;
         continue;
      }
      if (en == ER_UNSUPPORTED_PS && unsupported_ok) {
         return 1;
      }
      MysqlDiagnostic(*ds, stmt).raiseNumbered(xsink, "DBI:MYSQL:STATEMENT-ERROR");
      return -1;
   }

   prepared_connection = mydata->connection_number;
   return 0;
}

int QoreMysqlBindGroup::prepareAgain(ExceptionSink* xsink) {
    if (qore_check_cancel(xsink)) {
        return -1;
    }
    // a statement of a lost transaction does not run on the new connection outside of the transaction
    if (mydata->checkTransactionLost(xsink)) {
        return -1;
    }
    MYSQL_STMT* new_stmt = mydata->stmt_init(xsink);
    if (!new_stmt) {
        return -1;
    }
    if (mysql_stmt_prepare(new_stmt, str->c_str(), str->strlen())) {
        MysqlDiagnostic(*ds, new_stmt).raiseNumbered(xsink, "DBI:MYSQL:STATEMENT-ERROR");
        mysql_stmt_close(new_stmt);
        return -1;
    }
    mysql_stmt_close(stmt);
    stmt = new_stmt;
    prepared_connection = mydata->connection_number;

    if (bindArgs(xsink)) {
        // the statement is not executed until it is bound again
        bind_failed = true;
        return -1;
    }
    return 0;
}

int QoreMysqlBindGroup::bindArgs(ExceptionSink* xsink) {
    // the client library reads one bind for each placeholder that the server counted in the statement, also for
    // MySQL's own placeholders ("?"), which have no value here: a statement is refused if the number of its values
    // isn't the number of its placeholders, before anything is bound
    unsigned long param_count = mysql_stmt_param_count(stmt);
    if (param_count != static_cast<unsigned long>(len)) {
        xsink->raiseException("DBI:MYSQL:BIND-ERROR", "the SQL has %lu placeholder%s, but %d value%s bound; a "
            "statement is refused if the number of its values isn't the number of its placeholders", param_count,
            param_count == 1 ? "" : "s", len, len == 1 ? " is" : "s are");
        return -1;
    }
    if (!len)
        return 0;

    if (!bind) {
        // allocate bind buffer
        bind = new MYSQL_BIND[len];
        // zero out bind memory
        memset(bind, 0, sizeof(MYSQL_BIND) * len);
    }

    // (re-)bind all values/placeholders
    QoreMysqlBindNode* w = head;
    int pos = 0;
    while (w) {
        printd(5, "MBG::MBG() binding value at position %d (%s)\n", pos, w->data.value.getTypeName());
        // nothing of the bind before is kept (ex: a length or a NULL mark)
        memset(&bind[pos], 0, sizeof(MYSQL_BIND));
        if (w->bindValue(*mydata, &bind[pos], xsink))
            return -1;
        pos++;
        w = w->next;
    }

    // now perform the bind
    if (mysql_stmt_bind_param(stmt, bind)) {
        MysqlDiagnostic(*ds, stmt).raiseNumbered(xsink, "DBI:MYSQL-ERROR");
        return -1;
    }

    return 0;
}

int QoreMysqlBindGroup::rebindArgs(const QoreListNode* args, ExceptionSink* xsink) {
    // the statement is not executed until this bind succeeds
    bind_failed = true;

    // all values are checked before any value of the bind before is released
    unsigned pos = 0;
    for (QoreMysqlBindNode* w = head; w; w = w->next, ++pos) {
        QoreValue v = args->retrieveEntry(pos);
        if (!QoreMysqlBindNode::canBind(v)) {
            xsink->raiseException("DBI-EXEC-EXCEPTION", "type '%s' is not supported for SQL binding",
                v.getTypeName());
            return -1;
        }
    }

    pos = 0;
    for (QoreMysqlBindNode* w = head; w; w = w->next, ++pos) {
        if (w->rebind(args->retrieveEntry(pos), xsink))
            return -1;
    }

    // a statement prepared on another connection is prepared again on this one, which binds the values
    if (prepared_connection != mydata->connection_number) {
        if (prepareAgain(xsink)) {
            return -1;
        }
    } else if (bindArgs(xsink)) {
        return -1;
    }
    bind_failed = false;
    return 0;
}

int QoreMysqlBindGroup::prepareAndBind(const QoreString* ostr, const QoreListNode* args, ExceptionSink* xsink) {
   // create copy of string and convert encoding if necessary
   str = ostr->convertEncoding(ds->getQoreEncoding(), xsink);
   if (!str)
      return -1;

   // parse query and bind variables/placeholders, return on error
   if (parse(args, xsink))
      return -1;

   //printd(5, "mysql prepare: (%d) %s\n", str->strlen(), str->getBuffer());

   // prepare the statement for execution
   int rc = prepare(true, xsink);
   if (rc)
      return rc;

   // if there is data to bind, then bind it
   if (bindArgs(xsink))
      return -1;

   return 0;
}

#define QMDC_LINE 1
#define QMDC_BLOCK 2

int QoreMysqlBindGroup::parse(const QoreListNode* args, ExceptionSink* xsink) {
    char quote = 0;

    const char *p = str->getBuffer();
    int index = 0;
    QoreString tmp(ds->getQoreEncoding());

    int comment = 0;

    while (*p) {
        if (!quote) {
            if (!comment) {
                if ((*p) == '-' && (*(p+1)) == '-') {
                    comment = QMDC_LINE;
                    p += 2;
                    continue;
                }

                if ((*p) == '#') {
                    comment = QMDC_LINE;
                    ++p;
                    continue;
                }

                if ((*p) == '/' && (*(p+1)) == '*') {
                    comment = QMDC_BLOCK;
                    p += 2;
                    continue;
                }
            } else {
                if (comment == QMDC_LINE) {
                    if ((*p) == '\n' || ((*p) == '\r'))
                        comment = 0;
                    ++p;
                    continue;
                }

                assert(comment == QMDC_BLOCK);
                if ((*p) == '*' && (*(p+1)) == '/') {
                    comment = 0;
                    p += 2;
                    continue;
                }

                ++p;
                continue;
            }

            if ((*p) == '%') { // found value marker
                QoreValue v = args ? args->retrieveEntry(index++) : QoreValue();
                int offset = p - str->getBuffer();

                p++;
                if ((*p) == 'd') {
                    DBI_concat_numeric(&tmp, v);
                    str->replace(offset, 2, tmp.c_str());
                    p = str->getBuffer() + offset + tmp.strlen();
                    tmp.clear();
                    continue;
                }
                if ((*p) == 's') {
                    if (DBI_concat_string(&tmp, v, xsink))
                        return -1;
                    str->replace(offset, 2, tmp.c_str());
                    p = str->getBuffer() + offset + tmp.strlen();
                    tmp.clear();
                    continue;
                }
                if ((*p) != 'v') {
                    xsink->raiseException("DBI-EXEC-PARSE-EXCEPTION", "invalid value specification (expecting '%%v' or '%%d', got %%%c)", *p);
                    return -1;
                }
                p++;
                if (isalpha(*p)) {
                    xsink->raiseException("DBI-EXEC-PARSE-EXCEPTION", "invalid value specification (expecting '%%v' or '%%d', got %%v%c)", *p);
                    return -1;
                }

                // replace value marker with "?"
                // find byte offset in case string buffer is reallocated with replace()
                str->replace(offset, 2, "?");
                p = str->getBuffer() + offset;

                printd(5, "QoreMysqlBindGroup::parse() adding value type=%s\n", v.getTypeName());
                add(v);
                continue;
            }

            if ((*p) == ':') { // found placeholder marker
                const char *w = p;

                p++;
                if (!isalpha(*p))
                    continue;

                // get placeholder name
                QoreString tstr;
                while (isalnum(*p) || (*p) == '_')
                    tstr.concat(*(p++));

                printd(5, "QoreMysqlBindGroup::parse() adding output placeholder\n");
                add(tstr.giveBuffer());

                // substitute "@" for ":" in bind name
                // find byte position of start of string
                int offset = w - str->getBuffer();
                str->replace(offset, 1, "@");

                printd(5, "QoreMysqlBindGroup::parse() offset=%d\n", offset);
                continue;
            }
        }

        if (((*p) == '\'') || ((*p) == '\"')) {
            if (!quote)
                quote = *p;
            else if (quote == (*p))
                quote = 0;
            p++;
            continue;
        }

        p++;
    }

    return 0;
}

//! raises the exception for a statement whose result columns MyResult::set() could not read
static void qore_mysql_raise_column_error(const Datasource& ds, MYSQL_STMT* stmt, ExceptionSink* xsink) {
    if (mysql_stmt_errno(stmt)) {
        MysqlDiagnostic(ds, stmt).raise(xsink, "DBI:MYSQL:ERROR", "error reading the result columns: ");
        return;
    }
    // the client library gave no description and reported no error
    xsink->raiseException("DBI:MYSQL:ERROR", "the client library did not describe the %u columns of the result",
        mysql_stmt_field_count(stmt));
}

QoreHashNode* QoreMysqlBindGroup::getOutputHash(ExceptionSink* xsink) {
    ReferenceHolder<QoreHashNode> h(new QoreHashNode, xsink);

    cstr_vector_t::iterator sli = phl.begin();
    while (sli != phl.end()) {
        // check for interrupt at each iteration
        if (qore_check_cancel(xsink)) {
            return nullptr;
        }
        // setup a temporary statement to retrieve values
        MYSQL_STMT *tmp_stmt = mydata->stmt_init(xsink);
        if (!tmp_stmt)
            return nullptr;
        ON_BLOCK_EXIT(mysql_stmt_close, tmp_stmt);

        QoreString qstr;
        qstr.sprintf("select @%s", *sli);

        // prepare the statement for execution
        if (mysql_stmt_prepare(tmp_stmt, qstr.getBuffer(), qstr.strlen())) {
            MysqlDiagnostic(*ds, tmp_stmt).raise(xsink, "DBI:MYSQL:ERROR");
            return nullptr;
        }

        QoreValue v;

        MyResult tmpres(mydata, ds->getQoreEncoding());
        if (tmpres.set(tmp_stmt)) {
            qore_mysql_raise_column_error(*ds, tmp_stmt, xsink);
            return nullptr;
        }
        // don't even execute the statement if there is no result data
        if (tmpres) {
            // execute the temporary statement
            if (mysql_stmt_execute(tmp_stmt)) {
                MysqlDiagnostic(*ds, tmp_stmt).raise(xsink, "DBI:MYSQL:ERROR");
                return nullptr;
            }

            int rows = mysql_stmt_affected_rows(tmp_stmt);
            if (rows) {
                if (tmpres.bind(tmp_stmt)) {
                    MysqlDiagnostic(*ds, tmp_stmt).raise(xsink, "DBI:MYSQL:BIND-ERROR", "error binding result columns: ");
                    return nullptr;
                }

                if (rows > 1) {
                    ReferenceHolder<QoreListNode> l(new QoreListNode(autoTypeInfo), xsink);
                    int frc;
                    while ((frc = qore_mysql_stmt_fetch(*ds, tmp_stmt, mydata->db, xsink, &tmpres)) > 0)
                        l->push(tmpres.getBoundColumnValue(0, true), xsink);
                    if (frc < 0) {
                        return nullptr;
                    }
                    v = l.release();
                }
                else {
                    if (qore_mysql_stmt_fetch(*ds, tmp_stmt, mydata->db, xsink, &tmpres) < 0) {
                        return nullptr;
                    }
                    v = tmpres.getBoundColumnValue(0, true);
                }
            }
        }

        HashAssignmentHelper hah(**h, *sli);
        if (*hah) {
            // find a unique column name
            unsigned num = 1;
            while (true) {
                QoreStringMaker tmp("%s_%d", *sli, num);
                hah.reassign(tmp.c_str());
                if (*hah) {
                    ++num;
                    continue;
                }
                break;
            }
        }

        hah.assign(v, xsink);
        sli++;
    }
    return h.release();
}

int QoreMysqlBindGroup::setResult(ExceptionSink* xsink) {
    if (myres.set(stmt)) {
        qore_mysql_raise_column_error(*ds, stmt, xsink);
        return -1;
    }
    return 0;
}

int QoreMysqlBindGroup::execIntern(ExceptionSink* xsink) {
    assert(stmt);
    if (bind_failed) {
        xsink->raiseException("DBI:MYSQL:BIND-ERROR", "the last bind of the statement failed; it is not executed "
            "until it is bound again");
        return -1;
    }
    myres.reset();

    // Check for interrupt before query execution
    if (qore_check_cancel(xsink)) {
        return -1;
    }

    if (mydata->aborted) {
        xsink->raiseException("DBI:MYSQL:CONNECTION-ERROR",
            "connection to MySQL database server was closed");
        return -1;
    }

    // no statement runs on the new connection outside of a lost transaction
    if (mydata->checkTransactionLost(xsink)) {
        return -1;
    }

    // a statement prepared on another connection is prepared and bound again on this one
    if (prepared_connection != mydata->connection_number && prepareAgain(xsink)) {
        return -1;
    }

    const unsigned status = mydata->db->server_status;
    if (mysql_stmt_execute(stmt)) {
        mysql_raise_execution_error(MysqlDiagnostic(*ds, stmt), xsink, "DBI:MYSQL:ERROR", str->getBuffer(), status);
        return -1;
    }

    return setResult(xsink);
}

int QoreMysqlBindGroup::getDataRows(QoreListNode& l, ExceptionSink* xsink, int max) {
    // row count
    int c = 0;
    while (max < 0 || c < max) {
        int rc = qore_mysql_stmt_fetch(*ds, stmt, mydata->db, xsink, &myres);
        if (rc < 0) {
            return -1;
        }
        if (!rc) {
            break;
        }
        // Check for interrupt periodically during fetch
        if ((c % 100) == 0 && qore_check_cancel(xsink)) {
            return -1;
        }
        l.push(myres.getSingleRow(xsink), xsink);
        assert(!*xsink);
        ++c;
    }

    return 0;
}

int QoreMysqlBindGroup::getDataColumns(QoreHashNode& h, ExceptionSink* xsink, int max, bool cols) {
    assert(h.empty());

    if (cols)
        myres.setupColumns(h);

    // row count
    int c = 0;
    while (max < 0 || c < max) {
        int rc = qore_mysql_stmt_fetch(*ds, stmt, mydata->db, xsink, &myres);
        if (rc < 0) {
            return -1;
        }
        if (!rc) {
            break;
        }
        // Check for interrupt periodically during fetch
        if ((c % 100) == 0 && qore_check_cancel(xsink)) {
            return -1;
        }
        if (h.empty())
            myres.setupColumns(h);

        HashIterator hi(h);
        int i = 0;
        while (hi.next()) {
            QoreListNode* l = hi.get().get<QoreListNode>();
            l->push(myres.getBoundColumnValue(i++), xsink);
        }
        ++c;
    }

    return 0;
}

// a column of an unsigned integer type with a value that an int cannot hold is described as a DECIMAL(20,0) number
// column (BIGINT UNSIGNED has at most 20 digits), so that the typed and columnar results hold its values exactly and
// do not convert them to ints (issue #57)
int QoreMysqlBindGroup::describeUnsignedOverflow(QoreHashNode& desc, ExceptionSink* xsink) {
    for (int i = 0; i < myres.getNumFields(); ++i) {
        if (!myres.hasUnsignedOverflow(i)) {
            continue;
        }
        QoreHashNode* col = desc.getKeyValue(myres.getFieldName(i)).get<QoreHashNode>();
        if (!col) {
            continue;
        }
        col->setKeyValue("type", NT_NUMBER, xsink);
        col->setKeyValue("native_type", new QoreStringNode("DECIMAL(20,0)"), xsink);
        col->setKeyValue("precision", 20, xsink);
        col->setKeyValue("scale", 0, xsink);
        if (*xsink) {
            return -1;
        }
    }
    return 0;
}

#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
QoreColumnarResult* QoreMysqlBindGroup::getDataColumnar(int max, ExceptionSink* xsink) {
    std::vector<std::unique_ptr<MysqlColumnarBuilder>> builders;
    builders.reserve(myres.getNumFields());

    std::unordered_map<std::string, unsigned> seen;
    for (int i = 0; i < myres.getNumFields(); ++i) {
        if (i && !(i % 100) && qore_check_cancel(xsink)) {
            return nullptr;
        }
        builders.emplace_back(new MysqlColumnarBuilder(myres, i,
            mysql_columnar_unique_name(myres.getFieldName(i), ds->getQoreEncoding(), seen), mydata->getNumeric(),
            xsink));
    }

    int c = 0;
    while (max < 0 || c < max) {
        int rc = qore_mysql_stmt_fetch(*ds, stmt, mydata->db, xsink, &myres);
        if (rc < 0) {
            return nullptr;
        }
        if (!rc) {
            break;
        }
        if ((c % 100) == 0 && qore_check_cancel(xsink)) {
            return nullptr;
        }

        for (std::unique_ptr<MysqlColumnarBuilder>& builder : builders) {
            if (builder->append(xsink)) {
                return nullptr;
            }
        }
        ++c;
    }

    ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);
    size_t column_index = 0;
    for (std::unique_ptr<MysqlColumnarBuilder>& builder : builders) {
        if (column_index && !(column_index % 100) && qore_check_cancel(xsink)) {
            return nullptr;
        }
        h->setKeyValue(builder->getName(), builder->finish(xsink), xsink);
        if (*xsink) {
            return nullptr;
        }
        ++column_index;
    }

    ReferenceHolder<QoreHashNode> desc(describe(xsink), xsink);
    if (*xsink) {
        return nullptr;
    }
    if (describeUnsignedOverflow(**desc, xsink)) {
        return nullptr;
    }
    // the columns are named as the builders name them (in lower case, and unique): the description of a column with
    // a value that an int cannot hold is also given under that name, so that it is found (issue #57)
    for (size_t i = 0; i < builders.size(); ++i) {
        if (!myres.hasUnsignedOverflow(static_cast<int>(i))) {
            continue;
        }
        const char* fname = myres.getFieldName(static_cast<int>(i));
        const char* cname = builders[i]->getName();
        if (!strcmp(fname, cname)) {
            continue;
        }
        const QoreHashNode* col = desc->getKeyValue(fname).get<const QoreHashNode>();
        if (col) {
            desc->setKeyValue(cname, col->copy(), xsink);
            if (*xsink) {
                return nullptr;
            }
        }
    }

    return QoreColumnarResult::fromColumnHash(*h, *desc, xsink);
}
#endif

QoreValue QoreMysqlBindGroup::exec(ExceptionSink* xsink, bool cols) {
    if (execIntern(xsink))
        return QoreValue();

    if (myres) {
        ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);

        if (!mysql_stmt_affected_rows(stmt))
            return h.release();

        if (myres.bind(stmt)) {
            MysqlDiagnostic(*ds, stmt).raise(xsink, "DBI:MYSQL:BIND-ERROR", "error binding result columns: ");
            return QoreValue();
        }

        return getDataColumns(**h, xsink, -1, cols) ? QoreValue() : h.release();
    }

    return !hasOutput
        ? QoreValue((int64)mysql_stmt_affected_rows(stmt))
        : QoreValue(getOutputHash(xsink));
}

#ifdef QDBI_METHOD_SELECT_TYPED
QoreValue QoreMysqlBindGroup::execTyped(ExceptionSink* xsink) {
    if (execIntern(xsink)) {
        return QoreValue();
    }

    if (myres) {
        ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);

        if (myres.bind(stmt)) {
            MysqlDiagnostic(*ds, stmt).raise(xsink, "DBI:MYSQL:BIND-ERROR", "error binding result columns: ");
            return QoreValue();
        }

        if (getDataColumns(**h, xsink, -1, true)) {
            return QoreValue();
        }

        ReferenceHolder<QoreHashNode> desc(describe(xsink), xsink);
        if (*xsink) {
            return QoreValue();
        }

        if (describeUnsignedOverflow(**desc, xsink)) {
            return QoreValue();
        }

        QoreHashNode* rv = qore_dbi_make_typed_select_result(ds, *h, *desc, xsink);
        return rv ? QoreValue(rv) : QoreValue();
    }

    return !hasOutput
        ? QoreValue((int64)mysql_stmt_affected_rows(stmt))
        : QoreValue(getOutputHash(xsink));
}

QoreValue QoreMysqlBindGroup::selectRowsTyped(ExceptionSink* xsink) {
    if (execIntern(xsink)) {
        return QoreValue();
    }

    if (myres) {
        ReferenceHolder<QoreListNode> l(new QoreListNode(autoTypeInfo), xsink);

        if (myres.bind(stmt)) {
            MysqlDiagnostic(*ds, stmt).raise(xsink, "DBI:MYSQL:BIND-ERROR", "error binding result columns: ");
            return QoreValue();
        }

        if (getDataRows(**l, xsink)) {
            return QoreValue();
        }

        ReferenceHolder<QoreHashNode> desc(describe(xsink), xsink);
        if (*xsink) {
            return QoreValue();
        }

        if (describeUnsignedOverflow(**desc, xsink)) {
            return QoreValue();
        }

        QoreListNode* rv = qore_dbi_make_typed_select_rows_result(ds, *l, *desc, xsink);
        return rv ? QoreValue(rv) : QoreValue();
    }

    return !hasOutput
        ? QoreValue((int64)mysql_stmt_affected_rows(stmt))
        : QoreValue(getOutputHash(xsink));
}
#endif

#ifdef QDBI_METHOD_SELECT_COLUMNAR
QoreColumnarResult* QoreMysqlBindGroup::selectColumnar(ExceptionSink* xsink) {
    if (execIntern(xsink)) {
        return nullptr;
    }

    if (!myres) {
        xsink->raiseException("COLUMNAR-RESULT-ERROR",
            "Datasource::selectColumnar() requires an SQL statement returning result columns");
        return nullptr;
    }

    if (myres.bind(stmt)) {
        MysqlDiagnostic(*ds, stmt).raise(xsink, "DBI:MYSQL:BIND-ERROR", "error binding result columns: ");
        return nullptr;
    }

    return getDataColumnar(-1, xsink);
}
#endif

QoreValue QoreMysqlBindGroup::selectRows(ExceptionSink* xsink) {
    if (execIntern(xsink))
        return QoreValue();

    if (myres) {
        ReferenceHolder<QoreListNode> l(new QoreListNode(autoTypeInfo), xsink);

        if (!mysql_stmt_affected_rows(stmt))
            return l.release();

        if (myres.bind(stmt)) {
            MysqlDiagnostic(*ds, stmt).raise(xsink, "DBI:MYSQL:BIND-ERROR", "error binding result columns: ");
            return QoreValue();
        }

        return getDataRows(**l, xsink) ? QoreValue() : l.release();
    }

    return !hasOutput
        ? QoreValue((int64)mysql_stmt_affected_rows(stmt))
        : QoreValue(getOutputHash(xsink));
}

QoreHashNode* QoreMysqlBindGroup::selectRow(ExceptionSink* xsink) {
    if (execIntern(xsink)) {
        //printd(5, "QoreMysqlBindGroup::selectRow() this: %p xsink: %d\n", this, (bool)*xsink);
        return nullptr;
    }

    if (myres) {
        my_ulonglong rowcnt = mysql_stmt_affected_rows(stmt);
        //printd(5, "QoreMysqlBindGroup::selectRow() this: %p rowcnt: %d\n", this, (int)rowcnt);
        if (!rowcnt) {
            return nullptr;
        }

        if (myres.bind(stmt)) {
            MysqlDiagnostic(*ds, stmt).raise(xsink, "DBI:MYSQL:BIND-ERROR", "error binding result columns: ");
            return nullptr;
        }

        QoreString tstr;
        const QoreEncoding* enc = ds->getQoreEncoding();

        int rc = qore_mysql_stmt_fetch(*ds, stmt, mydata->db, xsink, &myres);
        if (rc < 0) {
            return nullptr;
        }
        //printd(5, "QoreMysqlBindGroup::selectRow() this: %p fetch: %d\n", this, rc);
        if (rc) {
            ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);

            for (int i = 0; i < myres.getNumFields(); i++)
                assign_column_value(tstr, enc, myres.getFieldName(i), **h, myres.getBoundColumnValue(i, false));

            // see if there is a second row
            rc = qore_mysql_stmt_fetch(*ds, stmt, mydata->db, xsink, &myres);
            if (rc < 0) {
                return nullptr;
            }
            if (rc) {
                xsink->raiseException("DBI-SELECT-ROW-ERROR", "SQL passed to selectRow() returned more than 1 row");
                return nullptr;
            }

            //printd(5, "QoreMysqlBindGroup::selectRow() this: %p returning h: %p\n", this, *h);
            return h.release();
        }

        //printd(5, "QoreMysqlBindGroup::selectRow() this: %p FETCH FAILED!\n", this);
        return nullptr;
    }

    return hasOutput ? getOutputHash(xsink) : nullptr;
}

int QoreMysqlBindNode::bindValue(const QoreMysqlConnection& conn, MYSQL_BIND* buf, ExceptionSink* xsink) {
    //printd(5, "QoreMysqlBindNode::bindValue() type=%s\n", data.value.getTypeName());
    // a value can be bound more than once (a statement prepared again binds the same values): the string of an
    // earlier bind is released, as the new bind replaces it
    if (data.tstr) {
        data.tstr->deref();
        data.tstr = nullptr;
    }

    // bind a NULL value
    if (data.value.isNullOrNothing()) {
        buf->buffer_type = MYSQL_TYPE_NULL;
        return 0;
    }

    qore_type_t ntype = data.value.getType();

    if (ntype == NT_STRING) {
        QoreStringNodeValueHelper bstr(data.value);
        QoreStringNode* bind_str = const_cast<QoreStringNode*>(*bstr);
        const QoreEncoding* enc = conn.ds.getQoreEncoding();
        // convert to the db charset if necessary
        if (bstr->getEncoding() != enc) {
            bind_str = bstr->convertEncoding(enc, xsink);
            if (!bind_str) // exception was thrown
                return -1;
            // save temporary string for later deleting
            data.tstr = bind_str;
        } else if (bstr.is_temp()) {
            bind_str = bstr.getReferencedValue();
            data.tstr = bind_str;
        }

        len = bind_str->strlen();

        buf->buffer_type = MYSQL_TYPE_STRING;
        buf->buffer = (char *)bind_str->getBuffer();
        buf->buffer_length = len + 1;
        buf->length = &len;
        return 0;
    }

    if (ntype == NT_DATE) {
        const DateTimeNode* date = data.value.get<const DateTimeNode>();
        vbuf.assign(conn, *date);

        buf->buffer_type = MYSQL_TYPE_DATETIME;
        buf->buffer = &vbuf.time;
        return 0;
    }

    if (ntype == NT_BINARY) {
        const BinaryNode* b = data.value.get<const BinaryNode>();
        len = b->size();
        buf->buffer_type = MYSQL_TYPE_BLOB;
        buf->buffer = (void*)b->getPtr();
        buf->buffer_length = len;
        buf->length = &len;
        return 0;
    }

    if (ntype == NT_BOOLEAN) {
        vbuf.i4 = data.value.getAsBool();
        buf->buffer_type = MYSQL_TYPE_LONG;
        buf->buffer = (char *)&vbuf.i4;
        return 0;
    }

    if (ntype == NT_INT) {
        buf->buffer_type = MYSQL_TYPE_LONGLONG;
        vbuf.i8 = data.value.getAsBigInt();
        buf->buffer = (char *)&vbuf.i8;
        return 0;
    }

    if (ntype == NT_FLOAT) {
        buf->buffer_type = MYSQL_TYPE_DOUBLE;
        vbuf.f8 = data.value.getAsFloat();
        buf->buffer = (char *)&vbuf.f8;
        return 0;
    }

    if (ntype == NT_NUMBER) {
        const QoreNumberNode* num = data.value.get<const QoreNumberNode>();

        // create string for binding (will be deleted later)
        data.tstr = new QoreStringNode;
        // convert number to string
        num->getStringRepresentation(*data.tstr);

        len = data.tstr->strlen();

        buf->buffer_type = MYSQL_TYPE_STRING;
        buf->buffer = (char *)data.tstr->getBuffer();
        buf->buffer_length = len + 1;
        buf->length = &len;
        return 0;
    }

    xsink->raiseException("DBI-EXEC-EXCEPTION", "type '%s' is not supported for SQL binding", data.value.getTypeName());
    return -1;
}

int QoreMysqlPreparedStatement::prepare(const QoreString& n_sql, const QoreListNode* args, bool n_parse, ExceptionSink* xsink) {
   have_row = false;
   assert(!str);
   // create copy of string and convert encoding if necessary
   str = n_sql.convertEncoding(ds->getQoreEncoding(), xsink);
   if (*xsink)
      return -1;

   if (n_parse && parse(args, xsink))
      return -1;

   if (QoreMysqlBindGroup::prepare(false, xsink))
      return -1;

   return bindArgs(xsink);
}

int QoreMysqlPreparedStatement::bind(const QoreListNode &l, ExceptionSink *xsink) {
   return rebindArgs(&l, xsink);
}

int QoreMysqlPreparedStatement::define(ExceptionSink *xsink) {
   //printd(5, "QoreMysqlPreparedStatement::define() this: %p myres: %d\n", this, (bool)myres);
   if (myres) {
      if (myres.bind(stmt)) {
         MysqlDiagnostic(*ds, stmt).raise(xsink, "DBI:MYSQL:BIND-ERROR", "error binding result columns: ");
         return -1;
      }
   }
   return 0;
}

int QoreMysqlPreparedStatement::exec(ExceptionSink* xsink) {
   // a new result: no row is current until next() fetches one
   have_row = false;
   return execIntern(xsink);
}

//! describes the result columns of the prepared statement from its metadata, without executing it
/** MySQL gives the result set metadata of a prepared statement after it is prepared.  An executed statement leaves its
    result set unread on the connection, so that the connection cannot run another command (\c "Commands out of
    sync") until the statement is closed; a statement that is only described is not executed, so nothing is run and
    the connection stays usable.  %Qore closes the statement after describing it this way.
*/
int QoreMysqlPreparedStatement::execDescribe(ExceptionSink* xsink) {
   assert(stmt);
   have_row = false;
   return setResult(xsink);
}

QoreHashNode* QoreMysqlPreparedStatement::fetchRow(ExceptionSink* xsink) {
   // without a current row, the result buffers hold no value of the result (issue #67)
   if (!myres || !have_row) {
      xsink->raiseException("DBI:MYSQL-FETCH-ROW-ERROR", "no row is current: SQLStatement::next() must be called and "
         "return True before SQLStatement::fetchRow()");
      return 0;
   }
   return myres.getSingleRow(xsink);
}

QoreListNode* QoreMysqlPreparedStatement::fetchRows(int rows, ExceptionSink *xsink) {
   // the rows are read after the current one, which is no longer current
   have_row = false;
   ReferenceHolder<QoreListNode> l(new QoreListNode, xsink);
   return !getDataRows(**l, xsink, rows) ? l.release() : 0;
}

QoreHashNode* QoreMysqlPreparedStatement::fetchColumns(int rows, ExceptionSink *xsink) {
   // the rows are read after the current one, which is no longer current
   have_row = false;
   ReferenceHolder<QoreHashNode> h(new QoreHashNode, xsink);
   return !getDataColumns(**h, xsink, rows) ? h.release() : 0;
}

#ifdef QDBI_METHOD_STMT_FETCH_COLUMNAR
QoreColumnarResult* QoreMysqlPreparedStatement::fetchColumnar(int rows, ExceptionSink *xsink) {
   // the rows are read after the current one, which is no longer current
   have_row = false;
   return getDataColumnar(rows, xsink);
}
#endif

QoreHashNode* QoreMysqlBindGroup::describe(ExceptionSink *xsink) {
   // a statement without result columns is described with an empty hash, as with the other drivers (qore#10030)
   // set up hash for row
   ReferenceHolder<QoreHashNode> h(new QoreHashNode, xsink);
   QoreString namestr("name");
   QoreString maxsizestr("maxsize");
   QoreString typestr("type");
   QoreString dbtypestr("native_type");
   QoreString internalstr("internal_id");
   QoreString nullablestr("nullable");
   QoreString precisionstr("precision");
   QoreString scalestr("scale");

   // copy data or perform per-value processing if needed
   for (int i = 0; i < myres.getNumFields(); ++i) {
      if (i && !(i % 100) && qore_check_cancel(xsink)) {
         return 0;
      }
      ReferenceHolder<QoreHashNode> col(new QoreHashNode, xsink);
      col->setKeyValue(namestr, new QoreStringNode(myres.getFieldName(i)), xsink);
      col->setKeyValue(maxsizestr, myres.getFieldMaxLength(i), xsink);
      col->setKeyValue(internalstr, myres.getFieldType(i), xsink);
      col->setKeyValue(nullablestr, !(myres.getFieldFlags(i) & NOT_NULL_FLAG), xsink);
      switch (myres.getFieldType(i)) {
      case MYSQL_TYPE_TINY:            // TINYINT field
         col->setKeyValue(typestr, NT_INT, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("TINYINT"), xsink);
         break;
      case MYSQL_TYPE_SHORT:           // SMALLINT field
         col->setKeyValue(typestr, NT_INT, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("SMALLINT"), xsink);
         break;
      case MYSQL_TYPE_LONG:            // INTEGER field
         col->setKeyValue(typestr, NT_INT, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("INTEGER"), xsink);
         break;
      case MYSQL_TYPE_INT24:           // MEDIUMINT field
         col->setKeyValue(typestr, NT_INT, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("MEDIUMINT"), xsink);
         break;
      case MYSQL_TYPE_LONGLONG:        // BIGINT field
         col->setKeyValue(typestr, NT_INT, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("BIGINT"), xsink);
         break;
      case MYSQL_TYPE_DECIMAL:         // DECIMAL or NUMERIC field
      case MYSQL_TYPE_NEWDECIMAL:      // Precision math DECIMAL or NUMERIC
         col->setKeyValue(typestr, NT_NUMBER, xsink);
#if defined(QDBI_METHOD_SELECT_COLUMNAR) || defined(QDBI_METHOD_STMT_FETCH_COLUMNAR)
         {
            int32_t precision = 0;
            int32_t scale = 0;
            if (mysql_columnar_decimal_metadata_supported(myres.getFieldMaxLength(i), myres.getFieldDecimals(i),
                    myres.getFieldFlags(i), precision, scale)) {
               QoreStringMaker native_type("NUMERIC(%d,%d)", precision, scale);
               col->setKeyValue(dbtypestr, new QoreStringNode(native_type.c_str()), xsink);
               col->setKeyValue(precisionstr, precision, xsink);
               col->setKeyValue(scalestr, scale, xsink);
               break;
            }
         }
#endif
         col->setKeyValue(dbtypestr, new QoreStringNode("NUMERIC"), xsink);
         break;
      case MYSQL_TYPE_FLOAT:           // FLOAT field
         col->setKeyValue(typestr, NT_FLOAT, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("FLOAT"), xsink);
         break;
      case MYSQL_TYPE_DOUBLE:          // DOUBLE or REAL field
         col->setKeyValue(typestr, NT_FLOAT, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("DOUBLE"), xsink);
         break;
      case MYSQL_TYPE_BIT:             // BIT field
         col->setKeyValue(typestr, NT_INT, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("BIT"), xsink);
         break;
      case MYSQL_TYPE_TIMESTAMP:       // TIMESTAMP field
         col->setKeyValue(typestr, NT_DATE, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("TIMESTAMP"), xsink);
         break;
      case MYSQL_TYPE_DATE:            // DATE field
         col->setKeyValue(typestr, NT_DATE, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("DATE"), xsink);
         break;
      case MYSQL_TYPE_TIME:            // TIME field
         col->setKeyValue(typestr, NT_DATE, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("TIME"), xsink);
         break;
      case MYSQL_TYPE_DATETIME:        // DATETIME field
         col->setKeyValue(typestr, NT_DATE, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("DATETIME"), xsink);
         break;
      case MYSQL_TYPE_YEAR:            // YEAR field
         // bind() binds YEAR as MYSQL_TYPE_LONGLONG and getBoundColumnValue()
         // returns an integer for it, so the described type must be NT_INT to
         // match (it is not returned as a date value)
         col->setKeyValue(typestr, NT_INT, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("YEAR"), xsink);
         break;
      // for the three string-family types a charset number of 63 ("binary")
      // means the column is the binary variant (BINARY/VARBINARY/BLOB) and
      // getBoundColumnValue() returns a binary value for it, so the described
      // type must be NT_BINARY to match -- otherwise the columnar result builder
      // (QoreColumnarResult::fromColumnHash()) creates a buffer<string> and then
      // fails to assign the binary values into it.
      case MYSQL_TYPE_STRING:          // CHAR or BINARY field
         if (myres.getFieldCharsetnr(i) == 63) {
            col->setKeyValue(typestr, NT_BINARY, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("BINARY"), xsink);
         } else {
            col->setKeyValue(typestr, NT_STRING, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("CHAR"), xsink);
         }
         break;
      case MYSQL_TYPE_VAR_STRING:      // VARCHAR or VARBINARY field
         if (myres.getFieldCharsetnr(i) == 63) {
            col->setKeyValue(typestr, NT_BINARY, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("VARBINARY"), xsink);
         } else {
            col->setKeyValue(typestr, NT_STRING, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("VARCHAR"), xsink);
         }
         break;
      case MYSQL_TYPE_BLOB:            // BLOB or TEXT field (use max_length to determine the maximum length)
         if (myres.getFieldCharsetnr(i) == 63) {
            col->setKeyValue(typestr, NT_BINARY, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("BLOB"), xsink);
         } else {
            col->setKeyValue(typestr, NT_STRING, xsink);
            col->setKeyValue(dbtypestr, new QoreStringNode("TEXT"), xsink);
         }
         break;
      case MYSQL_TYPE_SET:             // SET field
      case MYSQL_TYPE_ENUM:            // ENUM field
      case MYSQL_TYPE_GEOMETRY:        // Spatial field
      case MYSQL_TYPE_NULL:            // NULL-type field
      default:
         col->setKeyValue(typestr, -1, xsink);
         col->setKeyValue(dbtypestr, new QoreStringNode("n/a"), xsink);
         break;
      } // switch

      h->setKeyValue(myres.getFieldName(i), col.release(), xsink);
      if (*xsink)
         return 0;
   }

   return h.release();
}

bool QoreMysqlPreparedStatement::next(ExceptionSink* xsink) {
   assert(stmt);
   have_row = qore_mysql_stmt_fetch(*ds, stmt, mydata->db, xsink, &myres) > 0;
   return have_row;
}

static int mysql_stmt_api_prepare(SQLStatement* stmt, const QoreString& str, const QoreListNode* args, ExceptionSink* xsink) {
   assert(!stmt->getPrivateData());

   QoreMysqlPreparedStatement* bg = new QoreMysqlPreparedStatement(stmt->getDatasource());
   stmt->setPrivateData(bg);

   return bg->prepare(str, args, true, xsink);
}

static int mysql_stmt_api_prepare_raw(SQLStatement* stmt, const QoreString& str, ExceptionSink* xsink) {
   assert(!stmt->getPrivateData());

   QoreMysqlPreparedStatement* bg = new QoreMysqlPreparedStatement(stmt->getDatasource());
   stmt->setPrivateData(bg);

   return bg->prepare(str, 0, false, xsink);
}

static int mysql_stmt_api_bind(SQLStatement* stmt, const QoreListNode& l, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->bind(l, xsink);
}

static int mysql_stmt_api_bind_placeholders(SQLStatement* stmt, const QoreListNode& l, ExceptionSink* xsink) {
   xsink->raiseException("DBI:MYSQL-BIND-PLACEHOLDERS-ERROR", "binding placeholders is not necessary or supported with the mysql driver");
   return -1;
}

static int mysql_stmt_api_bind_values(SQLStatement* stmt, const QoreListNode& l, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->bind(l, xsink);
}

static int mysql_stmt_api_exec(SQLStatement* stmt, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->exec(xsink);
}

#ifdef QDBI_METHOD_STMT_EXEC_DESCRIBE
static int mysql_stmt_api_exec_describe(SQLStatement* stmt, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->execDescribe(xsink);
}
#endif

static int mysql_stmt_api_define(SQLStatement* stmt, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->define(xsink);
}

static int mysql_stmt_api_affected_rows(SQLStatement* stmt, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->affectedRows();
}

static QoreHashNode* mysql_stmt_api_get_output(SQLStatement* stmt, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->getOutputHash(xsink);
}

static QoreHashNode* mysql_stmt_api_get_output_rows(SQLStatement* stmt, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->getOutputHash(xsink);
}

static QoreHashNode* mysql_stmt_api_fetch_row(SQLStatement* stmt, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->fetchRow(xsink);
}

static QoreListNode* mysql_stmt_api_fetch_rows(SQLStatement* stmt, int rows, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->fetchRows(rows, xsink);
}

static QoreHashNode* mysql_stmt_api_fetch_columns(SQLStatement* stmt, int rows, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->fetchColumns(rows, xsink);
}

#ifdef QDBI_METHOD_STMT_FETCH_COLUMNAR
static QoreColumnarResult* mysql_stmt_api_fetch_columnar(SQLStatement* stmt, int rows, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->fetchColumnar(rows, xsink);
}
#endif

static QoreHashNode* mysql_stmt_api_describe(SQLStatement* stmt, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->describe(xsink);
}

static bool mysql_stmt_api_next(SQLStatement* stmt, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   return bg->next(xsink);
}

static int mysql_stmt_api_close(SQLStatement* stmt, ExceptionSink* xsink) {
   QoreMysqlPreparedStatement* bg = (QoreMysqlPreparedStatement*)stmt->getPrivateData();
   assert(bg);

   // Detach before reset() so transactionDone() cannot re-enter close() on this statement, and pass
   // allow_abort_conn=false because close() may already be running under the datasource lock (qore#10299).
   stmt->setPrivateData(0);
   bg->reset(xsink, false);
   delete bg;
   return *xsink ? -1 : 0;
}

static QoreValue mysql_to_qore(const MYSQL_FIELD& f, char* row, unsigned long len, const QoreMysqlConnection& conn) {
    // some basic type checking
    switch (f.type) {
        // for integer values
        case FIELD_TYPE_SHORT:
        case FIELD_TYPE_LONG:
        case FIELD_TYPE_INT24:
        case FIELD_TYPE_TINY:
            return atoi(row);

        // for floating point values
        case FIELD_TYPE_FLOAT:
        case FIELD_TYPE_DOUBLE:
            return atof(row);

        // for datetime values
        case FIELD_TYPE_DATETIME: {
            row[4]  = '\0';
            row[7]  = '\0';
            row[10] = '\0';
            row[13] = '\0';
            row[16] = '\0';

            return qore_mysql_makedt(conn, atoi(row), atoi(row + 5), atoi(row + 8), atoi(row + 11), atoi(row + 14), atoi(row + 17));
        }

        // for date values
        case FIELD_TYPE_DATE: {
            row[4] = '\0';
            row[7] = '\0';
            return qore_mysql_makedt(conn, atoi(row), atoi(row + 5), atoi(row + 8));
        }

        // for time values
        case FIELD_TYPE_TIME: {
            row[2] = '\0';
            row[5] = '\0';
            return qore_mysql_makedt(conn, 1970, 1, 1, atoi(row), atoi(row + 3), atoi(row + 6));
        }

        case FIELD_TYPE_TIMESTAMP:
            return new DateTimeNode(conn.getTZ(), row);

        // process binary values
        case FIELD_TYPE_STRING:
            //printd(5, "charset: %d str: %s\n", f.charsetnr, row);
            if (f.charsetnr == 63)
                return new BinaryNode(row, len);
            break;

        // to avoid warning about unhandled types
        default:
            break;
    }

    // the rest defaults to string
    return new QoreStringNode(row, conn.ds.getQoreEncoding());
}

//! RAII guard for a MYSQL_RES obtained from mysql_store_result() or mysql_use_result() (qore#10299).
/** For an unbuffered result (mysql_use_result), every exit path must either read the result to EOF or close the
    connection, otherwise the next command fails with "Commands out of sync".  On early exit (response-size limit,
    conversion error, exception, or thread cancellation), drains up to QORE_MYSQL_MAX_DRAIN_BYTES (1 MiB) without
    allocating Qore values so small rests preserve the connection and any open transaction; if the unread rest
    exceeds 1 MiB (or a client/connection-ending error occurred on the wire), shuts down the socket before
    mysql_free_result() and calls ds.connectionAborted() (rolling back any open transaction on the server, reporting
    a chained DBI:MYSQL:CONNECTION-ERROR with transaction_lost=True when in a transaction, and marking the datasource
    closed).  Server-side SQL errors (e.g. ER_SUBQUERY_NO_1_ROW) end the result set cleanly on the wire and do not
    abort the connection or any open transaction.
*/
class MysqlResultGuard {
public:
    DLLLOCAL MysqlResultGuard(const QoreMysqlConnection& c, MYSQL_RES* r, bool is_unbuffered, ExceptionSink* xs)
        : conn(c), res(r), xsink(xs), unbuffered(is_unbuffered), completed(!is_unbuffered) {
    }

    DLLLOCAL void markCompleted() {
        completed = true;
    }

    DLLLOCAL ~MysqlResultGuard() {
        if (!res) {
            return;
        }
        if (!unbuffered || completed) {
            mysql_free_result(res);
            return;
        }
        bool abort_conn = false;
        if (mysql_errno(conn.db)) {
            abort_conn = qore_mysql_error_aborts_conn(conn.db);
        } else {
            int nfields = static_cast<int>(mysql_num_fields(res));
            uint64_t drained = 0;
            MYSQL_ROW row;
            while ((row = mysql_fetch_row(res))) {
                unsigned long* lens = mysql_fetch_lengths(res);
                if (nfields <= 0) {
                    drained += 8;
                } else {
                    for (int i = 0; i < nfields; ++i) {
                        drained += ((row[i] && lens) ? static_cast<uint64_t>(lens[i]) : 0) + 8;
                    }
                }
                if (drained > QORE_MYSQL_MAX_DRAIN_BYTES) {
                    abort_conn = true;
                    break;
                }
            }
            if (!abort_conn && mysql_errno(conn.db)) {
                abort_conn = qore_mysql_error_aborts_conn(conn.db);
            }
        }
        if (abort_conn) {
            qore_mysql_shutdown_socket(conn.db);
        }
        mysql_free_result(res);
        if (abort_conn) {
            Datasource* abort_ds = &conn.ds;
            if (wasInTransaction(abort_ds) && xsink) {
                ReferenceHolder<QoreHashNode> arg(new QoreHashNode(autoTypeInfo), nullptr);
                arg->setKeyValue("transaction_lost", true, nullptr);
                xsink->raiseExceptionArg("DBI:MYSQL:CONNECTION-ERROR", arg.release(),
                    "connection to MySQL database server closed while in a transaction; transaction has been lost");
            }
            abort_ds->connectionAborted();
        }
    }

private:
    const QoreMysqlConnection& conn;
    MYSQL_RES* res;
    ExceptionSink* xsink;
    bool unbuffered;
    bool completed;
};

static inline uint64_t qore_mysql_row_bytes(int num_fields, MYSQL_ROW row, const unsigned long* lengths) {
    if (num_fields <= 0) {
        return 8;
    }
    uint64_t total = 0;
    for (int i = 0; i < num_fields; ++i) {
        total += ((row[i] && lengths) ? static_cast<uint64_t>(lengths[i]) : 0) + 8;
    }
    return total;
}

static QoreHashNode* get_result_set(const QoreMysqlConnection& conn, MYSQL_RES *res, ExceptionSink* xsink,
        bool single_row = false, MysqlResultGuard* guard = nullptr) {
    MYSQL_ROW row;
    int num_fields = mysql_num_fields(res);
    ReferenceHolder<QoreHashNode> h(new QoreHashNode, xsink);

    // get column names and set up column lists
    MYSQL_FIELD *field = mysql_fetch_fields(res);

    // get list of unique column names
    strvec_t cvec;
    cvec.reserve(num_fields);

    QoreString tstr;
    if (!single_row) {
        for (int i = 0; i < num_fields; i++)
            assign_column_value(tstr, conn.ds.getQoreEncoding(), field[i].name, **h, new QoreListNode(autoTypeInfo), &cvec);
    }

    const int64 max_bytes = conn.getMaxResponseSize();
    uint64_t total_bytes = 0;
    int rn = 0;
    while ((row = mysql_fetch_row(res))) {
        unsigned long* lengths = mysql_fetch_lengths(res);
        assert(lengths);
        rn++;
        // check for interrupt periodically (every 100 rows)
        if ((rn % 100) == 0 && qore_check_cancel(xsink)) {
            return nullptr;
        }
        if (single_row && rn > 1) {
            xsink->raiseException("DBI-SELECT-ROW-ERROR", "SQL passed to selectRow() returned more than 1 row");
            return 0;
        }
        if (max_bytes > 0) {
            uint64_t row_bytes = qore_mysql_row_bytes(num_fields, row, lengths);
            if (row_bytes > static_cast<uint64_t>(max_bytes) - total_bytes) {
                xsink->raiseException("DBI:MYSQL:RESPONSE-SIZE-ERROR",
                    "MySQL query result exceeded max_response_size limit of %lld bytes",
                    static_cast<long long>(max_bytes));
                return nullptr;
            }
            total_bytes += row_bytes;
        }
        for (int i = 0; i < num_fields; i++) {
            QoreValue n = mysql_to_qore(field[i], row[i], lengths[i], conn);
            //printd(5, "get_result_set() row %d col %d: %s (type=%d)=\"%s\"\n", rn, i, field[i].name, field[i].type, row[i]);
            if (single_row)
                assign_column_value(tstr, conn.ds.getQoreEncoding(), field[i].name, **h, n);
            else
                h->getKeyValue(cvec[i].c_str()).get<QoreListNode>()->push(n, xsink);
            if (*xsink) {
                return nullptr;
            }
        }
    }
    if (max_bytes > 0 && mysql_errno(conn.db)) {
        MysqlDiagnostic(conn.ds, conn.db).raise(xsink, "DBI:MYSQL:SELECT-ERROR");
        return nullptr;
    }
    if (guard) {
        guard->markCompleted();
    }
    //printd(5, "get_result_set() conn: %p row: %p h: %p\n", &conn, row, *h);

    return h.release();
}

static QoreListNode* get_result_set_horiz(const QoreMysqlConnection& conn, MYSQL_RES* res, ExceptionSink* xsink,
        MysqlResultGuard* guard = nullptr) {
   MYSQL_ROW row;
   int num_fields = mysql_num_fields(res);
   ReferenceHolder<QoreListNode> l(new QoreListNode(autoTypeInfo), xsink);

   // get column names and set up column lists
   MYSQL_FIELD *field = mysql_fetch_fields(res);

   QoreString tstr;

   const int64 max_bytes = conn.getMaxResponseSize();
   uint64_t total_bytes = 0;
   int rn = 0;
   while ((row = mysql_fetch_row(res))) {
      unsigned long* lengths = mysql_fetch_lengths(res);
      assert(lengths);
      rn++;
      // check for interrupt periodically (every 100 rows)
      if ((rn % 100) == 0 && qore_check_cancel(xsink)) {
         return nullptr;
      }
      if (max_bytes > 0) {
         uint64_t row_bytes = qore_mysql_row_bytes(num_fields, row, lengths);
         if (row_bytes > static_cast<uint64_t>(max_bytes) - total_bytes) {
            xsink->raiseException("DBI:MYSQL:RESPONSE-SIZE-ERROR",
               "MySQL query result exceeded max_response_size limit of %lld bytes",
               static_cast<long long>(max_bytes));
            return nullptr;
         }
         total_bytes += row_bytes;
      }
      ReferenceHolder<QoreHashNode> h(new QoreHashNode(autoTypeInfo), xsink);

      for (int i = 0; i < num_fields; i++) {
         assign_column_value(tstr, conn.ds.getQoreEncoding(), field[i].name, **h, mysql_to_qore(field[i], row[i], lengths[i], conn));
         if (*xsink) {
            return nullptr;
         }
      }

      // add row to output
      l->push(h.release(), xsink);
      if (*xsink) {
         return nullptr;
      }
   }
   if (max_bytes > 0 && mysql_errno(conn.db)) {
      MysqlDiagnostic(conn.ds, conn.db).raise(xsink, "DBI:MYSQL:SELECT-ERROR");
      return nullptr;
   }
   if (guard) {
      guard->markCompleted();
   }

   return l.release();
}

static QoreValue qore_mysql_do_sql(const QoreMysqlConnection& conn, const QoreString* qstr, const QoreListNode* args, ExceptionSink* xsink, bool horiz = false) {
    QORE_TRACE("qore_mysql_do_sql()");

    // Check for interrupt before query execution
    if (qore_check_cancel(xsink)) {
        return QoreValue();
    }

    TempEncodingHelper tqstr(qstr, conn.ds.getQoreEncoding(), xsink);
    if (!tqstr)
        return QoreValue();

    // no statement runs on the new connection outside of a lost transaction
    if (conn.checkTransactionLost(xsink)
        || const_cast<QoreMysqlConnection&>(conn).reconnectIfAborted(&conn.ds, xsink)) {
        return QoreValue();
    }

    const unsigned status = conn.db->server_status;
    if (mysql_query(conn.db, tqstr->getBuffer())) {
        mysql_raise_execution_error(MysqlDiagnostic(conn.ds, conn.db), xsink, "DBI:MYSQL:SELECT-ERROR",
            tqstr->getBuffer(), status);
        return QoreValue();
    }

    if (!mysql_field_count(conn.db))
        return mysql_affected_rows(conn.db);

    const bool unbuffered = conn.getMaxResponseSize() > 0;
    MYSQL_RES* res = unbuffered ? mysql_use_result(conn.db) : mysql_store_result(conn.db);
    if (!res) {
        MysqlDiagnostic(conn.ds, conn.db).raise(xsink, "DBI:MYSQL:SELECT-ERROR");
        return QoreValue();
    }
    MysqlResultGuard guard(conn, res, unbuffered, xsink);

    return horiz
        ? QoreValue(get_result_set_horiz(conn, res, xsink, &guard))
        : QoreValue(get_result_set(conn, res, xsink, false, &guard));
}

static QoreHashNode* qore_mysql_do_select_row(const QoreMysqlConnection& conn, const QoreString* qstr, const QoreListNode* args, ExceptionSink* xsink) {
    QORE_TRACE("qore_mysql_do_select_row()");

    // Check for interrupt before query execution
    if (qore_check_cancel(xsink)) {
        return nullptr;
    }

    TempEncodingHelper tqstr(qstr, conn.ds.getQoreEncoding(), xsink);
    if (!tqstr)
        return 0;

    // no statement runs on the new connection outside of a lost transaction
    if (conn.checkTransactionLost(xsink)
        || const_cast<QoreMysqlConnection&>(conn).reconnectIfAborted(&conn.ds, xsink)) {
        return 0;
    }

    const unsigned status = conn.db->server_status;
    if (mysql_query(conn.db, tqstr->getBuffer())) {
        mysql_raise_execution_error(MysqlDiagnostic(conn.ds, conn.db), xsink, "DBI:MYSQL:SELECT-ERROR",
            tqstr->getBuffer(), status);
        return 0;
    }

    if (!mysql_field_count(conn.db))
        return 0;

    const bool unbuffered = conn.getMaxResponseSize() > 0;
    MYSQL_RES* res = unbuffered ? mysql_use_result(conn.db) : mysql_store_result(conn.db);
    if (!res) {
        MysqlDiagnostic(conn.ds, conn.db).raise(xsink, "DBI:MYSQL:SELECT-ERROR");
        return 0;
    }
    MysqlResultGuard guard(conn, res, unbuffered, xsink);

    //printd(5, "qore_mysql_do_select_row() conn: %p sql: %s\n", &conn, tqstr->c_str());
    return get_result_set(conn, res, xsink, true, &guard);
}

static QoreValue qore_mysql_select_rows(Datasource *ds, const QoreString* qstr, const QoreListNode* args, ExceptionSink* xsink) {
    const QoreMysqlConnection& conn = *((QoreMysqlConnection*)ds->getPrivateData());
    check_init();
    QoreMysqlBindGroupHelper bg(ds, xsink);
    int rc = bg.prepareAndBind(qstr, args, xsink);
    if (rc == -1)
        return 0;

    if (rc == 1)
        return qore_mysql_do_sql(conn, qstr, args, xsink, true);

    return bg.selectRows(xsink);
}

#ifdef QDBI_METHOD_SELECT_TYPED
static QoreValue qore_mysql_shape_typed_rows(Datasource* ds, QoreValue value, ExceptionSink* xsink) {
    ValueHolder holder(value, xsink);
    if (*xsink || holder->getType() != NT_LIST) {
        return holder.release();
    }

    QoreListNode* rv = qore_dbi_make_typed_select_rows_result(ds, holder->get<const QoreListNode>(), nullptr, xsink);
    return rv ? QoreValue(rv) : QoreValue();
}

static QoreValue qore_mysql_select_rows_typed(Datasource* ds, const QoreString* qstr, const QoreListNode* args,
        ExceptionSink* xsink) {
    const QoreMysqlConnection& conn = *((QoreMysqlConnection*)ds->getPrivateData());
    check_init();
    QoreMysqlBindGroupHelper bg(ds, xsink);
    int rc = bg.prepareAndBind(qstr, args, xsink);
    if (rc == -1) {
        return QoreValue();
    }

    if (rc == 1) {
        return qore_mysql_shape_typed_rows(ds, qore_mysql_do_sql(conn, qstr, args, xsink, true), xsink);
    }

    return bg.selectRowsTyped(xsink);
}
#endif

static QoreHashNode* qore_mysql_select_row(Datasource *ds, const QoreString* qstr, const QoreListNode* args, ExceptionSink* xsink) {
    const QoreMysqlConnection& conn = *((QoreMysqlConnection*)ds->getPrivateData());
    check_init();
    QoreMysqlBindGroupHelper bg(ds, xsink);
    int rc = bg.prepareAndBind(qstr, args, xsink);
    //printd(5, "qore_mysql_select_row() conn: %p (rc: %d xsink: %d) sql: %s\n", &conn, rc, (bool)*xsink, qstr->c_str());
    if (rc == -1)
        return 0;

    if (rc == 1)
        return qore_mysql_do_select_row(conn, qstr, args, xsink);

    return bg.selectRow(xsink);
}

static QoreValue qore_mysql_select(Datasource *ds, const QoreString* qstr, const QoreListNode* args, ExceptionSink* xsink) {
    const QoreMysqlConnection& conn = *((QoreMysqlConnection*)ds->getPrivateData());
    check_init();
    QoreMysqlBindGroupHelper bg(ds, xsink);
    int rc = bg.prepareAndBind(qstr, args, xsink);
    if (rc == -1)
        return QoreValue();

    if (rc == 1)
        return qore_mysql_do_sql(conn, qstr, args, xsink);

    return bg.exec(xsink, true);
}

#ifdef QDBI_METHOD_SELECT_TYPED
static QoreValue qore_mysql_shape_typed_columns(Datasource* ds, QoreValue value, ExceptionSink* xsink) {
    ValueHolder holder(value, xsink);
    if (*xsink || holder->getType() != NT_HASH) {
        return holder.release();
    }

    QoreHashNode* rv = qore_dbi_make_typed_select_result(ds, holder->get<const QoreHashNode>(), nullptr, xsink);
    return rv ? QoreValue(rv) : QoreValue();
}

static QoreValue qore_mysql_select_typed(Datasource* ds, const QoreString* qstr, const QoreListNode* args,
        ExceptionSink* xsink) {
    const QoreMysqlConnection& conn = *((QoreMysqlConnection*)ds->getPrivateData());
    check_init();
    QoreMysqlBindGroupHelper bg(ds, xsink);
    int rc = bg.prepareAndBind(qstr, args, xsink);
    if (rc == -1) {
        return QoreValue();
    }

    if (rc == 1) {
        return qore_mysql_shape_typed_columns(ds, qore_mysql_do_sql(conn, qstr, args, xsink), xsink);
    }

    return bg.execTyped(xsink);
}
#endif

#ifdef QDBI_METHOD_SELECT_COLUMNAR
static QoreColumnarResult* qore_mysql_shape_columnar(QoreValue value, ExceptionSink* xsink) {
    ValueHolder holder(value, xsink);
    if (*xsink) {
        return nullptr;
    }
    return qore_columnar_result_from_value(*holder, nullptr, "mysql unprepared select", xsink);
}

static QoreColumnarResult* qore_mysql_select_columnar(Datasource* ds, const QoreString* qstr,
        const QoreListNode* args, ExceptionSink* xsink) {
    const QoreMysqlConnection& conn = *((QoreMysqlConnection*)ds->getPrivateData());
    check_init();
    QoreMysqlBindGroupHelper bg(ds, xsink);
    int rc = bg.prepareAndBind(qstr, args, xsink);
    if (rc == -1) {
        return nullptr;
    }

    if (rc == 1) {
        return qore_mysql_shape_columnar(qore_mysql_do_sql(conn, qstr, args, xsink), xsink);
    }

    return bg.selectColumnar(xsink);
}
#endif

static QoreValue qore_mysql_exec(Datasource *ds, const QoreString* qstr, const QoreListNode* args, ExceptionSink* xsink) {
    const QoreMysqlConnection& conn = *((QoreMysqlConnection*)ds->getPrivateData());
    check_init();
    QoreMysqlBindGroupHelper bg(ds, xsink);
    int rc = bg.prepareAndBind(qstr, args, xsink);
    if (rc == -1)
        return QoreValue();

    if (rc == 1)
        return qore_mysql_do_sql(conn, qstr, args, xsink);

    return bg.exec(xsink);
}

static QoreValue qore_mysql_execRaw(Datasource *ds, const QoreString* qstr, ExceptionSink* xsink) {
    const QoreMysqlConnection& conn = *((QoreMysqlConnection*)ds->getPrivateData());
    check_init();
    return qore_mysql_do_sql(conn, qstr, 0, xsink);
}

#ifdef QORE_MYSQL_HAVE_BULK_LOAD
static int qore_mysql_bulk_load_begin(Datasource* ds, const QoreString* table, const QoreListNode* columns,
        const QoreHashNode* options, ExceptionSink* xsink) {
    return ds->getPrivateDataRef<QoreMysqlConnection>().bulkLoadBegin(table, columns, options, xsink);
}

static int qore_mysql_bulk_load_rows(Datasource* ds, const QoreHashNode* rows, ExceptionSink* xsink) {
    return ds->getPrivateDataRef<QoreMysqlConnection>().bulkLoadRows(rows, xsink);
}

static int qore_mysql_bulk_load_end(Datasource* ds, bool success, ExceptionSink* xsink) {
    return ds->getPrivateDataRef<QoreMysqlConnection>().bulkLoadEnd(success, xsink);
}
#endif

static int qore_mysql_open_datasource(Datasource* ds, ExceptionSink* xsink) {
    check_init();

    MYSQL *db = qore_mysql_init(ds, xsink);
    if (!db)
        return -1;

    QoreMysqlConnection *d_mysql = new QoreMysqlConnection(db, *ds);
    ds->setPrivateData((void*)d_mysql);

    return 0;
}

static int qore_mysql_close_datasource(Datasource* ds) {
    QORE_TRACE("qore_mysql_close_datasource()");

    check_init();

    QoreMysqlConnection *d_mysql = (QoreMysqlConnection*)ds->getPrivateData();

    printd(3, "qore_mysql_close_datasource(): datasource %p closed.\n", ds);

    delete d_mysql;
    ds->setPrivateData(NULL);

    return 0;
}

static QoreValue qore_mysql_get_server_version(Datasource* ds, ExceptionSink* xsink) {
   check_init();
   QoreMysqlConnection *d_mysql = (QoreMysqlConnection*)ds->getPrivateData();
   return d_mysql->getServerVersion();
}

static QoreValue qore_mysql_get_client_version(const Datasource* ds, ExceptionSink* xsink) {
   check_init();
   return mysql_get_client_version();
}

static int mysql_opt_set(Datasource* ds, const char* opt, const QoreValue val, ExceptionSink* xsink) {
    QoreMysqlConnection* mc = (QoreMysqlConnection*)ds->getPrivateData();
    return mc->setOption(opt, val, xsink);
}

static QoreValue mysql_opt_get(const Datasource* ds, const char* opt) {
    QoreMysqlConnection* mc = (QoreMysqlConnection*)ds->getPrivateData();
    return mc->getOption(opt);
}

static void qore_mysql_module_init(QoreModuleInitContext& ctx, ExceptionSink& xsink) {
    // initialize thread key to test for mysql_thread_init()
    pthread_key_create(&ptk_mysql, NULL);
    tclist.push(mysql_thread_cleanup, NULL);

#ifdef HAVE_MYSQL_LIBRARY_INIT
    mysql_library_init(0, 0, 0);
#else
    mysql_server_init(0, 0, 0);
#endif
#ifdef QDBI_METHOD_GET_CONNECT_TARGETS
    mysql_save_default_socket();
#endif

    // populate the method list structure with the method pointers
    qore_dbi_method_list methods;
    methods.add(QDBI_METHOD_OPEN,               qore_mysql_open_datasource);
    methods.add(QDBI_METHOD_CLOSE,              qore_mysql_close_datasource);
    methods.add(QDBI_METHOD_SELECT,             qore_mysql_select);
    methods.add(QDBI_METHOD_SELECT_ROWS,        qore_mysql_select_rows);
#ifdef QDBI_METHOD_SELECT_TYPED
    methods.add(QDBI_METHOD_SELECT_TYPED,       qore_mysql_select_typed);
    methods.add(QDBI_METHOD_SELECT_ROWS_TYPED,  qore_mysql_select_rows_typed);
#endif
#ifdef QDBI_METHOD_SELECT_COLUMNAR
    methods.add(QDBI_METHOD_SELECT_COLUMNAR,    qore_mysql_select_columnar);
#endif
    methods.add(QDBI_METHOD_SELECT_ROW,         qore_mysql_select_row);
    methods.add(QDBI_METHOD_EXEC,               qore_mysql_exec);
    methods.add(QDBI_METHOD_EXECRAW,            qore_mysql_execRaw);
#ifdef QORE_MYSQL_HAVE_BULK_LOAD
    methods.add(QDBI_METHOD_BULK_LOAD_BEGIN,    qore_mysql_bulk_load_begin);
    methods.add(QDBI_METHOD_BULK_LOAD_ROWS,     qore_mysql_bulk_load_rows);
    methods.add(QDBI_METHOD_BULK_LOAD_END,      qore_mysql_bulk_load_end);
#endif
    methods.add(QDBI_METHOD_COMMIT,             qore_mysql_commit);
    methods.add(QDBI_METHOD_ROLLBACK,           qore_mysql_rollback);
    methods.add(QDBI_METHOD_GET_SERVER_VERSION, qore_mysql_get_server_version);
    methods.add(QDBI_METHOD_GET_CLIENT_VERSION, qore_mysql_get_client_version);

    methods.add(QDBI_METHOD_STMT_PREPARE, mysql_stmt_api_prepare);
    methods.add(QDBI_METHOD_STMT_PREPARE_RAW, mysql_stmt_api_prepare_raw);
    methods.add(QDBI_METHOD_STMT_BIND, mysql_stmt_api_bind);
    methods.add(QDBI_METHOD_STMT_BIND_PLACEHOLDERS, mysql_stmt_api_bind_placeholders);
    methods.add(QDBI_METHOD_STMT_BIND_VALUES, mysql_stmt_api_bind_values);
    methods.add(QDBI_METHOD_STMT_EXEC, mysql_stmt_api_exec);
#ifdef QDBI_METHOD_STMT_EXEC_DESCRIBE
    methods.add(QDBI_METHOD_STMT_EXEC_DESCRIBE, mysql_stmt_api_exec_describe);
#endif
    methods.add(QDBI_METHOD_STMT_DEFINE, mysql_stmt_api_define);
    methods.add(QDBI_METHOD_STMT_FETCH_ROW, mysql_stmt_api_fetch_row);
    methods.add(QDBI_METHOD_STMT_FETCH_ROWS, mysql_stmt_api_fetch_rows);
    methods.add(QDBI_METHOD_STMT_FETCH_COLUMNS, mysql_stmt_api_fetch_columns);
#ifdef QDBI_METHOD_STMT_FETCH_COLUMNAR
    methods.add(QDBI_METHOD_STMT_FETCH_COLUMNAR, mysql_stmt_api_fetch_columnar);
#endif
    methods.add(QDBI_METHOD_STMT_DESCRIBE, mysql_stmt_api_describe);
    methods.add(QDBI_METHOD_STMT_NEXT, mysql_stmt_api_next);
    methods.add(QDBI_METHOD_STMT_CLOSE, mysql_stmt_api_close);
    methods.add(QDBI_METHOD_STMT_AFFECTED_ROWS, mysql_stmt_api_affected_rows);
    methods.add(QDBI_METHOD_STMT_GET_OUTPUT, mysql_stmt_api_get_output);
    methods.add(QDBI_METHOD_STMT_GET_OUTPUT_ROWS, mysql_stmt_api_get_output_rows);

    methods.add(QDBI_METHOD_OPT_SET, mysql_opt_set);
    methods.add(QDBI_METHOD_OPT_GET, mysql_opt_get);

    // with a Qore library that has destination options, all options are registered with option flags, as the driver
    // declares DBI_CAP_DESTINATION_OPTIONS (qore#8346); none of them is a credential (QDBI_OPT_SENSITIVE), and all
    // except no-process-defaults choose nothing
    auto register_option = [&methods](const char* name, const char* desc, const QoreTypeInfo* type, bool destination) {
#ifdef QORE_HAVE_DBI_DESTINATION_OPTIONS
        methods.registerOption(name, desc, type, destination ? QDBI_OPT_DESTINATION : 0);
#else
        methods.registerOption(name, desc, type);
#endif
    };
    auto register_plain_option = [&register_option](const char* name, const char* desc,
            const QoreTypeInfo* type = nullptr) {
        register_option(name, desc, type, false);
    };
    register_plain_option(DBI_OPT_NUMBER_OPT, "when set, numeric/decimal values are returned as integers if possible, otherwise as arbitrary-precision number values; the argument is ignored; setting this option turns it on and turns off 'string-numbers' and 'numeric-numbers'");
    register_plain_option(DBI_OPT_NUMBER_STRING, "when set, numeric/decimal values are returned as strings for backwards-compatibility; the argument is ignored; setting this option turns it on and turns off 'optimal-numbers' and 'numeric-numbers'");
    register_plain_option(DBI_OPT_NUMBER_NUMERIC, "when set, numeric/decimal values are returned as arbitrary-precision number values; the argument is ignored; setting this option turns it on and turns off 'string-numbers' and 'optimal-numbers'");
    register_plain_option(DBI_OPT_TIMEZONE, "set the server-side timezone, value must be a string in the format accepted by Timezone::constructor() on the client (ie either a region name or a UTC offset like \"+01:00\"), if not set the server's time zone will be assumed to be the same as the client's", stringTypeInfo);
    register_plain_option(MYSQL_OPT_COLLATION, "set the client-side collation value for the connection", stringTypeInfo);
    register_plain_option(QORE_MYSQL_OPT_CONNECT_TIMEOUT, "connection timeout in seconds; 0 uses the native "
        "client default; applies when opening or reconnecting", bigIntTypeInfo);
    register_plain_option(QORE_MYSQL_OPT_MAX_RESPONSE_SIZE, "maximum result size in bytes for a single MySQL query "
        "(0 = no limit, default: 0); counts server payload bytes plus 8 bytes per cell while rows arrive",
        bigIntTypeInfo);
    // a login of the process is a part of what the code that configured the connection chooses
    register_option(QORE_MYSQL_OPT_NO_PROCESS_DEFAULTS, "when True, the login uses only the user name and password given "
        "in the datasource and none of the process, as the login of a connection that code in a sandbox has configured "
        "does in every case; applies when opening or reconnecting", boolTypeInfo, true);

    // register database functions with DBI subsystem
#ifdef QDBI_METHOD_GET_CONNECT_TARGETS
    methods.add(QDBI_METHOD_GET_CONNECT_TARGETS, mysql_get_connect_targets);
#endif
    DBID_MYSQL = DBI.registerDriver("mysql", methods, mysql_caps);
}

static void qore_mysql_module_ns_init(QoreNamespace* rns, QoreNamespace* qns, ExceptionSink& xsink) {
    QORE_TRACE("qore_mysql_module_ns_init()");
#if defined(HAVE_MYSQL_REAL_CONNECT_START) && defined(_QORE_HAS_CANCELLABLE_POLL)
    qns->addConstant("MYSQL_HAVE_CANCELLABLE_CONNECT", true);
#else
    qns->addConstant("MYSQL_HAVE_CANCELLABLE_CONNECT", false);
#endif
}

static void qore_mysql_module_delete() {
    QORE_TRACE("qore_mysql_module_delete()");

    //printf("mysql delete\n");

    // cleanup any thread data
    tclist.pop(1);
    // delete thread key
    pthread_key_delete(ptk_mysql);

#ifdef HAVE_MYSQL_LIBRARY_INIT
    mysql_library_end();
#endif
}
