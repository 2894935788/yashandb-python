import os
import subprocess
import sys

import test_base


class TestCase(test_base.TestBaseCase):
    """Batch-execution edge-case guards (VAR-018 empty no-op / VAR-019 close
    rowcount / picture dead-loop boundary), from the 1.2.9 hardening pass."""

    def _drop(self, name):
        self.cursor.execute("drop table if exists %s" % name)

    def test_r5_1_executemany_empty_batch_is_noop(self):
        """VAR-018: executemany(sql, []) must be a legal no-op (rowcount 0)."""
        self._drop("t_r5_1")
        self.cursor.execute("create table t_r5_1(v number)")
        self.cursor.execute("delete from t_r5_1")

        self.cursor.executemany("insert into t_r5_1 values(:1)", [])
        self.assertEqual(self.cursor.rowcount, 0)

        self.cursor.execute("select count(*) from t_r5_1")
        self.assertEqual(self.cursor.fetchone()[0], 0)
        self._drop("t_r5_1")

    def test_r5_2_rowcount_minus_one_after_close(self):
        """VAR-019: rowcount must be -1 after close (DB-API sentinel)."""
        self._drop("t_r5_2")
        self.cursor.execute("create table t_r5_2(id int)")
        self.cursor.execute("insert into t_r5_2 values(1)")
        # close 前正常 rowcount（非 -1）
        self.assertGreaterEqual(self.cursor.rowcount, 0)

        self.cursor.close()
        self.assertEqual(self.cursor.rowcount, -1)
        # 注：cursor 已 close，不再用 self.cursor 清理表；临时表由下次运行覆盖

    def test_r5_3_decimal_boundary_does_not_hang(self):
        """picture >= 256 dead-loop regression guard: subprocess + timeout."""
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        script = (
            "import sys\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "import decimal, os\n"
            "import yaspy\n"
            "D = decimal.Decimal\n"
            "c = yaspy.connect(dsn=sys.argv[2],\n"
            "                  user=os.environ.get('YASPY_TEST_MAIN_USER', 'regress'),\n"
            "                  password=os.environ.get('YASPY_TEST_MAIN_PASSWORD', 'regress'))\n"
            "cur = c.cursor()\n"
            "cur.execute('drop table if exists t_r5_3')\n"
            "cur.execute('create table t_r5_3(v number)')\n"
            "for v in [D('1.5'), D('9.99999999999999e+125'), D('0.12345678901234567890123456789')]:\n"
            "    cur.execute('insert into t_r5_3 values(:1)', (v,))\n"
            "c.commit()\n"
            "c.close()\n"
            "print('OK')\n"
        )
        try:
            r = subprocess.run(
                [sys.executable, "-c", script, root, self.getDsn()],
                timeout=10, capture_output=True, text=True, env=os.environ.copy(),
            )
        except subprocess.TimeoutExpired:
            self.fail("Decimal boundary bind hung (picture >= 256 dead-loop regression)")

        self.assertEqual(r.returncode, 0, "subprocess failed: %s" % r.stderr)
        self.assertIn("OK", r.stdout)


if __name__ == "__main__":
    test_base.run_test_cases()