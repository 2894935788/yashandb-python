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

    def test_exception_on_close(self):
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
  
if __name__ == '__main__':
    test_base.run_test_cases()
