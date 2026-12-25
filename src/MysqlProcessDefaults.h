/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    MysqlProcessDefaults.h

    Keeps the login of the process out of the connections that restricted code has configured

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
    if none is given, the name of the system user, if there is no user name, and, if the server asks for such a login,
    the Kerberos ticket of the process or an answer from its terminal.

    These values belong to whoever runs the process.  A connection gets them only if all code that configured it may
    read them, and not if the datasource has the no-process-defaults option.
*/

#ifndef _QORE_MYSQL_PROCESS_DEFAULTS_H
#define _QORE_MYSQL_PROCESS_DEFAULTS_H

#include "qore-mysql.h"

#include <strings.h>

//! Determines if the login may use values of the process
/** @param ds the datasource
    @param host_values set to false if the login must not take any value from the process
    @param xsink exception sink

    @return 0 for OK, -1 if an exception was raised
*/
static inline int qore_mysql_check_chooser(const Datasource* ds, bool& host_values, ExceptionSink* xsink) {
    host_values = false;
    {
        // the code that configured the connection can also say so
        ReferenceHolder<QoreHashNode> opts(ds->getOptionHash(), xsink);
        if (qore_mysql_wants_no_process_defaults(*opts)) {
            return 0;
        }
    }
#if defined(_QORE_HAS_DATASOURCE_CONNECT_CHOOSERS) && defined(_QORE_HAS_DATASOURCE_CHOOSER_CALLER_DOMAINS)
    QoreDatasourceConnectChoosers choosers;
    if (ds->getConnectChoosers(choosers, xsink)) {
        return -1;
    }
    // the client library reads the environment and the Kerberos ticket is a file
    QoreParseOptions restricting(PO_NO_EXTERNAL_INFO);
    restricting |= QoreParseOptions(PO_NO_FILESYSTEM);
    size_t num = choosers.size();
    for (size_t i = 0; i < num; ++i) {
        // a record that cannot be read is never a permission
        QoreModuleCommandRestrictions r;
        QoreParseOptions caller;
        if (!choosers.getRestrictions(i, r) || r.isSandboxed() || r.hasAny(restricting)
            || !choosers.getCallerDomainRestrictions(i, caller) || caller.hasAny(restricting)
            || !choosers.allowsUncontrolledApis(i)) {
            return 0;
        }
    }
    // a datasource always has a creator
    host_values = num > 0;
#elif defined(QORE_HAVE_CALLER_AMBIENT_PREDICATES)
    // a Qore library without the record: the code that opens the connection decides
    host_values = qore_caller_may_receive_host_secrets();
#else
    host_values = true;
#endif
    return 0;
}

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
#ifdef HAVE_MARIADB_OPT_RESTRICTED_AUTH
    int rc = mysql_options(db, MARIADB_OPT_RESTRICTED_AUTH, "mysql_native_password,mysql_old_password,"
        "mysql_clear_password,client_ed25519,sha256_password,caching_sha2_password,parsec");
#else
    // the login methods that use other values than the user name and password are in plugins, which are not found in a
    // directory that cannot exist
    int rc = mysql_options(db, MYSQL_PLUGIN_DIR, "/dev/null/none");
#endif
    if (rc) {
        xsink->raiseException("DBI:MYSQL:INIT-ERROR", "could not limit the login methods of a connection that cannot "
            "use the defaults of the process");
        return -1;
    }
    return 0;
}

#endif
