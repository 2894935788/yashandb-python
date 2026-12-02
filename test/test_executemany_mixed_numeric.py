"""executemany 中 Python float/int 混合绑定的回归测试。"""

from decimal import Decimal

import test_base
import yaspy


class TestCase(test_base.TestBaseCase):
    def setUp(self):
        self.connection = yaspy.connect(
            dsn=self.getDsn(), user=self.user, password=self.passwd,
            use_native_type=True,
        )
        self.cursor = self.connection.cursor()

    def _roundtrip(self, table, columns_sql, data):
        try:
            self.cursor.execute(f"drop table if exists {table}")
            self.cursor.execute(f"create table {table}(id int, {columns_sql})")
            placeholders = ",".join("?" for _ in data[0])
            self.cursor.executemany(
                f"insert into {table} values({placeholders})", data
            )
            self.cursor.execute(f"select * from {table} order by id")
            return self.cursor.fetchall()
        finally:
            self.cursor.execute(f"drop table if exists {table}")

    def test_executemany_float_then_int_into_number(self):
        # 开启开关后，混合的 float/int 都以 NUMBER 写入，不受行顺序影响。
        data = [
            (1, 0.0, 0.0, 0.0),
            (2, 100.0, 100.0, 100.0),
            (3, 10, 15, 20),
            (4, 100.0, 100.0, 100.0),
        ]
        rows = self._roundtrip(
            "t_em_mixed_number",
            "c1 number(8,0), c2 number(8,0), c3 number(8,0)",
            data,
        )
        expected = [
            (1, Decimal("0"), Decimal("0"), Decimal("0")),
            (2, Decimal("100"), Decimal("100"), Decimal("100")),
            (3, Decimal("10"), Decimal("15"), Decimal("20")),
            (4, Decimal("100"), Decimal("100"), Decimal("100")),
        ]
        self.assertEqual(expected, rows)

    def test_executemany_float_int_into_varchar_and_number(self):
        # NUMBER 绑定到 VARCHAR 时不应将 DOUBLE 科学计数法写入文本列。
        data = [(1, 10.0, 10.0), (2, 20, 20), (3, 30.0, 30.0)]
        rows = self._roundtrip(
            "t_em_mixed_varchar",
            "text_value varchar(30), number_value number(8,0)",
            data,
        )
        expected = [
            (1, "10", Decimal("10")),
            (2, "20", Decimal("20")),
            (3, "30", Decimal("30")),
        ]
        self.assertEqual(expected, rows)

    def test_default_executemany_integer_then_fractional_float(self):
        # The default mode must not silently truncate a later float just because
        # the first row selected an integer bind type.
        conn = yaspy.connect(dsn=self.getDsn(), user=self.user, password=self.passwd)
        try:
            cursor = conn.cursor()
            table = "t_em_int_first_fraction"
            try:
                cursor.execute(f"drop table if exists {table}")
                cursor.execute(f"create table {table}(id int, n number(8,2))")
                cursor.executemany(
                    f"insert into {table} values(?,?)", [(1, 10), (2, 20.9)]
                )
                conn.commit()
                cursor.execute(f"select * from {table} order by id")
                self.assertEqual(
                    [(1, Decimal("10")), (2, Decimal("20.9"))], cursor.fetchall()
                )
            finally:
                cursor.execute(f"drop table if exists {table}")
        finally:
            conn.close()


if __name__ == "__main__":
    test_base.run_test_cases()
