"""Exercise lost COMMIT replies against a disposable MySQL server.

Set QORE_DB_CONNSTR_MYSQL for a disposable TCP server. The
account must be able to create, alter and drop a table.
"""
import os
import re
import secrets
import selectors
import shlex
import socket
import subprocess
import tempfile
import threading
import unittest


PROGRAM = r"""
%modern
%requires mysql
hash<auto> config = parse_datasource(ENV.QORE_DB_CONNSTR_MYSQL);
Datasource observer(config);
config.host = "127.0.0.1";
config.port = int(ENV.PROXY_PORT);
string name = ENV.TEST_TABLE;
observer.exec("create table " + name + " (id int primary key) engine=InnoDB");
observer.commit();
on_exit {
    observer.exec("drop table " + name);
    observer.commit();
}
Datasource ds(config);
string insert = "insert into " + name + " values (1)";
ds.open();
bool refuse = ENV.TEST_CUT == "refused" && is_dir(ENV.TEST_TLS);
if (refuse) {
    # COMMIT during an active XA branch is refused by the server (XAER_RMFAIL).
    ds.execRaw("XA START '" + name + "'");
}
if (ENV.TEST_API == "auto") {
    ds.setAutoCommit(True);
} else if (ENV.TEST_API == "server" || ENV.TEST_API == "server_raw"
        || ENV.TEST_API == "idle" || ENV.TEST_API == "explicit") {
    ds.execRaw("set autocommit = 1");
    if (ENV.TEST_API == "explicit") {
        ds.execRaw("start transaction");
        ds.exec(insert);
    }
} else if (ENV.TEST_API != "insert") {
    ds.exec(insert);
}
# Finish setup with a round trip, including any outstanding statement close.
ds.execRaw("DO 0");
mkdir(ENV.TEST_ARMED);
try {
    if (ENV.TEST_API == "pending" || ENV.TEST_API == "idle" || ENV.TEST_API == "explicit") {
        ds.execRaw(ENV.CUT_COMMAND);
    } else if (ENV.TEST_API == "ddl") {
        ds.execRaw("alter table " + name + " add column added int");
    } else if (ENV.TEST_API == "server_raw") {
        ds.execRaw(insert);
    } else if (ENV.TEST_API == "raw") {
        ds.execRaw(" # heading\n-- comment\n/* test */ cOmMiT WORK");
    } else if (ENV.TEST_API == "exec") {
        ds.exec("commit");
    } else if (ENV.TEST_API == "statement" || ENV.TEST_API == "prepare") {
        AbstractSQLStatement stmt = ds.getSQLStatement();
        stmt.prepare("commit");
        stmt.exec();
    } else if (ENV.TEST_API == "auto" || ENV.TEST_API == "server" || ENV.TEST_API == "insert") {
        ds.exec(insert);
    } else if (ENV.CUT_COMMAND == "ROLLBACK") {
        ds.rollback();
    } else {
        ds.commit();
    }
    printf("success\n");
} catch (hash<ExceptionInfo> ex) {
    printf("%s %d %d %d %d\n", ex.err, ex.arg.alterr_code, ex.arg.alterr.val(),
        ex.arg.alterr_diag.val(), exists ex.arg.commit_outcome_unknown
            ? (ex.arg.commit_outcome_unknown === True ? 1 : -1) : 0);
    if (refuse) {
        # Disconnect rolls back the unprepared XA branch. A failed commit
        # can already have closed the connection, so do not issue more SQL.
        try { ds.close(); } catch (hash<ExceptionInfo> ignored) {}
    } else {
        try { ds.rollback(); } catch (hash<ExceptionInfo> ignored) {}
    }
}
printf("rows %d\n", observer.selectRow("select count(*) as n from " + name).n);
observer.commit();
"""


def read_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise EOFError
        data.extend(chunk)
    return bytes(data)


def packet(sock):
    header = read_exact(sock, 4)
    return header + read_exact(sock, int.from_bytes(header[:3], "little"))


