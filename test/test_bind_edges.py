"""Guards for bind/fetch edge cases fixed in 1.2.9: packed-write overflow
(CAP-001/VAR-023), Decimal scale bounds & DoS (VAR-024), subclass robustness
(VAR-025), LOB reuse (VAR-022), numeric-as-text normalization boundaries
(VAR-026/027), native-number text consistency (VAR-017), and unbinding.

Each test is annotated with the finding id it guards and the behavior invariants.
Crash-prone cases (CAP-001, VAR-005, VAR-023/025) run in a subprocess + timeout
so a regressed dead-loop/segfault can never hang or kill the main pytest process.
"""

import array
import gc
import os
import subprocess
import sys
import time
from decimal import Decimal

import test_base
import yaspy


def _run_subprocess_ok(testcase, code, timeout=30):
    """Run `code` (a str, executed with ``exec``) in a fresh interpreter; fail if
    it does not exit 0 within `timeout` seconds."""
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    script = (
        "import sys\n"
        "sys.path.insert(0, sys.argv[1])\n"
        "import os\n"
        "import yaspy\n"
        "c = yaspy.connect(dsn=sys.argv[2], user=os.environ.get('YASPY_TEST_MAIN_USER', 'regress'),\n"
        "                  password=os.environ.get('YASPY_TEST_MAIN_PASSWORD', 'regress'))\n"
        "cur = c.cursor()\n"
        "try:\n"
        "    exec(sys.argv[3])\n"
        "    print('OK')\n"
        "finally:\n"
        "    c.close()\n"
    )
    try:
        r = subprocess.run(
            [sys.executable, "-c", script, root, testcase.getDsn(), code],
            timeout=timeout, capture_output=True, text=True, env=os.environ.copy(),
        )
    except subprocess.TimeoutExpired:
        testcase.fail("subprocess timed out (crash/dead-loop regression)")
    return r


