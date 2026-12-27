// Copyright 2026 Qore Technologies, s.r.o.
// Pure checks of host names; no client library and no connection is used.
#include "../src/MysqlHost.h"

#include <cstdio>
#include <string>

int main() {
    // host names, addresses, and other forms that the driver accepts: nothing is refused
    const char* const valid[] = {
        nullptr, "", "localhost", "db.example.com", "DB-1.example.com.", "my_host", "127.0.0.1", "::1", "[::1]",
        "fe80::1%eth0", "2001:db8::10", "db1.example.com,db2.example.com", "b\xc3\xbc" "cher.example", " db ", "handler://db",
    };
    for (const char* const& host : valid) {
        if (mysql_find_invalid_host_char(host)) {
            std::fprintf(stderr, "valid host %td was refused\n", &host - valid);
            return 1;
        }
    }

    // each invalid character at the start, in the middle, and at the end; the first one is reported
    std::string invalid = ";=\x7f";
    for (char c = 1; c < 0x20; ++c) {
        invalid += c;
    }
    const std::string name = "db.example.com";
    for (char c : invalid) {
        for (size_t pos : {size_t(0), name.size() / 2, name.size()}) {
            std::string host = name;
            host.insert(pos, 1, c);
            // a later invalid character does not change the result
            for (const std::string& h : {host, host + ";", host + "="}) {
                const char* p = mysql_find_invalid_host_char(h.c_str());
                if (!p || static_cast<size_t>(p - h.c_str()) != pos) {
                    std::fprintf(stderr, "character 0x%02x at %zu was not reported\n", static_cast<unsigned char>(c), pos);
                    return 1;
                }
            }
        }
    }
    return 0;
}
