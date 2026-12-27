/* -*- mode: c++; indent-tabs-mode: nil -*- */
/*
    MysqlHost.h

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

#ifndef QORE_MYSQL_HOST_H
#define QORE_MYSQL_HOST_H

#include <cstddef>

//! Returns the first character of a host name that no host name or address contains, or nullptr if there is none
/** These are a semicolon, an equals sign, and the control characters: a client library can give them a meaning of its
    own, so that the string is not only a host for it.
*/
static inline const char* mysql_find_invalid_host_char(const char* host) {
    for (const char* p = host; p && *p; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (c == ';' || c == '=' || c < 0x20 || c == 0x7f) {
            return p;
        }
    }
    return nullptr;
}

#endif
