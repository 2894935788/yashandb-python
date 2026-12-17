import gc
import os
import subprocess
import sys
import unittest
import yaspy
import test_base

class TestCase(test_base.TestBaseCase):
    need_connection = False
    usr = test_base.TestBaseCase.user
    pwd = test_base.TestBaseCase.passwd

    def test_conn(self):
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd)
        self.assertFalse(conn.autocommit)
        del conn

    def test_conn_cursor(self):
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd)
        self.assertFalse(conn.autocommit)
        cursor = conn.cursor()
        cursor.execute("select * from v$instance")
        row = cursor.fetchone()
        conn.close()
        del cursor
        del conn

    def test_conn_fail(self):
        self.assertRaises(yaspy.DatabaseError, yaspy.connect, dsn="127.0.0.1:1688")

    def test_conn_srv_fail(self):
        self.assertRaises(yaspy.DatabaseError, yaspy.connect, "127.0.0.1:1600", self.user, self.passwd)

    def test_connection_default_autocommit_false(self):
        conn = yaspy.connect(user=self.usr, password=self.pwd, dsn=self.getDsn())
        self.assertFalse(conn.autocommit)

    def test_autocommit_true(self):
        conn = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
        self.assertFalse(conn.autocommit)
        conn.autocommit = True
        self.assertTrue(conn.autocommit)
        cursor = conn.cursor()
        cursor.execute("drop table if exists t_p_autocommit")
        cursor.execute("create table t_p_autocommit(id int)")
        self.assertEqual(0, cursor.rowcount)
        cursor.execute("insert into t_p_autocommit values(1)")
        conn2 = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
        cursor2 = conn2.cursor()
        cursor2.execute("select count(*) from t_p_autocommit")
        row = cursor2.fetchone()
        self.assertEqual(1, row[0])
        cursor.execute("drop table if exists t_p_autocommit")

    def test_autocommit_false(self):
        conn = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
        self.assertFalse(conn.autocommit)
        cursor = conn.cursor()
        cursor.execute(self.dropTable("t_p_autocommit"))
        cursor.execute(self.createTable("t_p_autocommit", "id int"))
        self.assertEqual(0, cursor.rowcount)
        cursor.execute("insert into t_p_autocommit values(1)")
        conn2 = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
        cursor2 = conn2.cursor()
        cursor2.execute("select count(*) from t_p_autocommit")
        row = cursor2.fetchone()
        self.assertEqual(0, row[0])
        cursor.execute("drop table if exists t_p_autocommit")

    def test_repr_connection(self):
        conn = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
        self.assertEqual(repr(conn), f'yaspy.Connection to {self.usr}@{self.getDsn()}')
        conn.close()
        self.assertEqual(repr(conn), f'yaspy.Connection to {self.usr}@{self.getDsn()}')
    
    def test_empty_cursor(self):
        conn = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
        cursor = conn.cursor()
        del cursor
    
    def test_connection_re_close(self):
        conn = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
        conn.close()
        try:
            conn.close()
        except Exception as e:
            error = str(e)
            expectMsg = "not connected"
            self.assertEqual(error, expectMsg)

    def _prepare_rollback_table(self, table):
        conn = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
        try:
            cursor = conn.cursor()
            cursor.execute(f"drop table if exists {table}")
            cursor.execute(f"create table {table}(id int)")
            conn.commit()
        finally:
            conn.close()

    def _count_rollback_rows(self, table):
        conn = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
        try:
            cursor = conn.cursor()
            cursor.execute(f"select count(*) from {table}")
            return cursor.fetchone()[0]
        finally:
            conn.close()

    def _drop_rollback_table(self, table):
        conn = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
        try:
            conn.cursor().execute(f"drop table if exists {table}")
        finally:
            conn.close()

    def test_close_with_rollback(self):
        table = "t_close_with_rollback"
        self._prepare_rollback_table(table)
        try:
            conn = yaspy.connect(
                dsn=self.getDsn(), user=self.usr, password=self.pwd,
                close_with_rollback=True,
            )
            self.assertTrue(conn.close_with_rollback)
            conn.cursor().execute(f"insert into {table} values(1)")
            conn.close()
            self.assertEqual(0, self._count_rollback_rows(table))
        finally:
            self._drop_rollback_table(table)

    def test_close_with_rollback_context_manager_and_default(self):
        table = "t_close_rollback_context"
        self._prepare_rollback_table(table)
        try:
            with yaspy.connect(
                dsn=self.getDsn(), user=self.usr, password=self.pwd,
                close_with_rollback=True,
            ) as conn:
                conn.cursor().execute(f"insert into {table} values(1)")
            self.assertEqual(0, self._count_rollback_rows(table))

            conn = yaspy.connect(dsn=self.getDsn(), user=self.usr, password=self.pwd)
            self.assertFalse(conn.close_with_rollback)
            conn.cursor().execute(f"insert into {table} values(2)")
            conn.close()
            self.assertEqual(1, self._count_rollback_rows(table))
        finally:
            self._drop_rollback_table(table)

    # ---- CP-003/004/005/013 connection crash guards ----
    def _run_connect_subprocess(self, code, timeout=30):
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        script = (
            "import sys\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "import yaspy\n"
            "DSN=sys.argv[2]; U=sys.argv[3]; P=sys.argv[4]\n"
            "exec(sys.argv[5])\n"
            "print('OK')\n"
        )
        try:
            r = subprocess.run(
                [sys.executable, "-c", script, root, self.getDsn(), self.user, self.passwd, code],
                timeout=timeout, capture_output=True, text=True, env=os.environ.copy(),
            )
        except subprocess.TimeoutExpired:
            self.fail("subprocess timed out (crash regression)")
        return r

    def test_cp003_repr_pooled_connection_readable(self):
        """CP-003: repr of a pooled connection must be readable, not crash."""
        code = (
            "p = yaspy.SessionPool(dsn=DSN, user=U, password=P)\n"
            "c = p.acquire()\n"
            "assert isinstance(repr(c), str) and 'Connection' in repr(c)\n"
            "p.release(c); p.close()\n"
        )
        r = self._run_connect_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_cp004_autocommit_after_close_raises(self):
        """CP-004: reading/writing autocommit after close must raise InterfaceError."""
        code = (
            "c = yaspy.connect(dsn=DSN, user=U, password=P)\n"
            "c.close()\n"
            "try: _ = c.autocommit; raise AssertionError('get did not raise')\n"
            "except yaspy.InterfaceError: pass\n"
            "try: c.autocommit = True; raise AssertionError('set did not raise')\n"
            "except yaspy.InterfaceError: pass\n"
        )
        r = self._run_connect_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_cp005_non_str_dsn_raises(self):
        """CP-005: a non-str dsn must raise TypeError, not crash."""
        code = (
            "try: yaspy.connect(123, user=U, password=P); raise AssertionError('no raise')\n"
            "except TypeError: pass\n"
        )
        r = self._run_connect_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_cp013_commit_rollback_after_close(self):
        """R1: commit/rollback after close raise DatabaseError (cx_Oracle semantics, readable message)."""
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd)
        conn.close()
        for op in (conn.commit, conn.rollback):
            with self.assertRaises(yaspy.DatabaseError):
                op()
        # execute after close stays InterfaceError
        with self.assertRaises(yaspy.InterfaceError):
            conn.cursor().execute("select 1 from dual")

    def test_lif001_repeated_connection_init_rejected(self):
        """LIF-001: repeated Connection.__init__ must raise InterfaceError."""
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd)
        try:
            with self.assertRaises(yaspy.InterfaceError):
                conn.__init__(dsn=self.getDsn(), user=self.user, password=self.passwd)
        finally:
            conn.close()

    def test_lif002_repeated_cursor_init_rejected(self):
        """LIF-002: repeated Cursor.__init__ must raise InterfaceError."""
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd)
        try:
            cur = conn.cursor()
            with self.assertRaises(yaspy.InterfaceError):
                cur.__init__(conn)
        finally:
            conn.close()

    def test_leak002_repr_connection_no_leak(self):
        """LEAK-002: 20000 repr(connection) must not accumulate Python heap blocks."""
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd)
        try:
            gc.collect()
            before = sys.getallocatedblocks()
            for _ in range(20000):
                repr(conn)
            gc.collect()
            delta = sys.getallocatedblocks() - before
            self.assertLess(delta, 100, "repr(connection) leaked %d blocks" % delta)
        finally:
            conn.close()

    def test_leak001_partial_rejected_connect_no_leak(self):
        """LEAK-001 (partial, env part): 200 rejected connects (oversized dsn)
        must not accumulate heap blocks / handles."""
        dsn = "x" * 40000
        gc.collect()
        before = sys.getallocatedblocks()
        for _ in range(200):
            try:
                yaspy.connect(dsn=dsn, user=self.user, password=self.passwd)
            except yaspy.ProgrammingError:
                pass
        gc.collect()
        delta = sys.getallocatedblocks() - before
        self.assertLess(delta, 200, "rejected connect leaked %d blocks" % delta)


  
if __name__ == '__main__':
    test_base.run_test_cases()
