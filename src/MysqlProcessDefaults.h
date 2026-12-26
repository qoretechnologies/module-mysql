/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    MysqlProcessDefaults.h

    Keeps the login of the process out of the connections that sandboxed code has configured

    Qore Programming Language

    Copyright (C) 2026 Qore Technologies, s.r.o.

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

/** @file
    The client library completes a login with values of the process: the password in the MYSQL_PWD environment variable,
    if none is given, the name of the system user, if there is no user name or if the server reads it from a local
    socket, and, if the server asks for such a login,
    the Kerberos ticket of the process or an answer from its terminal.

    These values belong to whoever runs the process.  A connection does not get them if sandboxed code, or code acting
    for it, configured it, or if the datasource has the no-process-defaults option.  Code that no sandbox governs is
    not limited, also if it is parsed with restricting parse options (PO_NO_*).
*/

#ifndef _QORE_MYSQL_PROCESS_DEFAULTS_H
#define _QORE_MYSQL_PROCESS_DEFAULTS_H

#include "qore-mysql.h"

#include <string.h>
#include <memory>

//! a plugin directory that cannot exist
#define QORE_MYSQL_NO_PLUGIN_DIR "/dev/null/none"

#ifdef _QORE_HAS_DATASOURCE_CHOOSER_CALLER_DOMAINS
//! Returns true if sandboxed code, or code acting for it, made an entry of the record of a datasource
/** Code of a library module that sandboxed code called is recorded with the sandbox of its caller.  A sandbox that
    permits uncontrolled APIs does not count, as its code can read the values of the process itself, unless the code (or
    the code that it acted for) is restricted from them.

    Trusted code in a system-policy call (SandboxManager::callWithSystemPolicy()) acts as the system and is not
    sandboxed, so the policy of the entry decides: QoreModuleCommandRestrictions::isSandboxed() sees the caller beyond
    such a call.
*/
static inline bool qore_mysql_is_sandboxed_chooser(const QoreDatasourceConnectChoosers& choosers, size_t i,
        ExceptionSink* xsink) {
    // a record that cannot be read is never a permission
    QoreModuleCommandRestrictions r;
    QoreParseOptions caller;
    if (!choosers.getRestrictions(i, r) || !choosers.getCallerDomainRestrictions(i, caller)
        || !choosers.allowsUncontrolledApis(i)) {
        return true;
    }
    ReferenceHolder<QoreSandboxManager> sm(choosers.getPolicyManagerRef(i), xsink);
    if (!sm) {
        return false;
    }
    // the client library reads the environment, and the Kerberos ticket is a file
    QoreParseOptions restricting(PO_NO_EXTERNAL_INFO);
    restricting |= QoreParseOptions(PO_NO_FILESYSTEM);
    return r.hasAny(restricting) || caller.hasAny(restricting);
}
#endif

//! Determines if the login may use values of the process
/** @param ds the datasource
    @param host_values set to false if the login must not take any value from the process
    @param xsink exception sink

    @return 0 for OK, -1 if an exception was raised
*/
static inline int qore_mysql_check_chooser(const Datasource* ds, bool& host_values, ExceptionSink* xsink) {
    host_values = false;
    {
        // the code that configured the connection can also say so; Datasource::getOptionHash() has another form when
        // the datasource is open, as it is when the driver connects again
        bool on;
        if (qore_mysql_wants_no_process_defaults(ds->getConnectOptions(), on, xsink)) {
            return -1;
        }
        if (on) {
            return 0;
        }
    }
#if defined(_QORE_HAS_DATASOURCE_CONNECT_CHOOSERS) && defined(_QORE_HAS_DATASOURCE_CHOOSER_CALLER_DOMAINS)
    QoreDatasourceConnectChoosers choosers;
    if (ds->getConnectChoosers(choosers, xsink)) {
        return -1;
    }
    size_t num = choosers.size();
    for (size_t i = 0; i < num; ++i) {
        if (qore_mysql_is_sandboxed_chooser(choosers, i, xsink)) {
            return 0;
        }
    }
    // a datasource always has a creator
    host_values = num > 0;
#elif defined(_QORE_HAS_SANDBOX_UNCONTROLLED_API_POLICY)
    // a Qore library without the record: the code that opens the connection decides
    host_values = qore_sandbox_allows_uncontrolled_apis(QoreSandboxManagerHelper::Policy);
#else
    host_values = true;
#endif
    return 0;
}

