import gc
import os
import subprocess
import sys
import threading

import test_base
import yaspy


class TestCase(test_base.TestBaseCase):
    def test_pool_repr(self):
        pool = yaspy.SessionPool(self.user, self.passwd, self.getDsn())
        self.assertEqual(str(pool), f"yaspy.SessionPool to {self.user}@{self.getDsn()}")

    def test_pool_create_close(self):
        # 默认参数创建
        pool = yaspy.SessionPool(self.user, self.passwd, self.getDsn())
        self.assertEqual(pool.dsn, self.getDsn())
        self.assertEqual(pool.username, self.user)
        self.assertEqual(pool.password, self.passwd)
        self.assertEqual(pool.min, 1)
        self.assertEqual(pool.max, 4)
        self.assertEqual(pool.increment, 1)
        pool.close()
        # 指定参数创建
        pool = yaspy.SessionPool(
            dsn=self.getDsn(), user=self.user, password=self.passwd, min=4, max=8, increment=2, getmode=1
        )
        self.assertEqual(pool.dsn, self.getDsn())
        self.assertEqual(pool.username, self.user)
        self.assertEqual(pool.password, self.passwd)
        self.assertEqual(pool.min, 4)
        self.assertEqual(pool.max, 8)
        self.assertEqual(pool.increment, 2)
        pool.close()
        
    def test_connection_acquire_relase(self):
        pool = yaspy.SessionPool(dsn=self.getDsn(), user=self.user, password=self.passwd)
        # 对象赋值方式使用
        conn1 = pool.acquire()
        with conn1.cursor() as cursor:
            cursor.execute("select 'conn1' from dual")
            self.assertEqual(cursor.fetchall(), [("conn1",)])
        pool.release(conn1)
        conn2 = pool.acquire()
        with conn2.cursor() as cursor:
            cursor.execute("select 'conn2' from dual")
            self.assertEqual(cursor.fetchall(), [("conn2",)])
        pool.release(connection=conn2)
        # 通过上下文管理方式自动管理连接对象
        with pool.acquire() as conn3:
            with conn3.cursor() as cursor:
                cursor.execute("select 'conn3' from dual")
                self.assertEqual(cursor.fetchall(), [("conn3",)])
        # 测试同时获取超过连接池最大限制（默认4）连接数量
        conn4 = pool.acquire()
        with conn4.cursor() as cursor:
            cursor.execute("select 'conn4' from dual")
            self.assertEqual(cursor.fetchall(), [("conn4",)])
        conn5 = pool.acquire()
        with conn5.cursor() as cursor:
            cursor.execute("select 'conn5' from dual")
            self.assertEqual(cursor.fetchall(), [("conn5",)])
        conn6 = pool.acquire()
        with conn6.cursor() as cursor:
            cursor.execute("select 'conn6' from dual")
            self.assertEqual(cursor.fetchall(), [("conn6",)])
        conn7 = pool.acquire()
        with conn7.cursor() as cursor:
            cursor.execute("select 'conn7' from dual")
            self.assertEqual(cursor.fetchall(), [("conn7",)])
        try:
            conn8 = pool.acquire()
        except Exception as e:
            errStr = str(e)
            if "connPool size is max" not in errStr:
                raise Exception("FAILED")
        # 释放一个连接后再次获取，预期成功
        pool.release(conn7)
        try:
            conn8 = pool.acquire()
        except Exception:
            raise Exception("FAILED")
        with conn8.cursor() as cursor:
            cursor.execute("select 'conn8' from dual")
            self.assertEqual(cursor.fetchall(), [("conn8",)])
        pool.release(conn4)
        pool.release(conn5)
        pool.release(conn6)
        pool.release(conn8)
        pool.close()

    def test_pool_release_with_rollback(self):
        table = "t_pool_release_rollback"
        setup_conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd)
        try:
            setup_cursor = setup_conn.cursor()
            setup_cursor.execute(f"drop table if exists {table}")
            setup_cursor.execute(f"create table {table}(id int)")
            setup_conn.commit()
        finally:
            setup_conn.close()

        pool = yaspy.SessionPool(
            dsn=self.getDsn(), user=self.user, password=self.passwd,
            close_with_rollback=True,
        )
        try:
            self.assertTrue(pool.close_with_rollback)
            conn = pool.acquire()
            self.assertTrue(conn.close_with_rollback)
            conn.cursor().execute(f"insert into {table} values(1)")
            pool.release(conn)

            check_conn = yaspy.connect(
                dsn=self.getDsn(), user=self.user, password=self.passwd
            )
            try:
                cursor = check_conn.cursor()
                cursor.execute(f"select count(*) from {table}")
                self.assertEqual(0, cursor.fetchone()[0])
            finally:
                check_conn.close()
        finally:
            pool.close()
            cleanup_conn = yaspy.connect(
                dsn=self.getDsn(), user=self.user, password=self.passwd
            )
            try:
                cleanup_conn.cursor().execute(f"drop table if exists {table}")
            finally:
                cleanup_conn.close()

    def test_multithread_conn_query(self):
        def query_worker(pool, i):
            with pool.acquire() as conn:
                with conn.cursor() as cursor:
                    cursor.execute(f"select * from t10 where id ={(i % 3) + 1}")
                    result = cursor.fetchall()
                    print(result)

        # prepare data
        cursor = self.connection.cursor()
        cursor.execute("drop table if exists t10")
        cursor.execute("create table t10(id int primary key, name varchar(256))")
        cursor.execute("insert into t10 values(?, ?)", (1, "name1"))
        cursor.execute("insert into t10 values(?, ?)", (2, "name2"))
        cursor.execute("insert into t10 values(?, ?)", (3, "name3"))
        cursor.execute("insert into t10 values(?, ?)", (4, "name4"))
        self.connection.commit()

        # start multithread query
        threads = []
        pool = yaspy.SessionPool(dsn=self.getDsn(), user=self.user, password=self.passwd)
        for i in range(4):
            t = threading.Thread(target=query_worker, args=(pool, i))
            threads.append(t)
            t.start()
        for t in threads:
            t.join()
        pool.close()

    # ---- CP-001/002/011 session-pool state machine (crash guards) ----
    def _run_pool_subprocess(self, code, timeout=30):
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
            self.fail("subprocess timed out (crash/dead-loop regression)")
        return r

    def test_cp001_release_after_close_no_crash(self):
        """CP-001: pool.close() then release() (or del conn) must not double-free."""
        code = (
            "p = yaspy.SessionPool(dsn=DSN, user=U, password=P, min=1, max=2, increment=0)\n"
            "c = p.acquire()\n"
            "p.close()\n"
            "try:\n"
            "    p.release(c)\n"
            "except yaspy.InterfaceError:\n"
            "    pass\n"
            "del c\n"
        )
        r = self._run_pool_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_cp002_query_after_close_no_crash(self):
        """CP-002: pool.close() then using a borrowed connection must not UAF."""
        code = (
            "p = yaspy.SessionPool(dsn=DSN, user=U, password=P, min=1, max=2, increment=0)\n"
            "c = p.acquire()\n"
            "p.close()\n"
            "try:\n"
            "    cur = c.cursor(); cur.execute('select 1 from dual'); cur.fetchone()\n"
            "except yaspy.InterfaceError:\n"
            "    pass\n"
        )
        r = self._run_pool_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_cp011_close_state_machine(self):
        """CP-011: after close, acquire() and a second close() must be rejected."""
        pool = yaspy.SessionPool(dsn=self.getDsn(), user=self.user, password=self.passwd)
        pool.close()
        self.assertRaises(yaspy.InterfaceError, pool.acquire)
        self.assertRaises(yaspy.InterfaceError, pool.close)


    def test_cp006_long_param_rejected(self):
        """CP-006: oversized dsn/user/password must be rejected (ProgrammingError)
        before creating the pool."""
        for field in ("dsn", "user", "password"):
            kw = dict(dsn=self.getDsn(), user=self.user, password=self.passwd)
            kw[field] = "x" * 40000
            with self.assertRaises(yaspy.ProgrammingError):
                yaspy.SessionPool(**kw)

    def test_cp009_reinit_rejected(self):
        """CP-009: repeated __init__ on a pool must raise InterfaceError."""
        pool = yaspy.SessionPool(dsn=self.getDsn(), user=self.user, password=self.passwd)
        try:
            with self.assertRaises(yaspy.InterfaceError):
                pool.__init__(dsn=self.getDsn(), user=self.user, password=self.passwd)
        finally:
            pool.close()

    def test_cp010_cross_pool_release_rejected(self):
        """CP-010: releasing a connection into a different pool must raise InterfaceError."""
        p1 = yaspy.SessionPool(dsn=self.getDsn(), user=self.user, password=self.passwd)
        p2 = yaspy.SessionPool(dsn=self.getDsn(), user=self.user, password=self.passwd)
        try:
            c = p1.acquire()
            try:
                with self.assertRaises(yaspy.InterfaceError):
                    p2.release(c)
            finally:
                p1.release(c)
        finally:
            p1.close(); p2.close()


    def test_cp008_pool_repr_no_leak(self):
        """CP-008: repeated repr(pool) must not accumulate Python heap blocks.

        Pre-fix every repr() leaked the format string and the packed tuple
        (measured +5000 blocks over 5000 calls, RSS +1.07 MB). Mirrors
        LEAK-002 for the connection repr.
        """
        pool = yaspy.SessionPool(dsn=self.getDsn(), user=self.user, password=self.passwd)
        try:
            gc.collect()
            before = sys.getallocatedblocks()
            for _ in range(20000):
                repr(pool)
            gc.collect()
            delta = sys.getallocatedblocks() - before
            self.assertLess(delta, 100, "repr(pool) leaked %d blocks" % delta)
        finally:
            pool.close()

    def test_infra001_pool_connection_cycle_collectable(self):
        """INFRA-001: dropping an acquired connection + its pool must let gc
        collect both despite the conn->pool/conns reference cycle."""
        import gc, weakref
        pool = yaspy.SessionPool(dsn=self.getDsn(), user=self.user, password=self.passwd)
        conn = pool.acquire()
        wp = weakref.ref(pool); wc = weakref.ref(conn)
        del conn, pool
        gc.collect()
        self.assertIsNone(wp(), "pool not collected (reference cycle)")
        self.assertIsNone(wc(), "connection not collected (reference cycle)")
        self.assertEqual(len(gc.garbage), 0, "obj leaked into gc.garbage")


if __name__ == "__main__":
    test_base.run_test_cases()
