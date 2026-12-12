import os
import sys
import struct
import random

STOCKS_FILE = "stocks.bin"
ORDERS_FILE = "orders.bin"

def main():
    if len(sys.argv) != 4:
        print(f"Usage: {sys.argv[0]} <num_items> <num_valid_orders> <num_invalid_orders>")
        sys.exit(1)

    num_items = int(sys.argv[1])
    num_valid_orders = int(sys.argv[2])
    num_invalid_orders = int(sys.argv[3])

    if num_items == 0 and num_valid_orders > 0:
        print("Error: num_valid_orders > 0 requires num_items > 0")
        sys.exit(1)

    for path in (STOCKS_FILE, ORDERS_FILE):
        if os.path.exists(path):
            os.remove(path)

    rng = random.Random(42)

    # Collision-free bijection onto 13-digit EAN-13 range [1000000000000, 1900000000000)
    item_codes = [1000000000000 + ((i * 2654435761) % 900000000000) for i in range(num_items)]
    used_qty = [0] * num_items
    orders = []

    for _ in range(num_valid_orders):
        idx = rng.randrange(num_items)
        qty = rng.randint(1, 20)
        used_qty[idx] += qty
        orders.append((item_codes[idx], qty))

    stock_qtys = [
        used_qty[i] + rng.randint(0, 50) if used_qty[i] > 0 else rng.randint(1, 100)
        for i in range(num_items)
    ]

    for k in range(num_invalid_orders):
        if num_items == 0 or (k & 1) == 0:
            # Unknown item_code (outside valid range)
            orders.append((9900000000000 + k, rng.randint(1, 20)))
        else:
            # Known item_code with insufficient qty (strictly > initial stock)
            idx = rng.randrange(num_items)
            qty = min(0xFFFFFFFF, stock_qtys[idx] + rng.randint(1, 100))
            orders.append((item_codes[idx], qty))

    rng.shuffle(orders)

    stocks_buf = bytearray(8 + num_items * 16)
    struct.pack_into("<Q", stocks_buf, 0, num_items)
    for i in range(num_items):
        struct.pack_into("<QII", stocks_buf, 8 + i * 16, item_codes[i], stock_qtys[i], 0)
    with open(STOCKS_FILE, "wb") as f:
        f.write(stocks_buf)

    orders_buf = bytearray(8 + len(orders) * 24)
    struct.pack_into("<Q", orders_buf, 0, len(orders))
    for i, (code, qty) in enumerate(orders):
        struct.pack_into("<QQII", orders_buf, 8 + i * 24, i + 1, code, qty, 0)
    with open(ORDERS_FILE, "wb") as f:
        f.write(orders_buf)

if __name__ == "__main__":
    main()