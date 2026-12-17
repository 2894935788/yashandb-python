
import os
import subprocess
import sys

import test_base
import yaspy

class TestCase(test_base.TestBaseCase):
    def _run_subprocess(self, code, timeout=30):
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        script = (
            "import sys\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "import yaspy\n"
            "exec(sys.argv[2])\n"
            "print('OK')\n"
        )
        try:
            r = subprocess.run(
                [sys.executable, "-c", script, root, code],
                timeout=timeout, capture_output=True, text=True, env=os.environ.copy(),
            )
        except subprocess.TimeoutExpired:
            self.fail("subprocess timed out (crash regression)")
        return r

    def test_error_code(self):
        cursor = self.connection.cursor()
        try:
            cursor.execute("drop table test_error_code")
        except Exception as e:
            error = str(e)
            expectMsg = "YAS-02012 table or view does not exist"
            self.assertTrue(expectMsg in error)

    def test_bind_error_code(self):
        cursor = self.connection.cursor()
        cursor.execute("drop table if exists test_bind_error")
        cursor.execute("create table test_bind_error(c1 int)")
        cursor.execute("insert into test_bind_error values(1)")
        try:
            cursor.execute("select * from test_bind_error where c1 = ?", ('abc', ))
        except Exception as e:
            error = str(e)
            expectMsg = "YAS-00008 type convert error : not a valid number"
            self.assertTrue(expectMsg in error)

    def test_oom001_timefromticks_bad_arg_no_crash(self):
        """OOM-001: TimeFromTicks with a bad argument must raise, not crash."""
        code = (
            "try: yaspy.TimeFromTicks('bad')\n"
            "except (TypeError, ValueError, OverflowError): pass\n"
            "assert yaspy.TimeFromTicks(0) is not None\n"
        )
        r = self._run_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_err001_str_error_none_no_crash(self):
        """ERR-001: str(_Error(None, ...)) must raise TypeError, not crash."""
        code = (
            "raised = False\n"
            "try: str(yaspy._Error(None, 123, 1, 1))\n"
            "except TypeError: raised = True\n"
            "assert raised, 'str(_Error(None,...)) did not raise TypeError'\n"
            "# int message path also raises TypeError (not crash)\n"
            "try: str(yaspy._Error(123, 123, 1, 1))\n"
            "except TypeError: pass\n"
        )
        r = self._run_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_err001_str_error_readable(self):
        """str(_Error(...)) with a real message must be readable."""
        e = yaspy._Error("hello", 123, 2, 3)
        self.assertIn("YAS-00123", str(e))
        self.assertIn("hello", str(e))

    def test_err002_large_line_column_no_crash(self):
        """ERR-002: str(_Error) with huge line/column must not overflow the stack."""
        code = (
            "s = str(yaspy._Error('m', 1, 2000000000, 2000000000))\n"
            "assert '2000000000' in s and 'YAS-00001' in s\n"
        )
        r = self._run_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)



if __name__ == "__main__":
    test_base.run_test_cases()