//! Returns the server of a connection that is made by TCP only
/** @param host the host of the datasource, which can be missing
*/
static inline const char* qore_mysql_get_tcp_host(const char* host) {
    return host && *host ? host : "127.0.0.1";
}

#ifndef HAVE_MARIADB_OPT_RESTRICTED_AUTH
//! Returns the name of a loaded login method that uses other values than the user name and password, or nullptr
/** The client library uses a plugin that is loaded already whatever the plugin directory is: it can be named by
    LIBMYSQL_PLUGINS or have been loaded for another connection.
*/
static inline const char* qore_mysql_get_loaded_method() {
    // looking for a plugin that is not loaded sets an error in the handle
    std::unique_ptr<MYSQL, decltype(&mysql_close)> db(mysql_init(nullptr), mysql_close);
    if (!db || mysql_options(db.get(), MYSQL_PLUGIN_DIR, QORE_MYSQL_NO_PLUGIN_DIR)) {
        return "unknown";
    }
    for (const char* name : {"auth_gssapi_client", "dialog", "authentication_kerberos_client",
            "authentication_ldap_sasl_client", "authentication_oci_client", "authentication_openid_connect_client",
            "authentication_webauthn_client", "authentication_fido_client", "authentication_windows_client"}) {
        if (mysql_client_find_plugin(db.get(), name, MYSQL_CLIENT_AUTHENTICATION_PLUGIN)) {
            return name;
        }
    }
    return nullptr;
}
#endif

//! Prepares a handle for a login that has only the values of the datasource
/** The client library chooses the login method that the server names; only those that use nothing but the user name and
    password of the connection are permitted.

    @return 0 for OK, -1 if an exception was raised
*/
static inline int qore_mysql_restrict_login(MYSQL* db, const Datasource* ds, ExceptionSink* xsink) {
    const char* user = ds->getUsername();
    if (!user || !*user) {
        xsink->raiseException("DBI:MYSQL:OPTION-ERROR", "the connection has no user name, which must be given, as the "
            "connection cannot use the defaults of the process");
        return -1;
    }
    // MariaDB Connector/C reads such a host as a list of settings, which can replace the ones made here; a path would
    // be a socket
    const char* host = ds->getHostName();
    if (host && strpbrk(host, ";=/")) {
        xsink->raiseException("DBI:MYSQL:OPTION-ERROR", "the host name of a connection that cannot use the defaults of "
            "the process must be a host name or an address, without settings of the client library or the path of a "
            "socket");
        return -1;
    }
    // a server can accept the system user of the process, which it reads from a local socket, as the login, so the
    // connection is always made by TCP, also to "localhost"
    unsigned int protocol = MYSQL_PROTOCOL_TCP;
    if (mysql_options(db, MYSQL_OPT_PROTOCOL, &protocol)) {
        xsink->raiseException("DBI:MYSQL:INIT-ERROR", "could not set the protocol of a connection that cannot use the "
            "defaults of the process");
        return -1;
    }
#if defined(HAVE_MYSQL_OPT_LOCAL_INFILE) && !defined(QORE_MYSQL_HAVE_BULK_LOAD)
    // without the driver's own handler, the client library can send any file that the server asks for
    unsigned int local_infile = 0;
    if (mysql_options(db, MYSQL_OPT_LOCAL_INFILE, &local_infile)) {
        xsink->raiseException("DBI:MYSQL:INIT-ERROR", "could not turn off local files for a connection that cannot use "
            "the defaults of the process");
        return -1;
    }
#endif
#ifdef HAVE_MARIADB_OPT_RESTRICTED_AUTH
    int rc = mysql_options(db, MARIADB_OPT_RESTRICTED_AUTH, "mysql_native_password,mysql_old_password,"
        "mysql_clear_password,client_ed25519,sha256_password,caching_sha2_password,parsec");
#else
    // the login methods that use other values than the user name and password are in plugins, which are not found in a
    // directory that cannot exist
    if (const char* method = qore_mysql_get_loaded_method()) {
        xsink->raiseException("DBI:MYSQL:OPTION-ERROR", "the connection cannot use the defaults of the process, but "
            "the process has loaded the login method '%s' into the client library, where the server could ask for it",
            method);
        return -1;
    }
    int rc = mysql_options(db, MYSQL_PLUGIN_DIR, QORE_MYSQL_NO_PLUGIN_DIR);
#endif
    if (rc) {
        xsink->raiseException("DBI:MYSQL:INIT-ERROR", "could not limit the login methods of a connection that cannot "
            "use the defaults of the process");
        return -1;
    }
    return 0;
}

#endif
