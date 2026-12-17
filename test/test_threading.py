"""Thread-safety regression guards (GIL-001/002/003), run in subprocess + timeout
so a regressed dead-lock/segfault can never hang or kill the main pytest process."""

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
            self.fail("subprocess timed out (hang/crash regression)")
        return r

    def test_gil001_shared_cursor_no_crash(self):
        """GIL-001: sharing one cursor across threads must raise InterfaceError, not crash."""
        code = (
            "import threading\n"
            "c = yaspy.connect(dsn=DSN, user=U, password=P)\n"
            "cur = c.cursor()\n"
            "saw = []\n"
            "def worker():\n"
            "    for _ in range(3):\n"
            "        try: cur.execute('select 1 from dual')\n"
            "        except yaspy.InterfaceError: saw.append(1)\n"
            "t1 = threading.Thread(target=worker); t2 = threading.Thread(target=worker)\n"
            "t1.start(); t2.start(); t1.join(); t2.join()\n"
            "assert saw, 'shared cursor use was not rejected'\n"
            "c.close()\n"
        )
        r = self._run_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_gil002_two_cursors_no_hang(self):
        """GIL-002: two cursors on one connection must both complete (no hang)."""
        code = (
            "import threading, time\n"
            "c = yaspy.connect(dsn=DSN, user=U, password=P)\n"
            "c1, c2 = c.cursor(), c.cursor()\n"
            "def worker(cur):\n"
            "    for _ in range(50): cur.execute('select 1 from dual'); cur.fetchone()\n"
            "a = threading.Thread(target=worker, args=(c1,)); b = threading.Thread(target=worker, args=(c2,))\n"
            "a.start(); b.start(); a.join(timeout=15); b.join(timeout=15)\n"
            "assert not a.is_alive() and not b.is_alive(), 'hang detected'\n"
            "c.close()\n"
        )
        r = self._run_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_gil003_close_execute_no_crash(self):
        """GIL-003: close() racing execute() must not crash."""
        code = (
            "import threading\n"
            "for _ in range(20):\n"
            "    c = yaspy.connect(dsn=DSN, user=U, password=P)\n"
            "    cur = c.cursor()\n"
            "    def do_exec():\n"
            "        try:\n"
            "            for _ in range(20): cur.execute('select 1 from dual')\n"
            "        except Exception: pass\n"
            "    def do_close():\n"
            "        try: c.close()\n"
            "        except Exception: pass\n"
            "    x = threading.Thread(target=do_exec); y = threading.Thread(target=do_close)\n"
            "    x.start(); y.start(); x.join(timeout=5); y.join(timeout=5)\n"
        )
        r = self._run_subprocess(code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_gil004_cursor_close_vs_execute_no_crash(self):
        """GIL-004: closing a cursor while it is executing must not UAF; the fix
        makes close observe the busy cursor (InterfaceError) instead of racing."""
        code = (
            "import threading, time\n"
            "c = yaspy.connect(dsn=DSN, user=U, password=P)\n"
            "cur = c.cursor()\n"
            "saw_ie = []\n"
            "def do_exec():\n"
            "    try:\n"
            "        cur.execute('select count(*) from all_objects a, all_objects b, all_objects c')\n"
            "    except Exception: pass\n"
            "def do_close():\n"
            "    try: cur.close()\n"
            "    except yaspy.InterfaceError: saw_ie.append(1)\n"
            "x = threading.Thread(target=do_exec); y = threading.Thread(target=do_close)\n"
            "x.start(); time.sleep(0.02); y.start()\n"
            "x.join(timeout=20); y.join(timeout=20)\n"
            "assert saw_ie, 'close did not observe busy cursor'\n"
            "c.close()\n"
        )
        r = self._run_subprocess(code, timeout=40)
        self.assertEqual(r.returncode, 0, r.stderr)


if __name__ == "__main__":
    test_base.run_test_cases()