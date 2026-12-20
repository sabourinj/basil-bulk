"""The rules the panel applies, in Python.

This is a deliberate second copy of what hmi/basil_bulk.h does on the device:
which products count as bulk, how an amount is printed, and which unit goes
beside it. It exists so those rules can be run, tested and argued with on a
laptop instead of only on a panel on a shelf.

Keep the two in step. If you change what `is_ticked` accepts here, change it
there - the tests in tools/tests are the only thing that will notice, and only
for this side.
"""
from __future__ import annotations

import math
from typing import Any, Iterable


def as_num(value: Any, default: float) -> float:
    """A number out of a Grocy field.

    Grocy's JSON is SQLite's: ids and amounts usually arrive as strings
    ("48", "1.5"), sometimes as real numbers, and sometimes not at all.
    """
    if value is None:
        return default
    if isinstance(value, bool):
        return float(value)
    if isinstance(value, (int, float)):
        return float(value)
    text = str(value).strip()
    if not text:
        return default
    try:
        return float(text)
    except ValueError:
        return default


def is_ticked(value: Any) -> bool:
    """Is a checkbox userfield ticked, or Basil Server's `bulk` column set?

    Grocy stores "1" for a ticked checkbox and leaves the value null when the
    box has never been touched. A field written through the API by hand can
    hold any of the other spellings. Basil Server's column is a number, 0 or 1.
    """
    if value is None:
        return False
    if isinstance(value, bool):
        return value
    if isinstance(value, (int, float)):
        return value != 0
    return str(value).strip().lower() in {"1", "true", "yes", "on"}


def fmt_amount(value: float | None) -> str:
    """An amount as the screen reads it: no trailing zeros, at most two
    decimals, and a dash for "we have not asked Grocy yet"."""
    if value is None or (isinstance(value, float) and math.isnan(value)):
        return "-"
    rounded = round(value, 2)
    if abs(rounded - round(rounded)) < 0.005:
        return f"{round(rounded):.0f}"
    if abs(rounded * 10 - round(rounded * 10)) < 0.005:
        return f"{rounded:.1f}"
    return f"{rounded:.2f}"


def unit_for(amount: float | None, name: str, plural: str) -> str:
    """The unit to print beside an amount.

    Grocy keeps a singular and a plural per quantity unit, and plenty of
    installs never fill the plural in, so the singular is the fallback.
    """
    one = amount is not None and not math.isnan(amount) and abs(amount - 1.0) < 0.001
    if one:
        return name
    return plural or name


def bulk_products(products: Iterable[dict], field: str | None,
                  max_items: int) -> tuple[list[dict], bool]:
    """The products the panel would show, in the order it would show them.

    `field` says where the flag is. A field name reads that product userfield
    (Grocy, or a Basil Server older than the `bulk` column). None or "" reads
    the product's own `bulk` column, as a panel paired with a Basil Server
    that sends no `bulk_field` setting does.

    Returns the kept products and whether Grocy had more of them than the panel
    has room for. `products` is expected in the order Grocy returned it - the
    panel asks for `order=name` and does no sorting of its own.
    """
    kept: list[dict] = []
    truncated = False
    for product in products:
        if as_num(product.get("active"), 1) == 0:
            continue
        if field:
            flag = (product.get("userfields") or {}).get(field)
        else:
            flag = product.get("bulk")
        if not is_ticked(flag):
            continue
        product_id = int(as_num(product.get("id"), 0))
        name = str(product.get("name") or "")
        if product_id <= 0 or not name:
            continue
        if len(kept) >= max_items:
            truncated = True
            continue
        kept.append(product)
    return kept, truncated


def is_low(amount: float | None, minimum: float) -> bool:
    """Does this item get the low-stock dot?

    A Grocy minimum of 0 means none is set, so there is nothing to be under.
    """
    if minimum <= 0:
        return False
    if amount is None or math.isnan(amount):
        return False
    return amount <= minimum