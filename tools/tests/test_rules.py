"""The rules, tested on the shapes Grocy actually sends.

Everything here is about one thing: Grocy's JSON comes out of SQLite, so ids
and amounts arrive as strings far more often than as numbers, and a userfield
that has never been touched is null rather than "0". Each case below is one of
those shapes.

    cd tools && python3 -m unittest discover -s tests
"""
import math
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))

from basil_bulk_rules import (as_num, bulk_products, fmt_amount, is_low,
                              is_ticked, unit_for)


def product(**kwargs):
    """A products row with the keys the scan reads, overridable."""
    row = {"id": "1", "name": "Thing", "active": "1", "userfields": {"bulk": "1"},
           "min_stock_amount": "0", "quick_consume_amount": "1"}
    row.update(kwargs)
    return row


class TestAsNum(unittest.TestCase):
    def test_strings_and_numbers_both_work(self):
        self.assertEqual(as_num("48", 0), 48.0)
        self.assertEqual(as_num(48, 0), 48.0)
        self.assertEqual(as_num("1.5", 0), 1.5)
        self.assertEqual(as_num(1.5, 0), 1.5)

    def test_absent_and_junk_fall_back(self):
        self.assertEqual(as_num(None, 7), 7.0)
        self.assertEqual(as_num("", 7), 7.0)
        self.assertEqual(as_num("   ", 7), 7.0)
        self.assertEqual(as_num("not a number", 7), 7.0)

    def test_zero_is_not_absent(self):
        # The distinction the whole panel rests on: 0 left is a real answer.
        self.assertEqual(as_num("0", 99), 0.0)


class TestIsTicked(unittest.TestCase):
    def test_grocy_checkbox_values(self):
        self.assertTrue(is_ticked("1"))
        self.assertFalse(is_ticked(None))   # never touched
        self.assertFalse(is_ticked("0"))    # ticked then unticked
        self.assertFalse(is_ticked(""))

    def test_hand_written_values(self):
        for value in ("true", "TRUE", "yes", "on", True):
            self.assertTrue(is_ticked(value), value)
        for value in ("false", "no", "off", False, "maybe"):
            self.assertFalse(is_ticked(value), value)

    def test_basil_server_column_numbers(self):
        # products.bulk on Basil Server is an integer column, 0 or 1.
        self.assertTrue(is_ticked(1))
        self.assertTrue(is_ticked(1.0))
        self.assertFalse(is_ticked(0))
        self.assertFalse(is_ticked(0.0))


class TestFmtAmount(unittest.TestCase):
    def test_whole_numbers_lose_their_decimals(self):
        self.assertEqual(fmt_amount(48), "48")
        self.assertEqual(fmt_amount(48.0), "48")
        self.assertEqual(fmt_amount(0), "0")

    def test_fractions_keep_only_what_they_need(self):
        self.assertEqual(fmt_amount(1.5), "1.5")
        self.assertEqual(fmt_amount(0.25), "0.25")
        self.assertEqual(fmt_amount(2.50), "2.5")

    def test_unknown_is_a_dash_not_a_zero(self):
        # Before the first stock lookup answers, the panel knows nothing about
        # this item - and "0 left" is a much stronger claim than "-".
        self.assertEqual(fmt_amount(float("nan")), "-")
        self.assertEqual(fmt_amount(None), "-")


class TestUnitFor(unittest.TestCase):
    def test_singular_only_at_exactly_one(self):
        self.assertEqual(unit_for(1, "Piece", "Pieces"), "Piece")
        self.assertEqual(unit_for(2, "Piece", "Pieces"), "Pieces")
        self.assertEqual(unit_for(0, "Piece", "Pieces"), "Pieces")

    def test_missing_plural_falls_back(self):
        # Plenty of Grocy installs never fill the plural in.
        self.assertEqual(unit_for(5, "Piece", ""), "Piece")

    def test_unknown_amount_uses_the_plural(self):
        self.assertEqual(unit_for(float("nan"), "Piece", "Pieces"), "Pieces")


class TestBulkProducts(unittest.TestCase):
    def test_keeps_only_ticked_products(self):
        rows = [product(id="1", name="AA battery"),
                product(id="2", name="Oat milk", userfields={"bulk": None}),
                product(id="3", name="Dish tabs", userfields={})]
        kept, truncated = bulk_products(rows, "bulk", 32)
        self.assertEqual([p["name"] for p in kept], ["AA battery"])
        self.assertFalse(truncated)

    def test_skips_inactive_products(self):
        rows = [product(id="1", name="Old batteries", active="0")]
        kept, _ = bulk_products(rows, "bulk", 32)
        self.assertEqual(kept, [])

    def test_skips_rows_it_could_not_act_on(self):
        # No id means no endpoint to consume against; no name means a row that
        # says nothing. Either way it would be a dead line on the panel.
        rows = [product(id="0", name="No id"), product(name="")]
        kept, _ = bulk_products(rows, "bulk", 32)
        self.assertEqual(kept, [])

    def test_missing_userfields_key_is_not_an_error(self):
        rows = [product(id="1", name="Plain")]
        del rows[0]["userfields"]
        kept, _ = bulk_products(rows, "bulk", 32)
        self.assertEqual(kept, [])

    def test_ceiling_is_reported_not_hidden(self):
        rows = [product(id=str(i), name=f"Item {i}") for i in range(1, 6)]
        kept, truncated = bulk_products(rows, "bulk", 3)
        self.assertEqual(len(kept), 3)
        self.assertTrue(truncated)

    def test_order_is_grocys(self):
        # The panel asks for order=name and sorts nothing itself, so whatever
        # Grocy sends is what the screen shows.
        rows = [product(id="1", name="Zinc"), product(id="2", name="Apples")]
        kept, _ = bulk_products(rows, "bulk", 32)
        self.assertEqual([p["name"] for p in kept], ["Zinc", "Apples"])

    def test_a_different_field_name(self):
        rows = [product(id="1", name="Thing", userfields={"costco": "1", "bulk": None})]
        self.assertEqual(len(bulk_products(rows, "costco", 32)[0]), 1)
        self.assertEqual(len(bulk_products(rows, "bulk", 32)[0]), 0)


    def test_the_bulk_column(self):
        # Basil Server's own column, read when the field is empty or None.
        rows = [product(id="1", name="AA battery", bulk=1, userfields={}),
                product(id="2", name="Oat milk", bulk=0, userfields={"bulk": "1"}),
                product(id="3", name="Dish tabs", userfields={"bulk": "1"})]
        for field in (None, ""):
            kept, _ = bulk_products(rows, field, 32)
            self.assertEqual([p["name"] for p in kept], ["AA battery"])

    def test_a_field_ignores_the_column(self):
        rows = [product(id="1", name="Thing", bulk=1, userfields={"bulk": None})]
        self.assertEqual(bulk_products(rows, "bulk", 32)[0], [])

    def test_column_mode_still_skips_inactive(self):
        rows = [product(id="1", name="Old", bulk=1, active="0")]
        self.assertEqual(bulk_products(rows, None, 32)[0], [])


class TestIsLow(unittest.TestCase):
    def test_no_minimum_means_never_low(self):
        self.assertFalse(is_low(0, 0))

    def test_at_the_minimum_counts_as_low(self):
        self.assertTrue(is_low(4, 4))
        self.assertTrue(is_low(3, 4))
        self.assertFalse(is_low(5, 4))

    def test_unknown_amount_is_not_low(self):
        # Nothing has been read yet; an amber dot would be a guess.
        self.assertFalse(is_low(float("nan"), 4))


if __name__ == "__main__":
    unittest.main()
