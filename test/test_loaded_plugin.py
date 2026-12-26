#!/usr/bin/env python3
# Copyright 2026 Qore Technologies, s.r.o.
"""Check that a server cannot ask for a login method that the process has loaded into the client library.

A stand-in for such a method answers with an invented text. The server is a listener on the loopback address of this
script; no database is needed. The compiler and the header files of the client library are.
"""
import os
import shlex
import socket
import subprocess
import tempfile
import threading
import unittest


METHOD = "auth_gssapi_client"
ANSWER = b"login of the process"
SCRAMBLE = b"abcdefghijklmnopqrst"

PLUGIN = r"""
#include <mysql.h>
#include <stdarg.h>
/* the public header files do not declare this for both client libraries */
#define ANSWER_ERROR 0
#define ANSWER_OK -1
#ifdef MARIADB_PACKAGE_VERSION
#define HANDLE struct st_mysql
#define INTERFACE_VERSION 0x0101
#else
#define HANDLE struct MYSQL
#define INTERFACE_VERSION MYSQL_CLIENT_AUTHENTICATION_PLUGIN_INTERFACE_VERSION
#endif

struct vio {
    int (*read_packet)(struct vio*, unsigned char**);
    int (*write_packet)(struct vio*, const unsigned char*, int);
};

struct method {
    MYSQL_CLIENT_PLUGIN_HEADER
    int (*authenticate_user)(struct vio*, HANDLE*);
    /* hash_password_bin() or authenticate_user_nonblocking() */
    void (*unused)(void);
};

static int authenticate(struct vio* vio, HANDLE* mysql) {
    unsigned char* data;
    (void)mysql;
    if (vio->read_packet(vio, &data) < 0) {
        return ANSWER_ERROR;
    }
    return vio->write_packet(vio, (const unsigned char*)"@ANSWER@", @SIZE@) ? ANSWER_ERROR : ANSWER_OK;
}

__attribute__((visibility("default"))) struct method _mysql_client_plugin_declaration_ = {
    /* MYSQL_CLIENT_AUTHENTICATION_PLUGIN */
    .type = 2,
    .interface_version = INTERFACE_VERSION,
    .name = "@METHOD@",
    .author = "test",
    .desc = "test",
    .version = {1, 0, 0},
    .license = "MIT",
    .authenticate_user = authenticate,
};
"""

# MariaDB Connector/C 3.4 and later demands TLS and verifies the server by default, which the listener of this script does
# not offer; the driver has no option for it, so that this library, which is loaded before, changes the default
NO_TLS = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <mysql.h>

__attribute__((visibility("default"))) MYSQL* STDCALL mysql_init(MYSQL* mysql) {
    MYSQL* (STDCALL *init)(MYSQL*);
    *(void**)&init = dlsym(RTLD_NEXT, "mysql_init");
    if (!init) {
        return 0;
    }
    mysql = init(mysql);
#ifdef MARIADB_PACKAGE_VERSION
    if (mysql) {
        my_bool verify = 0;
        mysql_options(mysql, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &verify);
    }
#endif
    return mysql;
}
"""

PROGRAM = r"""
%modern
%requires mysql
hash<auto> opts;
if (ENV.TEST_OPTION == "yes") {
    opts."no-process-defaults" = True;
}
Datasource ds({"type": "mysql", "user": "invented", "pass": "invented", "db": "db", "host": "127.0.0.1",
    "port": int(ENV.TEST_PORT), "options": opts});