def child_diagnostics(result):
    # Qore exception descriptions, source lines and arguments may include connection data.
    # Keep only allowlisted identifiers, line numbers and fixed diagnostic phrases.
    errors = re.findall(
        r"\b(?:DBI:MYSQL:(?:CONNECT-|COMMIT-|ROLLBACK-|SELECT-|STATEMENT-)?ERROR|"
        r"MODULE-LOAD-ERROR|PARSE-ERROR)\b", result.stderr)
    lines = re.findall(r"(?:<stdin>|<string>|<unknown>|-):([0-9]+)", result.stderr)
    reasons = [reason for reason in ("Access denied", "Unknown database", "TLS", "SSL", "Connection refused",
                                     "Can't connect", "timed out") if reason.lower() in result.stderr.lower()]
    return f"Qore exit {result.returncode}, stderr: {errors[:4]}, lines {lines[:4]}, reasons {reasons}"


def relay_tls(sel, client, cut, api, events, armed):
    """Forward opaque streams. Count synchronous client/server turns, not TCP reads."""
    # exec() and SQLStatement prepare before execution. In Qore autocommit
    # mode the provider issues COMMIT after the prepared INSERT completes.
    skip = {"auto": 2, "server": 1, "insert": 1, "exec": 1, "statement": 1}.get(api, 0)
    sending = False
    while True:
        ready = sel.select(15)
        if not ready:
            raise TimeoutError
        for key, _ in ready:
            data = key.fileobj.recv(65536)
            if not data:
                return
            if key.fileobj is client:
                if not sending and not events and os.path.isdir(armed):
                    if skip:
                        skip -= 1
                    else:
                        events.append("prepare" if cut == "prepare" else "request")
                        if cut in ("before", "prepare"):
                            return
                sending = True
            else:
                if sending and events == ["request"] and cut != "refused":
                    events.append("reply")
                    if cut == "after":
                        return
                sending = False
            key.data.sendall(data)


def relay(listener, target, command, cut, events, env, done):
    """Match COM_QUERY or the execution of the prepared statement by its ID."""
    try:
        client, _ = listener.accept()
        # A failed transaction can prompt a reconnect during cleanup. Never leave it in the accept queue.
        listener.close()
        if done.is_set():
            client.close()
            return
        with client, socket.create_connection(target, timeout=15) as server, selectors.DefaultSelector() as sel:
            client.settimeout(15)
            sel.register(client, selectors.EVENT_READ, server)
            sel.register(server, selectors.EVENT_READ, client)
            statement = None
            while True:
                ready = sel.select(15)
                if not ready:
                    raise TimeoutError
                for key, _ in ready:
                    data = packet(key.fileobj)
                    # SSLRequest has a 32-byte payload and CLIENT_SSL set. From here on
                    # the connection is TLS end to end, not a MySQL packet stream.
                    if key.fileobj is client and data[3] == 1 and len(data) == 36 and data[5] & 8:
                        os.mkdir(env["TEST_TLS"])
                        server.sendall(data)
                        return relay_tls(sel, client, cut, env["TEST_API"], events, env["TEST_ARMED"])
                    request = key.fileobj is client and data[3] == 0
                    sql = (request and data[4] in (3, 22) and data[5:].upper() == command
                           and os.path.isdir(env["TEST_ARMED"]))
                    if sql and data[4] == 22:  # COM_STMT_PREPARE
                        if cut == "prepare":
                            events.append("prepare")
                            return
                        server.sendall(data)
                        reply = packet(server)
                        if reply[4] == 0:
                            statement = reply[5:9]
                        client.sendall(reply)
                        continue
                    if sql or (request and data[4] == 23 and data[5:9] == statement):
                        events.append("request")
                        if cut == "before":
                            return
                        if cut == "refused":
                            # Simulate a server ERR packet (deadlock, SQLSTATE 40001).
                            body = b"\xff\xbd\x04#40001transaction refused"
                            client.sendall(len(body).to_bytes(3, "little") + b"\x01" + body)
                            return
                        server.sendall(data)
                        reply = packet(server)
                        if reply[4] != 0:
                            raise ValueError("expected OK")
                        events.append("ok")
                        if cut == "after":
                            return
                        client.sendall(reply)
                    else:
                        key.data.sendall(data)
    except EOFError:
        pass
    except Exception as exc:
        events.append(type(exc).__name__)


class CommitOutcomeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not os.environ.get("QORE_DB_CONNSTR_MYSQL"):
            raise RuntimeError("Set QORE_DB_CONNSTR_MYSQL for a disposable MySQL TCP server")
        cls.qore = shlex.split(os.environ.get("QORE_TEST_COMMAND", "qore")) + ["-b", "--enable-debug", "-"]
        code = r"""
%modern
hash<auto> config = parse_datasource(ENV.QORE_DB_CONNSTR_MYSQL);
printf("%s\n%d\n", config.host, config.port ?? 3306);
"""
        endpoint = subprocess.run(cls.qore, input=code, capture_output=True, text=True, timeout=30)
        if endpoint.returncode or endpoint.stderr:
            raise RuntimeError(child_diagnostics(endpoint))
        fields = endpoint.stdout.splitlines()
        if len(fields) != 2 or not fields[0] or not fields[1].isdigit() or not 0 < int(fields[1]) <= 65535:
            raise RuntimeError("Commit relay needs a MySQL TCP host and port")
        host, port = fields
        cls.target = (host, int(port))
        # Exercise the observer, proxy and a normal commit once before the cut matrix.
        cls("test_success").check("none", 1)

    def check(self, cut, rows, command="COMMIT", api="dbi", unknown=None):
        events = []
        with tempfile.TemporaryDirectory() as work, socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen()
            listener.settimeout(15)
            env = dict(os.environ, PROXY_PORT=str(listener.getsockname()[1]), CUT_COMMAND=command, TEST_API=api,
                       TEST_TABLE="commit_test_" + secrets.token_hex(8))
            env.update(TEST_ARMED=os.path.join(work, "armed"), TEST_TLS=os.path.join(work, "tls"), TEST_CUT=cut)
            if api == "ddl":
                command = "ALTER TABLE " + env["TEST_TABLE"].upper() + " ADD COLUMN ADDED INT"
            if api in ("insert", "server", "server_raw"):
                command = "INSERT INTO " + env["TEST_TABLE"].upper() + " VALUES (1)"
            done = threading.Event()
            worker = threading.Thread(target=relay,
                                      args=(listener, self.target, command.encode(), cut, events, env, done))
            worker.start()
            try:
                result = subprocess.run(self.qore, input=PROGRAM, text=True,
                                        capture_output=True, env=env, timeout=45)
            finally:
                # The observer can fail before the proxy is contacted.
                done.set()
                if listener.fileno() != -1:
                    try:
                        with socket.create_connection(listener.getsockname(), timeout=1):
                            pass
                    except OSError:
                        pass
                worker.join(20)
            self.assertFalse(worker.is_alive())
            tls = os.path.isdir(env["TEST_TLS"])
        if result.returncode or result.stderr:
            self.fail(f"{child_diagnostics(result)}, relay: {events}")
        expected = ["prepare"] if cut == "prepare" else ["request"]
        if cut in ("after", "none"):
            expected.append("reply" if tls else "ok")
        self.assertEqual(expected, events)
        status, observed = result.stdout.splitlines()
        self.assertEqual("rows " + str(rows), observed)
        if cut == "none":
            self.assertEqual("success", status)
            return
        error, code, state, diagnostic, marker = status.split()
        if api == "prepare":
            # the driver connects again when a prepare fails, and reports the transaction that is lost with it
            self.assertEqual("DBI:MYSQL:CONNECTION-ERROR", error)
        elif api in ("dbi", "auto"):
            self.assertEqual("DBI:MYSQL:" + command + "-ERROR", error)
        else:
            self.assertIn(error, ("DBI:MYSQL:ERROR", "DBI:MYSQL:SELECT-ERROR"))
        self.assertEqual(("1", "1"), (state, diagnostic))
        if cut == "refused":
            self.assertEqual("1399" if tls else "1213", code)
        else:
            codes = (2006, 2013, 2055, 5013, 5014)
            if tls:
                # MariaDB Connector/C can report the end of a TLS connection as an error of the TLS library
                codes += (2026,)
            self.assertIn(int(code), codes)
        if unknown is None:
            unknown = api not in ("insert", "prepare") and command != "ROLLBACK" and cut != "refused"
        self.assertEqual("1" if unknown else "0", marker)

    def test_pending_transaction(self):
        for sql in ("SET AUTOCOMMIT=1", "SET SESSION AUTOCOMMIT = ON", "SET @@SESSION.AUTOCOMMIT=1",
                    "START TRANSACTION", "BEGIN", "/*!40101 SET AUTOCOMMIT=1 */"):
            with self.subTest(sql=sql):
                self.check("after", 1, sql, "pending", True)
        for sql in ("DO 1", "SAVEPOINT S", "SET SESSION SQL_NOTES=0", "ROLLBACK",
                    "CREATE TEMPORARY TABLE PROBE (I INT)"):
            with self.subTest(sql=sql):
                self.check("after", 0, sql, "pending", False)
        for sql in ("SELECT 1", "SHOW TABLES", "UPDATE T SET I=1", "DELETE FROM T", "REPLACE INTO T VALUES(1)",
                    "WITH C AS (SELECT 1) SELECT * FROM C", "RELEASE SAVEPOINT S"):
            with self.subTest(sql=sql):
                self.check("before", 0, sql, "pending", False)

    def test_conservative_classification(self):
        for sql in ("CALL P()", "LOCK TABLES T WRITE", "LOAD DATA INFILE 'F' INTO TABLE T",
                    "/*M! SET AUTOCOMMIT=1 */", "/* COMMENT */ BEGIN"):
            with self.subTest(sql=sql):
                self.check("before", 0, sql, "pending", True)
        self.check("before", 0, "WITH C AS (SELECT 1) UPDATE T SET I=1", "idle", True)

    def test_explicit_transaction_overrides_autocommit(self):
        self.check("before", 0, "UPDATE T SET I=1", "explicit", False)
        self.check("after", 1, "BEGIN", "explicit", True)

    def test_idle_autocommit(self):
        for sql in ("BEGIN", "START TRANSACTION", "DO 1", "SET AUTOCOMMIT=1"):
            with self.subTest(sql=sql):
                self.check("after", 0, sql, "idle", False)
        for sql in ("SELECT 1", "SHOW TABLES", "WITH C AS (SELECT 1) SELECT * FROM C"):
            with self.subTest(sql=sql):
                self.check("before", 0, sql, "idle", False)

    def test_before_commit(self):
        self.check("before", 0)

    def test_after_commit(self):
        self.check("after", 1)

    def test_server_refusal(self):
        self.check("refused", 0)

    def test_rollback(self):
        self.check("after", 0, "ROLLBACK")

    def test_sql_commit(self):
        for api in ("raw", "exec", "statement"):
            command = " # HEADING\n-- COMMENT\n/* TEST */ COMMIT WORK" if api == "raw" else "COMMIT"
            for cut, rows in (("before", 0), ("after", 1)):
                with self.subTest(api=api, cut=cut):
                    self.check(cut, rows, command, api)

    def test_autocommit(self):
        for api in ("auto", "server", "server_raw"):
            with self.subTest(api=api):
                self.check("after", 1, api=api)

    def test_uncommitted_insert(self):
        self.check("after", 0, api="insert")

    def test_prepare_only(self):
        self.check("prepare", 0, api="prepare")

    def test_implicit_commit(self):
        self.check("after", 1, api="ddl")

    def test_success(self):
        self.check("none", 1)


if __name__ == "__main__":
    unittest.main()
