#!/usr/bin/env python3
"""Print what Basil Bulk would show, without flashing anything.

It walks Grocy exactly the way the panel does - the same paged product scan,
the same userfield test, the same per-product stock lookup - and prints the
list it ends up with. Use it to check a Grocy setup before you go and stand in
front of the panel:

    python3 tools/bulk_preview.py

It also reports the largest response it had to read. That number matters: the
panel buffers each response whole, so a product page bigger than
`product_buffer` in hmi/basil-bulk.yaml arrives truncated and will not parse.
If the preview's largest page is close to 64 kB, lower `page_size`.

Credentials come from hmi/secrets.yaml, or GROCY_URL / GROCY_API_KEY, or
--url / --key. It only ever reads: nothing here consumes or corrects stock.
"""
from __future__ import annotations

import argparse
import sys

from basil_bulk_rules import (as_num, bulk_products, fmt_amount, is_low,
                              unit_for)
from grocy import Grocy, GrocyError, resolve

# These mirror the substitutions of the same name in hmi/basil-bulk.yaml.
DEFAULT_FIELD = "bulk"
DEFAULT_PAGE_SIZE = 20
DEFAULT_MAX_ITEMS = 32
LIST_ROWS = 32
PRODUCT_BUFFER = 65536


def scan_products(grocy: Grocy, page_size: int, max_items: int, field: str | None,
                  verbose: bool) -> tuple[list[dict], bool, int]:
    """Phase one, as the panel runs it: page until a short page comes back."""
    collected: list[dict] = []
    truncated = False
    offset = 0
    biggest = 0

    while True:
        status, body = grocy.products_page(page_size, offset)
        size = grocy.last_sizes[-1][1]
        biggest = max(biggest, size)
        if status != 200:
            raise GrocyError(f"Product page at offset {offset}: HTTP {status}: {body}")
        if not isinstance(body, list):
            raise GrocyError(f"Product page at offset {offset} was not a list")
        if verbose:
            print(f"  products {offset}..{offset + len(body)}  ({size:,} bytes)")

        kept, hit_ceiling = bulk_products(body, field, max_items - len(collected))
        collected.extend(kept)
        truncated = truncated or hit_ceiling
        offset += len(body)

        # A full page means there is probably another one; a short page is the
        # end of the list. The panel stops early once it is full, too.
        if len(body) < page_size or truncated:
            break

    return collected, truncated, biggest


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--url", help="Grocy API root, e.g. http://grocy.local/api")
    parser.add_argument("--key", help="Grocy API key")
    parser.add_argument("--field", default=DEFAULT_FIELD,
                        help=f"the bulk userfield (default: {DEFAULT_FIELD})")
    parser.add_argument("--column", action="store_true",
                        help="read Basil Server's own products.bulk column instead "
                             "of a userfield, as a panel paired with it does")
    parser.add_argument("--page-size", type=int, default=DEFAULT_PAGE_SIZE,
                        help=f"products per request (default: {DEFAULT_PAGE_SIZE})")
    parser.add_argument("--max-items", type=int, default=DEFAULT_MAX_ITEMS,
                        help=f"the panel's ceiling (default: {DEFAULT_MAX_ITEMS})")
    parser.add_argument("-v", "--verbose", action="store_true",
                        help="show each request as it happens")
    args = parser.parse_args()

    url, key = resolve(args.url, args.key)
    grocy = Grocy(url, key)
    print(f"Grocy: {url}")
    field = None if args.column else args.field
    print(f"Flag:  {'products.bulk (column)' if field is None else 'userfield ' + field}\n")

    products, truncated, biggest_page = scan_products(
        grocy, args.page_size, args.max_items, field, args.verbose)

    if not products:
        if field is None:
            print("No products are marked Bulk.")
            print("The panel would show the same emptiness, with a nudge to tick one.")
            return 0
        print(f"No products have '{field}' ticked.")
        print("The panel would show the same emptiness, with a nudge to tick one.")
        print("If you have not made the field yet: python3 tools/setup_userfield.py")
        return 0

    rows = []
    for product in products:
        product_id = int(as_num(product.get("id"), 0))
        status, detail = grocy.stock_detail(product_id)
        if status != 200 or not isinstance(detail, dict):
            rows.append((product.get("name", "?"), None, "", False))
            continue
        amount = as_num(detail.get("stock_amount"), 0.0)
        unit_obj = detail.get("quantity_unit_stock") or {}
        unit = unit_for(amount, str(unit_obj.get("name") or ""),
                        str(unit_obj.get("name_plural") or ""))
        minimum = as_num((detail.get("product") or {}).get("min_stock_amount"), 0.0)
        rows.append((str(product.get("name") or "?"), amount, unit,
                     is_low(amount, minimum)))

    width = max(len(name) for name, *_ in rows)
    print(f"{'ITEM'.ljust(width)}  {'LEFT':>8}  UNIT")
    print("-" * (width + 20))
    for name, amount, unit, low in rows:
        flag = "  <- low" if low else ""
        print(f"{name.ljust(width)}  {fmt_amount(amount):>8}  {unit}{flag}")

    print()
    print(f"{len(rows)} item(s), "
          f"{len(rows)} of {LIST_ROWS} rows used on the panel.")

    print(f"\nLargest response read: {biggest_page:,} bytes "
          f"(the panel's product_buffer is {PRODUCT_BUFFER:,}).")
    if biggest_page > PRODUCT_BUFFER * 0.75:
        print("  ^ close to the limit. Lower page_size in hmi/basil-bulk.yaml, "
              "or raise product_buffer.", file=sys.stderr)
    if truncated:
        print(f"\nMore than {args.max_items} products are ticked. The panel holds "
              f"{args.max_items} and says so on screen; raise max_items in "
              "hmi/basil-bulk.yaml if you want them all.", file=sys.stderr)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except GrocyError as exc:
        print(f"error: {exc}", file=sys.stderr)
        raise SystemExit(1)