try {
    ds.open();
} catch (hash<ExceptionInfo> ex) {
    printf("%s: %s\n", ex.err, ex.desc);
}
"""


def library_options():
    """Return the linker options for the client library."""
    for name in ("mariadb_config", "mysql_config"):
        try:
            return shlex.split(subprocess.run([name, "--libs"], check=True, capture_output=True, text=True).stdout)
        except FileNotFoundError:
            pass
    return ["-lmysqlclient" if os.environ.get("MySQL_INCLUDE_DIR") else "-lmariadb"]


def include_options():
    """Return the compiler options for the header files of the client library."""
    if os.environ.get("MySQL_INCLUDE_DIR"):
        directory = os.environ["MySQL_INCLUDE_DIR"]
        return ["-I" + directory, "-I" + os.path.dirname(directory)]
    for name in ("mariadb_config", "mysql_config"):
        try:
            return shlex.split(subprocess.run([name, "--include"], check=True, capture_output=True, text=True).stdout)
        except FileNotFoundError:
            pass
    return ["-I/usr/include/mariadb", "-I/usr/include/mysql"]


class Server:
    """Accept one login, ask for the method and keep the answers."""

    def __init__(self):
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.listener.settimeout(60)
        self.port = self.listener.getsockname()[1]
        self.logins = 0
        self.answer = None
        self.thread = threading.Thread(target=self.run)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *args):
        # end a listener that no login reached
        try:
            socket.create_connection(("127.0.0.1", self.port), 20).close()
        except OSError:
            pass
        self.thread.join()
        self.listener.close()

    @staticmethod
    def read(sock):
        header = sock.recv(4, socket.MSG_WAITALL)
        if len(header) < 4:
            return None, 0
        size = int.from_bytes(header[:3], "little")
        return sock.recv(size, socket.MSG_WAITALL) if size else b"", header[3]

    @staticmethod
    def write(sock, number, data):
        sock.sendall(len(data).to_bytes(3, "little") + bytes([number]) + data)

    def run(self):
        sock, _ = self.listener.accept()
        with sock:
            sock.settimeout(20)
            try:
                self.write(sock, 0, b"\x0a8.0.0-test\0\1\0\0\0" + SCRAMBLE[:8] + b"\0\x0f\xa2\x21\2\0\x08\0\x15"
                           + bytes(10) + SCRAMBLE[8:] + b"\0mysql_native_password\0")
                login, number = self.read(sock)
                if login is None:
                    return
                self.logins += 1
                self.write(sock, number + 1, b"\xfe" + METHOD.encode() + b"\0question")
                self.answer, number = self.read(sock)
                self.write(sock, number + 1, b"\xff\x15\x04#28000refused by the test")
            except OSError:
                pass


class LoadedPluginTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="mysql-loaded-plugin-")
        cls.addClassCleanup(cls.temp.cleanup)
        source = os.path.join(cls.temp.name, "plugin.c")
        with open(source, "w", encoding="utf-8") as f:
            f.write(PLUGIN.replace("@METHOD@", METHOD).replace("@ANSWER@", ANSWER.decode())
                    .replace("@SIZE@", str(len(ANSWER))))
        subprocess.run(["cc", "-shared", "-fPIC", "-o", os.path.join(cls.temp.name, METHOD + ".so"), source]
                       + include_options(), check=True)
        source = os.path.join(cls.temp.name, "no_tls.c")
        with open(source, "w", encoding="utf-8") as f:
            f.write(NO_TLS)
        cls.no_tls = os.path.join(cls.temp.name, "no_tls.so")
        subprocess.run(["cc", "-shared", "-fPIC", "-o", cls.no_tls, source] + include_options()
                       + ["-Wl,--no-as-needed"] + library_options() + ["-ldl"], check=True)

    def connect(self, option, loaded):
        # MySQL's client library and MariaDB Connector/C have their own names for the directory
        env = dict(os.environ, TEST_OPTION=option, LIBMYSQL_PLUGIN_DIR=self.temp.name, MARIADB_PLUGIN_DIR=self.temp.name)
        env.pop("LIBMYSQL_PLUGINS", None)
        env["LD_PRELOAD"] = ":".join(filter(None, (env.get("LD_PRELOAD"), self.no_tls)))
        if loaded:
            env["LIBMYSQL_PLUGINS"] = METHOD
        with Server() as server:
            env["TEST_PORT"] = str(server.port)
            result = subprocess.run(
                shlex.split(os.environ.get("QORE_TEST_COMMAND", "qore")) + ["-b", "--enable-debug", "-"],
                input=PROGRAM, env=env, capture_output=True, text=True, timeout=120)
        self.assertEqual((0, ""), (result.returncode, result.stderr))
        return result.stdout, server

    def test_loaded_is_used(self):
        """The stand-in works: a connection that may use the values of the process answers with it."""
        output, server = self.connect("no", True)
        self.assertEqual(ANSWER, server.answer, output)

    def test_loaded_is_not_used(self):
        output, server = self.connect("yes", True)
        self.assertNotIn("SSL", output)
        self.assertNotEqual(ANSWER, server.answer)
        # MariaDB Connector/C can refuse the method when the server asks for it
        self.assertRegex(output, r"^DBI:MYSQL:(OPTION|CONNECT)-ERROR: ")
        if output.startswith("DBI:MYSQL:OPTION-ERROR"):
            self.assertRegex(output, "has loaded the login method '" + METHOD + "'")
            self.assertEqual(0, server.logins)

    def test_not_loaded(self):
        """The method is not looked for in the plugin directory of the process."""
        output, server = self.connect("yes", False)
        self.assertEqual(1, server.logins, output)
        self.assertNotEqual(ANSWER, server.answer)
        self.assertRegex(output, "^DBI:MYSQL:CONNECT-ERROR: ")


if __name__ == "__main__":
    unittest.main()