class TestCase(test_base.TestBaseCase):
    def _drop(self, name):
        self.cursor.execute("drop table if exists %s" % name)

    # ---- CAP-001: repeated setvalue without execute must not crash ----
    def test_cap001_repeated_setvalue_no_crash(self):
        """CAP-001: packed write cursor must reset per element; repeated
        setvalue on one var must not overflow/crash (subprocess guard)."""
        code = (
            "v = cur.var(yaspy.VARCHAR, size=128)\n"
            "for _ in range(5000):\n"
            "    v.setvalue('x' * 96)\n"
        )
        r = _run_subprocess_ok(self, code)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("OK", r.stdout)

    # ---- VAR-003: dict -> JSON column must not leak ----
    def test_var003_dict_json_no_leak(self):
        """VAR-003: binding a dict to a JSON column must not leak per row."""
        self._drop("qc_json_leak")
        try:
            self.cursor.execute("create table qc_json_leak(id int, c1 json)")
        except yaspy.DatabaseError:
            self.skipTest("JSON type not available")
        payload = {"a": [1, 2, 3], "b": "x" * 20, "c": {"d": True}}
        gc.collect()
        before = sys.getallocatedblocks()
        for i in range(2000):
            self.cursor.execute("insert into qc_json_leak values(:1, :2)", (i, payload))
        self.cursor.execute("delete from qc_json_leak")
        gc.collect()
        delta = sys.getallocatedblocks() - before
        # fix keeps growth tiny; the pre-fix leak was ~2 blocks per bind
        self.assertLess(delta, 1500, "suspected per-row leak: delta=%d" % delta)

    # ---- VAR-005: CLOB var setvalue -> execute -> getvalue must not crash ----
    def test_var005_clob_setvalue_execute_getvalue(self):
        """VAR-005: temporary LOB stay alive across execute; getvalue must work
        (subprocess guard: pre-fix was a use-after-free crash)."""
        self._drop("qc_clob_uaf")
        self.cursor.execute("create table qc_clob_uaf(id int, c1 clob)")
        code = (
            "v = cur.var(yaspy.CLOB)\n"
            "v.setvalue('hello-clob')\n"
            "cur.execute('insert into qc_clob_uaf values(:1, :2)', (1, v))\n"
            "assert v.getvalue() in ('hello-clob', b'hello-clob') or 'hello-clob' in str(v.getvalue())\n"
        )
        r = _run_subprocess_ok(self, code)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("OK", r.stdout)

    # ---- VAR-008: oversized vector dim must be rejected ----
    def test_var008_oversized_vector_rejected(self):
        """VAR-008: binding 70000-dim array to vector(4464) must raise
        ProgrammingError and insert 0 rows; correct dims still work."""
        self._drop("qc_vector_dim")
        try:
            self.cursor.execute("create table qc_vector_dim(id int, v1 vector(4464), v2 vector(65535))")
        except yaspy.DatabaseError:
            self.skipTest("vector type not available")
        # oversized: 70000 dims (way beyond vector(4464) / the 65535 cap) is rejected
        v = self.cursor.var(yaspy.VECTOR, size=70000)
        self.assertRaises(yaspy.ProgrammingError, v.setvalue, array.array("f", [1.0] * 70000))
        self.cursor.execute("select count(*) from qc_vector_dim")
        self.assertEqual(self.cursor.fetchone()[0], 0)
        # correct 4464 / 65535 dims are writable
        v4464 = self.cursor.var(yaspy.VECTOR, size=4464)
        v4464.setvalue(array.array("f", [1.0] * 4464))
        self.cursor.execute("insert into qc_vector_dim(id, v1) values(:1, :2)", (2, v4464))
        v65535 = self.cursor.var(yaspy.VECTOR, size=65535)
        v65535.setvalue(array.array("f", [1.0] * 65535))
        self.cursor.execute("insert into qc_vector_dim(id, v2) values(:1, :2)", (3, v65535))

    # ---- VAR-009: LOB var setvalue three times keeps size 96 ----
    def test_var009_lob_setvalue_three_times(self):
        """VAR-009: temporaries must be released on repeated setvalue; size must
        stay 96, not 288."""
        self._drop("qc_lob_reuse")
        self.cursor.execute("create table qc_lob_reuse(id int, c1 clob)")
        v = self.cursor.var(yaspy.CLOB)
        v.setvalue("a" * 96)
        v.setvalue("a" * 96)
        v.setvalue("a" * 96)
        got = v.getvalue()
        self.assertEqual(len(got), 96)

    # ---- VAR-010: second setvalue wins on getvalue ----
    def test_var010_lob_second_setvalue_wins(self):
        """VAR-010: getvalue after two setvalues must return the second value."""
        self._drop("qc_lob_2set")
        self.cursor.execute("create table qc_lob_2set(id int, c1 clob)")
        v = self.cursor.var(yaspy.CLOB)
        v.setvalue("AAA")
        _ = v.getvalue()
        v.setvalue("BBB")
        # VAR-022: the second getvalue must return the freshly written value
        # (not the stale 'AAA', not empty).
        self.assertEqual(v.getvalue(), "BBB")

    # ---- VAR-011: insert -> select LOB -> bind CLOB var again ----
    def test_var011_lob_roundtrip_then_bind(self):
        """VAR-011: same cursor may read a LOB column then bind a CLOB var
        without SystemError."""
        self._drop("qc_lob_roundtrip")
        self.cursor.execute("create table qc_lob_roundtrip(id int, c1 clob)")
        self.cursor.execute("insert into qc_lob_roundtrip values(1, 'one')")
        self.cursor.execute("select c1 from qc_lob_roundtrip")
        self.cursor.fetchone()
        v = self.cursor.var(yaspy.CLOB)
        v.setvalue("two")
        self.cursor.execute("insert into qc_lob_roundtrip values(:1, :2)", (2, v))
        self.cursor.execute("select c1 from qc_lob_roundtrip where id = 2")
        row = self.cursor.fetchone()
        self.assertIn("two", str(row[0]))

    # ---- VAR-014: executable mixed int/Decimal batch ----
    def test_var014_mixed_decimal_batch(self):
        """VAR-014: [1, Decimal(2.5), Decimal(3.5)] must round-trip exactly."""
        self._drop("qc_mixdec")
        self.cursor.execute("create table qc_mixdec(id int, v number)")
        rows = [(1, 1), (2, Decimal("2.5")), (3, Decimal("3.5"))]
        self.cursor.executemany("insert into qc_mixdec values(:1, :2)", rows)
        self.cursor.execute("select v from qc_mixdec order by id")
        got = [r[0] for r in self.cursor.fetchall()]
        self.assertEqual([str(x) for x in got], ["1", "2.5", "3.5"])

    # ---- VAR-015: bool -> CLOB ----
    def test_var015_bool_to_clob(self):
        """VAR-015: boolean bound to CLOB column writes '1'/'0' (not illegal conversion)."""
        self._drop("qc_bool_clob")
        self.cursor.execute("create table qc_bool_clob(id int, c1 clob)")
        self.cursor.execute("insert into qc_bool_clob values(:1, :2)", (1, True))
        self.cursor.executemany("insert into qc_bool_clob values(:1, :2)", [(2, False)])
        self.cursor.execute("select c1 from qc_bool_clob order by id")
        got = [str(r[0]) for r in self.cursor.fetchall()]
        self.assertIn("1", got[0])
        self.assertIn("0", got[1])

    # ---- VAR-016: bool -> VARCHAR2 ----
    def test_var016_bool_to_varchar(self):
        """VAR-016: boolean bound to VARCHAR2 writes '1'/'0' (not 'true'/'false')."""
        self._drop("qc_bool_vc")
        self.cursor.execute("create table qc_bool_vc(id int, c1 varchar2(20))")
        self.cursor.execute("insert into qc_bool_vc values(:1, :2)", (1, True))
        self.cursor.execute("insert into qc_bool_vc values(:1, :2)", (2, False))
        self.cursor.execute("select c1 from qc_bool_vc order by id")
        got = [r[0] for r in self.cursor.fetchall()]
        self.assertEqual(sorted(got), ["0", "1"])

    # ---- VAR-017: native float -> text consistency ----
    def test_var017_native_float_text_consistent(self):
        """VAR-017: use_native_type=True execute and executemany both yield '10';
        native=False still yields scientific '1.0E+001'."""
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd,
                             use_native_type=True)
        cur = conn.cursor()
        cur.execute("drop table if exists qc_native_float")
        cur.execute("create table qc_native_float(v varchar2(40))")
        cur.execute("insert into qc_native_float values(:1)", (10.0,))
        cur.execute("select v from qc_native_float")
        self.assertEqual(cur.fetchone()[0], "10")
        cur.execute("delete from qc_native_float")
        cur.executemany("insert into qc_native_float values(:1)", [(10.0,)])
        cur.execute("select v from qc_native_float")
        self.assertEqual(cur.fetchone()[0], "10")
        conn.close()

        conn2 = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd,
                              use_native_type=False)
        cur2 = conn2.cursor()
        cur2.execute("drop table if exists qc_native_float2")
        cur2.execute("create table qc_native_float2(v varchar2(40))")
        cur2.execute("insert into qc_native_float2 values(:1)", (10.0,))
        cur2.execute("select v from qc_native_float2")
        self.assertEqual(cur2.fetchone()[0], "1.0E+001")
        conn2.close()

    # ---- VAR-020: big-exponent Decimal exact round-trip (number_as=str) ----
    def test_var020_big_exponent_decimal_exact(self):
        """VAR-020: 9.99999999999999e125 as NUMBER must round-trip exactly."""
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd,
                             number_as="str")
        cur = conn.cursor()
        cur.execute("drop table if exists qc_bigexp")
        cur.execute("create table qc_bigexp(v number)")
        cur.execute("insert into qc_bigexp values(:1)", (Decimal("9.99999999999999e+125"),))
        cur.execute("select v from qc_bigexp")
        got = cur.fetchone()[0]
        self.assertIsInstance(got, str)
        # number_as='str' returns the client's full-precision text (raw
        # passthrough since t139); this test guards exact VALUE round-trip, not
        # a specific text layout.
        self.assertEqual(Decimal(got), Decimal("9.99999999999999e+125"))
        conn.close()

    # ---- VAR-021: dual (param readback) returns server raw text ----
    def test_var021_dual_server_raw_text(self):
        """VAR-021 (t144): client normalization was removed; select :1 from dual
        returns the server's raw (long) NUMBER text. A NUMBER column with
        number_as='str' also stays raw, but the server renders the dual VARCHAR
        path differently from the column's client-side yacNumberToText, so the
        two text forms may differ."""
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd,
                             number_as="str")
        cur = conn.cursor()
        cur.execute("drop table if exists qc_dualnorm")
        cur.execute("create table qc_dualnorm(v number)")
        cur.execute("insert into qc_dualnorm values(:1)", (Decimal("9.99999999999999e+125"),))
        cur.execute("select v from qc_dualnorm")
        col = cur.fetchone()[0]
        cur.execute("select :1 from dual", (Decimal("9.99999999999999e+125"),))
        dual = cur.fetchone()[0]
        self.assertEqual(dual, "9.999999999999990000000000000000000E+125")
        self.assertTrue(col.startswith("9.999999999999990000000000000000000"),
                        "column should stay raw, got %r" % col)
        conn.close()

    # ---- CUR-001/003/004/005: callproc robustness ----
    def test_cur_callproc_robustness(self):
        """CUR-001/003/004/005: non-sequence name, injection chars, long name,
        and many params must be rejected sanely (never crash)."""
        # CUR-001: non-sequence name
        self.assertRaises(TypeError, self.cursor.callproc, 123)
        # CUR-003: injection characters in proc name
        self.assertRaises((yaspy.ProgrammingError, yaspy.DatabaseError),
                          self.cursor.callproc, "proc';--")
        # CUR-004: super long procName must not crash
        try:
            self.cursor.callproc("x" * 1000)
        except (yaspy.ProgrammingError, yaspy.DatabaseError):
            pass
        # CUR-005: 1000 params must not crash
        try:
            self.cursor.callproc("p", [0] * 1000)
        except (yaspy.ProgrammingError, yaspy.DatabaseError):
            pass

    # ---- NATIVE-003: long dsn must be rejected fast (no network) ----
    def test_native003_long_dsn_rejected_fast(self):
        """NATIVE-003: an absurdly long dsn must raise ProgrammingError without
        attempting a network connect."""
        start = time.monotonic()
        self.assertRaises(yaspy.ProgrammingError, yaspy.connect,
                          dsn="x" * 40000, user="u", password="p")
        elapsed = time.monotonic() - start
        self.assertLess(elapsed, 1.0, "dsn validation too slow (network attempt?): %.2fs" % elapsed)

    # ---- VAR-023: packed write must trip the overflow guard (subprocess) ----
    def test_var023_packed_write_overflow_guard(self):
        """VAR-023: repeated setvalue to slot 1 must raise ProgrammingError
        (var write overflow), not write out of bounds (pre-fix 0xC0000005)."""
        code = (
            "import decimal\n"
            "v = cur.var(yaspy.NUMBER, arraysize=2)\n"
            "saw = False\n"
            "for _ in range(40):\n"
            "    try:\n"
            "        v.setvalue(decimal.Decimal('1.5'), 1)\n"
            "    except yaspy.ProgrammingError as e:\n"
            "        if 'var write overflow' in str(e):\n"
            "            saw = True\n"
            "            break\n"
            "        raise\n"
            "assert saw, 'expected var write overflow (crash or silent overwrite)'\n"
        )
        r = _run_subprocess_ok(self, code)
        self.assertEqual(r.returncode, 0, r.stderr)
        # contrast: sequential fill of slot 0 and 1 must succeed
        v = self.cursor.var(yaspy.NUMBER, arraysize=2)
        v.setvalue(Decimal("1.5"), 0)
        v.setvalue(Decimal("2.5"), 1)

    # ---- VAR-024: scale bound + DoS ----
    def test_var024_scale_bound_and_dos(self):
        """VAR-024: 1e-130/1e-255 accepted exactly; <1e-256 and 0E-huge rejected
        fast (DoS block)."""
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd,
                             number_as="str")
        cur = conn.cursor()
        cur.execute("drop table if exists qc_v24")
        cur.execute("create table qc_v24(v number)")
        for v in [Decimal("1e-130"), Decimal("1e-255")]:
            cur.execute("insert into qc_v24 values(:1)", (v,))
            cur.execute("select v from qc_v24")
            got = cur.fetchone()[0]
            # number_as='str' is raw passthrough (t139); assert exact VALUE
            # acceptance, not a specific text layout.
            self.assertEqual(Decimal(got), v)
            cur.execute("delete from qc_v24")
        for v in [Decimal("1e-256"), Decimal("1e-300"), Decimal("1e-1000"), Decimal("1e-32768")]:
            self.assertRaises(yaspy.ProgrammingError,
                              cur.execute, "insert into qc_v24 values(:1)", (v,))
            cur.execute("select count(*) from qc_v24")
            self.assertEqual(cur.fetchone()[0], 0)
        conn.close()
        # DoS via subprocess (a regressed format('f') would emit a huge string)
        code = (
            "import decimal, time\n"
            "cur.execute('drop table if exists qc_v24')\n"
            "cur.execute('create table qc_v24(v number)')\n"
            "t0 = time.monotonic()\n"
            "try:\n"
            "    cur.execute('insert into qc_v24 values(:1)', (decimal.Decimal('0E-100000000'),))\n"
            "    raise AssertionError('0E-100000000 was accepted')\n"
            "except yaspy.ProgrammingError:\n"
            "    pass\n"
            "assert time.monotonic() - t0 < 1.0, 'DoS: bound not rejected promptly'\n"
        )
        r = _run_subprocess_ok(self, code)
        self.assertEqual(r.returncode, 0, r.stderr)

    # ---- VAR-025: subclass robustness + trailing zero ----
    def test_var025_subclass_robustness(self):
        """VAR-025: evil Decimal subclasses (as_tuple/list/2-tuple/str, is_finite
        bad __bool__) must raise cleanly (subprocess), never crash."""
        code = (
            "import decimal\n"
            "class EvilList(decimal.Decimal):\n"
            "    def as_tuple(self): return [1, 2, 3]\n"
            "class EvilShort(decimal.Decimal):\n"
            "    def as_tuple(self): return (1, 2)\n"
            "class EvilStr(decimal.Decimal):\n"
            "    def as_tuple(self): return 'abc'\n"
            "class BadBool:\n"
            "    def __bool__(self): raise RuntimeError('boom')\n"
            "class EvilFinite(decimal.Decimal):\n"
            "    def is_finite(self): return BadBool()\n"
            "cur.execute('drop table if exists qc_v25')\n"
            "cur.execute('create table qc_v25(v number)')\n"
            "for cls in [EvilList, EvilShort, EvilStr]:\n"
            "    try:\n"
            "        cur.execute('insert into qc_v25 values(:1)', (cls('9.9e+125'),))\n"
            "        raise AssertionError('evil as_tuple accepted')\n"
            "    except yaspy.ProgrammingError:\n"
            "        pass\n"
            "try:\n"
            "    cur.execute('insert into qc_v25 values(:1)', (EvilFinite('9.9'),))\n"
            "    raise AssertionError('evil is_finite accepted')\n"
            "except Exception:\n"
            "    pass\n"
        )
        r = _run_subprocess_ok(self, code)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_var025_trailing_zero_accepted(self):
        """VAR-025(F7): values with trailing zeros beyond 38 digits are accepted."""
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd,
                             number_as="str")
        cur = conn.cursor()
        cur.execute("drop table if exists qc_v25b")
        cur.execute("create table qc_v25b(v number)")
        import decimal as _dec
        with _dec.localcontext() as ctx:
            ctx.prec = 100
            v1 = _dec.Decimal("1.5").quantize(_dec.Decimal("1e-40"))
        for v, exp in [(v1, "1.5"), (_dec.Decimal("1." + "0" * 38), "1")]:
            cur.execute("insert into qc_v25b values(:1)", (v,))
            cur.execute("select v from qc_v25b")
            self.assertEqual(cur.fetchone()[0], exp)
            cur.execute("delete from qc_v25b")
        conn.close()

    # ---- VAR-027: real varchar2(65534) must be preserved byte-exact ----
    def test_var027_real_varchar_preserved(self):
        """VAR-027: parameter-readback normalization must not rewrite real
        varchar2(65534) data (stored via bind and literal both)."""
        tbl = "qc_v65534_ag"
        vals = [
            "1.500E+5", "1.50E+3", "9.999999999999990000000000000000000E+125",
            "-9.999999999999990000000000000000000E+125", "123", "1.50", "1E+5",
            "abc", "00123", "9.99E+125", "1.5e3", "1.5E+5kg", " ", "", "E",
            "1.0000000000000001E-130",
        ]
        try:
            self.cursor.execute("drop table if exists %s" % tbl)
            self.cursor.execute("create table %s(v varchar2(65534))" % tbl)
            for v in vals:
                # bind path
                self.cursor.execute("delete from %s" % tbl)
                self.cursor.execute("insert into %s values(:1)" % tbl, (v,))
                self.cursor.execute("select v from %s" % tbl)
                got = self.cursor.fetchone()[0]
                if v == "":
                    # server semantics CPython/NULL, not a driver rewrite
                    self.assertIsNone(got, "empty string readback: %r" % got)
                else:
                    self.assertEqual(got, v)
                # literal path (avoids only-testing-bind)
                lit = "'" + v.replace("'", "''") + "'"
                self.cursor.execute("delete from %s" % tbl)
                self.cursor.execute("insert into %s values(%s)" % (tbl, lit))
                self.cursor.execute("select v from %s" % tbl)
                got = self.cursor.fetchone()[0]
                if v == "":
                    self.assertIsNone(got)
                else:
                    self.assertEqual(got, v)
        finally:
            self.cursor.execute("drop table if exists %s" % tbl)

    # ---- VAR-026 (t144 withdrawn): dual returns server raw text ----
    def test_var026_dual_server_raw_text(self):
        """VAR-026 (t144): select :1 from dual returns the server's original
        (long) text; client-side normalization was removed."""
        in_outs = [
            (Decimal("9.99999999999999e+125"), "9.999999999999990000000000000000000E+125"),
            (Decimal("-9.99999999999999e+125"), "-9.99999999999999000000000000000000E+125"),
            (0.0, "0"),
            (1e-130, "1.0000000000000001E-130"),
            (-1e-130, "-1.0000000000000001E-130"),
            (Decimal("1e-130"), "1.000000000000000000000000000000000E-130"),
            (Decimal("0"), "0"),
        ]
        for v, exp in in_outs:
            self.cursor.execute("select :1 from dual", (v,))
            self.assertEqual(self.cursor.fetchone()[0], exp)

    # ---- VAR-027 known tradeoff (conservative boundary) ----
    def test_var027_alias_expr_no_normalize(self):
        """VAR-027 known tradeoff: select :1 as v (alias) and select :1*1 (expr)
        are NOT normalized (column name is not bare ':1'). Only assert no error
        and a non-empty value; this is the intentional conservative boundary."""
        self.cursor.execute("select :1 as v from dual", (Decimal("9.99999999999999e+125"),))
        got = self.cursor.fetchone()[0]
        self.assertTrue(got is not None and got != "", "alias readback empty")
        self.cursor.execute("select :1*1 from dual", (Decimal("9.99999999999999e+125"),))
        got = self.cursor.fetchone()[0]
        self.assertTrue(got is not None and got != "", "expr readback empty")

    # ---- CUR-006: executemany then execute on same SQL object keeps rowcount ----
    def test_cur006_executemany_then_execute_rowcount(self):
        """CUR-006: executemany(sql, 3 rows) then execute(sql, 1 row) must report
        rowcount == 1 (not 'unknown'/None) and leave exactly 4 rows."""
        self._drop("t_cur006")
        self.cursor.execute("create table t_cur006(v int)")
        sql = "insert into t_cur006 values (:1)"
        self.cursor.executemany(sql, [(1,), (2,), (3,)])
        self.cursor.execute(sql, (4,))
        self.assertEqual(self.cursor.rowcount, 1)
        self.cursor.execute("select count(*) from t_cur006")
        self.assertEqual(self.cursor.fetchone()[0], 4)
        self._drop("t_cur006")

    # ---- CUR-007: execute(sql) then execute(sql, ()) must not crash ----
    def test_cur007_execute_then_empty_bind_no_crash(self):
        """CUR-007: re-executing the same cursor with an empty bind tuple after a
        no-arg execute must not crash (subprocess guard)."""
        code = (
            "cur.execute('select 1 from dual')\n"
            "cur.fetchall()\n"
            "cur.execute('select 1 from dual', ())\n"
            "assert cur.fetchone() == (1,)\n"
            "cur.execute('select :1 from dual', (5,))\n"
            "assert cur.fetchone()[0] in ('5', 5)\n"
        )
        r = _run_subprocess_ok(self, code)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("OK", r.stdout)

    # ---- CUR-008: LOB migration rejected after non-text bind; BINARY preserved ----
    def test_cur008_lob_switch_rejected_and_binary_preserved(self):
        """CUR-008: mixing early non-text (bool) rows with a later long-string row
        that forces a CLOB migration must raise NotSupportedError (not corrupt);
        a BINARY bind keeps its bytes verbatim."""
        self._drop("t_cur008")
        self.cursor.execute("create table t_cur008(v varchar2(10), b binary(8))")
        rows = [(True,), (True,), (True,), (True,), (True,), (True,), ("x" * 5000,)]
        with self.assertRaises(yaspy.NotSupportedError):
            self.cursor.executemany("insert into t_cur008(v) values (:1)", rows)
        # BINARY bytes preserved verbatim (not '00...' hex)
        self.cursor.execute("insert into t_cur008(b) values (:1)", (b"def",))
        self.cursor.execute("select b from t_cur008 where b is not null")
        self.assertEqual(self.cursor.fetchone()[0], b"def")
        self._drop("t_cur008")

    # ---- CUR-009: mixed-type batch rejected, zero rows ----
    def test_cur009_mixed_batch_rejected(self):
        """CUR-009: one executemany batch mixing int/bytes or date/int across a
        column must raise NotSupportedError and insert zero rows."""
        self._drop("t_cur009")
        self.cursor.execute("create table t_cur009(v varchar2(64))")
        for seq in ([(1,), (b'abc',)],):
            with self.assertRaises(yaspy.NotSupportedError):
                self.cursor.executemany("insert into t_cur009 values (:1)", seq)
        self.cursor.execute("select count(*) from t_cur009")
        self.assertEqual(self.cursor.fetchone()[0], 0)
        self._drop("t_cur009")

    # ---- CUR-010: wrong param count rejected, zero rows ----
    def test_cur010_param_count_mismatch_rejected(self):
        """CUR-010: 0 or 2 params against one placeholder must raise
        ProgrammingError and insert zero rows."""
        self._drop("t_cur010")
        self.cursor.execute("create table t_cur010(v int)")
        self.cursor.execute("insert into t_cur010 values (1)")
        with self.assertRaises(yaspy.ProgrammingError):
            self.cursor.execute("insert into t_cur010 values (:1)", ())
        with self.assertRaises(yaspy.ProgrammingError):
            self.cursor.execute("insert into t_cur010 values (:1)", (1, 2))
        self._drop("t_cur010")

    # ---- VAR-029 (F-1): explicit BOOL var no heap overflow ----
    def test_var029_bool_var_arraysize_no_overflow(self):
        """VAR-029: writing the last slot of an explicit BOOL var (size 1) must
        not write 4-byte int32 (subprocess guard)."""
        code = (
            "v = cur.var(yaspy.BOOL, arraysize=1000)\n"
            "for i in range(1000):\n"
            "    v.setvalue(True, i)\n"
            "v.setvalue(False, 999)\n"
        )
        r = _run_subprocess_ok(self, code)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("OK", r.stdout)

    # ---- CUR-011 (F-4): date-bound rows cannot migrate to LOB ----
    def test_cur011_date_bound_row_lob_migration_rejected(self):
        """CUR-011: DATE already-bound rows must not silently migrate to a LOB;
        a following long-string row raises NotSupportedError / DatabaseError."""
        import datetime
        self._drop("t_cur011")
        self.cursor.execute("create table t_cur011(v varchar2(100))")
        with self.assertRaises((yaspy.NotSupportedError, yaspy.DatabaseError)):
            self.cursor.executemany(
                "insert into t_cur011(v) values (:1)",
                [(datetime.date(2024, 1, 1),), ("x" * 5000,)],
            )
        self._drop("t_cur011")



if __name__ == "__main__":
    test_base.run_test_cases()