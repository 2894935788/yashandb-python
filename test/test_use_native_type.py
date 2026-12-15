"""use_native_type 批量数值绑定开关的数据库回归测试。"""

from decimal import Decimal
import math
import sys
import unittest

import test_base
import yaspy


class TestCase(test_base.TestBaseCase):
    need_connection = False

    def _connect(self, **options):
        return yaspy.connect(
            dsn=self.getDsn(), user=self.user, password=self.passwd, **options
        )

    def _roundtrip(self, rows, **options):
        table = "t_use_native_type"
        with self._connect(**options) as conn:
            cursor = conn.cursor()
            cursor.execute(f"drop table if exists {table}")
            try:
                cursor.execute(f"create table {table}(id int, v varchar(80), n number)")
                cursor.executemany(f"insert into {table} values(?,?,?)", rows)
                cursor.execute(f"select * from {table} order by id")
                return cursor.fetchall()
            finally:
                cursor.execute(f"drop table if exists {table}")

    def test_default_and_false_keep_native_bind_types(self):
        rows = [(1, 10.0, 10.0), (2, 20.0, 20.0)]
        default = self._roundtrip(rows)
        disabled = self._roundtrip(rows, use_native_type=False)
        self.assertEqual(default, disabled)
        self.assertIn("E", default[0][1].upper())
        with self._connect() as conn:
            self.assertIs(conn.use_native_type, False)

    def test_false_mixed_numeric_batch_keeps_double_varchar_conversion(self):
        values = [10.0, 20, 30.0, 19000101]
        rows = [(i, value, value) for i, value in enumerate(values, 1)]
        got = self._roundtrip(rows, use_native_type=False)
        self.assertEqual(
            [(i, Decimal(str(value))) for i, value in enumerate(values, 1)],
            [(row[0], row[2]) for row in got],
        )
        for row, value in zip(got, values):
            with self.subTest(value=value):
                self.assertIn("E", row[1].upper())
                self.assertEqual(Decimal(str(value)), Decimal(row[1]))

    def test_true_maps_int_and_float_in_both_orders(self):
        for values in ([10, 20.5, -30], [10.5, 20, -30.25]):
            with self.subTest(values=values):
                rows = [(i, value, value) for i, value in enumerate(values, 1)]
                got = self._roundtrip(rows, use_native_type=True)
                self.assertEqual(
                    [(i, Decimal(str(value))) for i, value in enumerate(values, 1)],
                    [(row[0], row[2]) for row in got],
                )
                for row, value in zip(got, values):
                    self.assertNotIn("E", row[1].upper())
                    self.assertEqual(Decimal(str(value)), Decimal(row[1]))

    def test_single_row_batch_and_null_first(self):
        for rows in ([(1, 10.0, 10.0)], [(1, None, None), (2, 20.5, 20.5)],
                     [(1, 10, 10), (2, None, None), (3, 30.5, 30.5)]):
            with self.subTest(rows=rows):
                got = self._roundtrip(rows, use_native_type=True)
                self.assertEqual(len(rows), len(got))
                for source, result in zip(rows, got):
                    if source[1] is None:
                        self.assertEqual(source, result)
                    else:
                        self.assertNotIn("E", result[1].upper())
                        self.assertEqual(Decimal(str(source[1])), Decimal(result[1]))

    def test_integer_precision_and_numeric_target_types(self):
        values = [2 ** 53 + 1, 2 ** 63 - 1, 2 ** 70]
        rows = [(i, value, value) for i, value in enumerate(values, 1)]
        self.assertEqual(
            [(i, str(value), Decimal(value)) for i, value in enumerate(values, 1)],
            self._roundtrip(rows, use_native_type=True),
        )
        with self._connect(use_native_type=True) as conn:
            cursor = conn.cursor()
            table = "t_native_type_targets"
            cursor.execute(f"drop table if exists {table}")
            try:
                cursor.execute(
                    f"create table {table}(id int, a tinyint, b smallint, "
                    "c integer, d bigint, e float, f double)"
                )
                data = [(1, -10, -10, -10, -10, -10.5, -10.5),
                        (2, 20, 20, 20, 20, 20, 20)]
                cursor.executemany(f"insert into {table} values(?,?,?,?,?,?,?)", data)
                cursor.execute(f"select * from {table} order by id")
                self.assertEqual(data, cursor.fetchall())
            finally:
                cursor.execute(f"drop table if exists {table}")

    def test_explicit_numeric_input_vars(self):
        with self._connect(use_native_type=True) as conn:
            cursor = conn.cursor()
            table = "t_native_type_vars"
            cursor.execute(f"drop table if exists {table}")
            try:
                cursor.execute(f"create table {table}(id int, v varchar(80))")
                sql = f"insert into {table} values(?,?)"
                for typ in (yaspy.BYTE, yaspy.SHORT, yaspy.INTEGER,
                            yaspy.BIGINT, yaspy.FLOAT, yaspy.DOUBLE):
                    with self.subTest(typ=typ):
                        cursor.execute(f"delete from {table}")
                        var = cursor.var(typ, arraysize=3)
                        for i, value in enumerate((-10, 20, 30)):
                            var.setvalue(value, i)
                        cursor.executemany(sql, [(1, var), (2, var), (3, var)])
                        cursor.execute(f"select * from {table} order by id")
                        self.assertEqual([(1, "-10"), (2, "20"), (3, "30")], cursor.fetchall())
            finally:
                cursor.execute(f"drop table if exists {table}")

    def _explicit_varchar_roundtrip(self, cursor, table, typ, values):
        cursor.execute(f"delete from {table}")
        var = cursor.var(typ, arraysize=len(values))
        for pos, value in enumerate(values):
            var.setvalue(value, pos)
        cursor.executemany(
            f"insert into {table} values(?,?)",
            [(pos, var) for pos in range(len(values))],
        )
        cursor.execute(f"select v from {table} order by id")
        return [row[0] for row in cursor.fetchall()]

    def test_signed_integer_var_boundaries_into_varchar(self):
        cases = [
            ("TINYINT", yaspy.BYTE, -(2 ** 7), 2 ** 7 - 1),
            ("SMALLINT", yaspy.SHORT, -(2 ** 15), 2 ** 15 - 1),
            ("INTEGER", yaspy.INTEGER, -(2 ** 31), 2 ** 31 - 1),
            ("BIGINT", yaspy.BIGINT, -(2 ** 63), 2 ** 63 - 1),
        ]
        with self._connect(use_native_type=True) as conn:
            cursor = conn.cursor()
            table = "t_native_signed_boundaries"
            cursor.execute(f"drop table if exists {table}")
            try:
                cursor.execute(f"create table {table}(id int, v varchar(100))")
                for name, typ, minimum, maximum in cases:
                    with self.subTest(type=name):
                        values = [minimum, -1, 0, 1, maximum]
                        got = self._explicit_varchar_roundtrip(
                            cursor, table, typ, values
                        )
                        self.assertEqual([str(value) for value in values], got)
            finally:
                cursor.execute(f"drop table if exists {table}")

    def test_numeric_var_default_and_false_into_varchar(self):
        # 逐个单行批次对比默认值和 False，不依赖窄整数的旧数组布局。
        cases = [
            ("TINYINT", yaspy.BYTE, [-128, 0, 127]),
            ("SMALLINT", yaspy.SHORT, [-32768, 0, 32767]),
            ("INTEGER", yaspy.INTEGER, [-(2 ** 31), 0, 2 ** 31 - 1]),
            ("BIGINT", yaspy.BIGINT, [-(2 ** 63), 0, 2 ** 63 - 1]),
            ("FLOAT", yaspy.FLOAT, [-10.5, 0.0, 20.25]),
            ("DOUBLE", yaspy.DOUBLE, [-10.5, 0.0, 20.25]),
        ]
        results = []
        for options in ({}, {"use_native_type": False}):
            with self._connect(**options) as conn:
                cursor = conn.cursor()
                table = "t_native_disabled_types"
                cursor.execute(f"drop table if exists {table}")
                try:
                    cursor.execute(f"create table {table}(id int, v varchar(100))")
                    texts = []
                    for name, typ, values in cases:
                        for value in values:
                            with self.subTest(options=options, type=name, value=value):
                                text, = self._explicit_varchar_roundtrip(
                                    cursor, table, typ, [value]
                                )
                                self.assertEqual(Decimal(str(value)), Decimal(text))
                                if name in ("FLOAT", "DOUBLE") and value != 0:
                                    self.assertIn("E", text.upper())
                                else:
                                    self.assertEqual(str(int(value)), text)
                                texts.append(text)
                    results.append(texts)
                finally:
                    cursor.execute(f"drop table if exists {table}")
        self.assertEqual(results[0], results[1])

    def test_float_var_fractions_and_boundaries_into_varchar(self):
        cases = [
            ("FLOAT", yaspy.FLOAT, [-10.5, 0.0, 20.25, 0.1,
                                    -3.4028234663852886e38, 3.4028234663852886e38,
                                    1.1754943508222875e-38, 1.401298464324817e-45],
             1e-6),
            # NUMBER 无法容纳 DOUBLE 的全部指数范围；这里验证可容纳的值。
            ("DOUBLE", yaspy.DOUBLE, [-10.5, 0.0, 20.25, 0.1,
                                      -(2 ** 53), 2 ** 53, -1e100, 1e100, 1e-100],
             1e-14),
        ]
        with self._connect(use_native_type=True) as conn:
            cursor = conn.cursor()
            table = "t_native_float_boundaries"
            cursor.execute(f"drop table if exists {table}")
            try:
                cursor.execute(f"create table {table}(id int, v varchar(200))")
                for name, typ, values, tolerance in cases:
                    got = self._explicit_varchar_roundtrip(cursor, table, typ, values)
                    self.assertEqual(len(values), len(got))
                    for value, text in zip(values, got):
                        with self.subTest(type=name, value=value):
                            self.assertTrue(
                                math.isclose(value, float(Decimal(text)), rel_tol=tolerance),
                                (value, text),
                            )
                    # 普通小数必须为普通文本；极大/极小 NUMBER 可按数据库格式输出。
                    self.assertEqual(["-10.5", "0", "20.25"], got[:3])
                    self.assertNotIn("E", got[3].upper())
            finally:
                cursor.execute(f"drop table if exists {table}")

    def test_unsigned_value_ranges_via_python_int(self):
        # Python API 尚未公开无符号 Var。这是数值范围覆盖，不是无符号绑定类型覆盖。
        for bits in (8, 16, 32, 64):
            with self.subTest(unsigned_bits=bits):
                values = [0, 2 ** (bits - 1), 2 ** bits - 1]
                rows = [(pos, value, value) for pos, value in enumerate(values, 1)]
                got = self._roundtrip(rows, use_native_type=True)
                self.assertEqual(
                    [(pos, str(value), Decimal(value))
                     for pos, value in enumerate(values, 1)], got,
                )

    def _check_disabled_integer_var_batch(self, typ, values):
        with self._connect(use_native_type=False) as conn:
            cursor = conn.cursor()
            table = "t_native_disabled_array"
            cursor.execute(f"drop table if exists {table}")
            try:
                cursor.execute(f"create table {table}(id int, v varchar(100))")
                got = self._explicit_varchar_roundtrip(cursor, table, typ, values)
                self.assertEqual([str(value) for value in values], got)
            finally:
                cursor.execute(f"drop table if exists {table}")

    # 显式窄整数 Var 的 Python 缓冲区使用 8 字节槽，批量绑定前需规范化布局。
    def test_disabled_tinyint_var_batch_layout(self):
        self._check_disabled_integer_var_batch(yaspy.BYTE, [-128, 0, 127])

    def test_disabled_smallint_var_batch_layout(self):
        self._check_disabled_integer_var_batch(yaspy.SHORT, [-32768, 0, 32767])

    def test_disabled_integer_var_batch_layout(self):
        self._check_disabled_integer_var_batch(yaspy.INTEGER, [-(2 ** 31), 0, 2 ** 31 - 1])

    def test_disabled_bigint_and_float_var_batches(self):
        with self._connect(use_native_type=False) as conn:
            cursor = conn.cursor()
            table = "t_native_disabled_batch"
            cursor.execute(f"drop table if exists {table}")
            try:
                cursor.execute(f"create table {table}(id int, v varchar(100))")
                for typ, values in (
                    (yaspy.BIGINT, [-(2 ** 63), 0, 2 ** 63 - 1]),
                    (yaspy.FLOAT, [-10.5, 0.0, 20.25]),
                    (yaspy.DOUBLE, [-10.5, 0.0, 20.25]),
                ):
                    with self.subTest(type=typ):
                        got = self._explicit_varchar_roundtrip(cursor, table, typ, values)
                        self.assertEqual(
                            [Decimal(str(value)) for value in values],
                            [Decimal(text) for text in got],
                        )
            finally:
                cursor.execute(f"drop table if exists {table}")

    def test_double_outside_number_range_is_rejected(self):
        # DOUBLE 极值超过 NUMBER 范围，开启开关时必须报错，不能静默保存错误值。
        for value in (-sys.float_info.max, sys.float_info.max):
            with self.subTest(value=value):
                with self._connect(use_native_type=True) as conn:
                    cursor = conn.cursor()
                    table = "t_native_double_overflow"
                    cursor.execute(f"drop table if exists {table}")
                    try:
                        cursor.execute(f"create table {table}(id int, v varchar(200))")
                        self.assertRaises(
                            yaspy.DatabaseError, self._explicit_varchar_roundtrip,
                            cursor, table, yaspy.DOUBLE, [value, 0.0],
                        )
                        cursor.execute(f"select count(*) from {table}")
                        self.assertEqual(0, cursor.fetchone()[0])
                    finally:
                        cursor.execute(f"drop table if exists {table}")

    def test_repeated_batches_and_named_binds(self):
        with self._connect(use_native_type=True) as conn:
            cursor = conn.cursor()
            table = "t_native_type_batches"
            cursor.execute(f"drop table if exists {table}")
            try:
                cursor.execute(f"create table {table}(id int, v varchar(80))")
                sql = f"insert into {table} values(:id,:v)"
                cursor.executemany(sql, [{"id": 1, "v": None}, {"id": 2, "v": None}])
                cursor.executemany(sql, [{"id": 3, "v": 10}, {"id": 4, "v": 20.5}])
                cursor.executemany(sql, [{"id": 5, "v": 30.5}])
                cursor.execute(f"select * from {table} order by id")
                self.assertEqual(
                    [(1, None), (2, None), (3, "10"), (4, "20.5"), (5, "30.5")],
                    cursor.fetchall(),
                )
            finally:
                cursor.execute(f"drop table if exists {table}")

    def test_numeric_string_batch_mismatch_is_rejected_in_both_modes(self):
        cases = (
            [(1, 10.0), (2, "20")],
            [(1, "10"), (2, 20.0)],
            [(1, None), (2, 10.0), (3, "20")],
        )
        for enabled in (False, True):
            for rows in cases:
                with self.subTest(use_native_type=enabled, rows=rows):
                    with self._connect(use_native_type=enabled) as conn:
                        cursor = conn.cursor()
                        table = "t_native_numeric_text_mismatch"
                        cursor.execute(f"drop table if exists {table}")
                        try:
                            cursor.execute(
                                f"create table {table}(id int, v varchar(80))"
                            )
                            with self.assertRaisesRegex(
                                yaspy.NotSupportedError,
                                "cannot mix numeric and string values",
                            ):
                                cursor.executemany(
                                    f"insert into {table} values(?,?)", rows
                                )
                            cursor.execute(f"select count(*) from {table}")
                            self.assertEqual(0, cursor.fetchone()[0])
                        finally:
                            cursor.execute(f"drop table if exists {table}")

    def test_numeric_var_and_string_batch_mismatch_is_rejected_in_both_orders(self):
        for enabled in (False, True):
            for numeric_first in (True, False):
                with self.subTest(use_native_type=enabled, numeric_first=numeric_first):
                    with self._connect(use_native_type=enabled) as conn:
                        cursor = conn.cursor()
                        table = "t_native_var_string_mismatch"
                        cursor.execute(f"drop table if exists {table}")
                        try:
                            cursor.execute(
                                f"create table {table}(id int, v varchar(80))"
                            )
                            number_var = cursor.var(yaspy.DOUBLE, arraysize=2)
                            number_var.setvalue(10.5, 0)
                            if numeric_first:
                                rows = [(1, number_var), (2, "twenty")]
                            else:
                                rows = [(1, "ten"), (2, number_var)]
                            with self.assertRaisesRegex(
                                yaspy.NotSupportedError,
                                "cannot mix numeric and string values",
                            ):
                                cursor.executemany(
                                    f"insert into {table} values(?,?)", rows
                                )
                            cursor.execute(f"select count(*) from {table}")
                            self.assertEqual(0, cursor.fetchone()[0])
                        finally:
                            cursor.execute(f"drop table if exists {table}")

    def test_string_var_and_numeric_batch_mismatch_is_rejected_in_both_orders(self):
        for enabled in (False, True):
            for string_first in (True, False):
                with self.subTest(use_native_type=enabled, string_first=string_first):
                    with self._connect(use_native_type=enabled) as conn:
                        cursor = conn.cursor()
                        table = "t_native_string_var_mismatch"
                        cursor.execute(f"drop table if exists {table}")
                        try:
                            cursor.execute(
                                f"create table {table}(id int, v varchar(80))"
                            )
                            string_var = cursor.var(yaspy.VARCHAR, size=20, arraysize=2)
                            string_var.setvalue("ten", 0)
                            if string_first:
                                rows = [(1, string_var), (2, 20.5)]
                            else:
                                rows = [(1, 20.5), (2, string_var)]
                            with self.assertRaisesRegex(
                                yaspy.NotSupportedError,
                                "cannot mix numeric and string values",
                            ):
                                cursor.executemany(
                                    f"insert into {table} values(?,?)", rows
                                )
                            cursor.execute(f"select count(*) from {table}")
                            self.assertEqual(0, cursor.fetchone()[0])
                        finally:
                            cursor.execute(f"drop table if exists {table}")

    def test_option_validation(self):
        self.assertRaises(TypeError, self._connect, USE_NATIVE_TYPE=True)
        self.assertRaises(
            TypeError, yaspy.SessionPool,
            self.user, self.passwd, self.getDsn(), USE_NATIVE_TYPE=True,
        )
        for value in (None, 0, 1, "true"):
            with self.subTest(value=value):
                self.assertRaises(TypeError, self._connect, use_native_type=value)
        with self._connect(use_native_type=True) as conn:
            self.assertIs(conn.use_native_type, True)
            self.assertRaises(AttributeError, setattr, conn, "use_native_type", False)

    def test_execute_uses_number_binding_when_native(self):
        with self._connect(use_native_type=True) as conn:
            cursor = conn.cursor()
            table = "t_native_type_execute"
            cursor.execute(f"drop table if exists {table}")
            try:
                cursor.execute(f"create table {table}(v varchar(80))")
                cursor.execute(f"insert into {table} values(?)", (10.0,))
                cursor.execute(f"select v from {table}")
                # native=True: execute must match executemany and Oracle (NUMBER
                # representation), so the text output is '10' with no scientific
                # notation. Assert exact equality, not merely "no E".
                self.assertEqual('10', cursor.fetchone()[0])
            finally:
                cursor.execute(f"drop table if exists {table}")

    def test_small_input_var_is_rejected(self):
        with self._connect(use_native_type=True) as conn:
            cursor = conn.cursor()
            var = cursor.var(yaspy.INTEGER)
            var.setvalue(10)
            self.assertRaisesRegex(
                ValueError, "arraysize is smaller than batch size",
                cursor.executemany, "begin :1 := :2; end;",
                [(cursor.var(yaspy.INTEGER, arraysize=2), var)] * 2,
            )

    def test_pool_inherits_option(self):
        for enabled in (False, True):
            with self.subTest(enabled=enabled):
                pool = yaspy.SessionPool(
                    self.user, self.passwd, self.getDsn(), use_native_type=enabled
                )
                try:
                    self.assertIs(pool.use_native_type, enabled)
                    conn = pool.acquire()
                    try:
                        self.assertIs(conn.use_native_type, enabled)
                        cursor = conn.cursor()
                        table = "t_native_type_pool"
                        cursor.execute(f"drop table if exists {table}")
                        try:
                            cursor.execute(f"create table {table}(id int, v varchar(80))")
                            cursor.executemany(
                                f"insert into {table} values(?,?)", [(1, 10.0), (2, 20.0)]
                            )
                            cursor.execute(f"select v from {table} order by id")
                            values = cursor.fetchall()
                            if enabled:
                                self.assertEqual([("10",), ("20",)], values)
                            else:
                                self.assertTrue(all("E" in row[0].upper() for row in values))
                        finally:
                            cursor.execute(f"drop table if exists {table}")
                    finally:
                        pool.release(conn)
                finally:
                    pool.close()


if __name__ == "__main__":
    test_base.run_test_cases()
