#!/usr/bin/env python3
"""Write a small LOBSTER-format message file from the native synthetic file.

LOBSTER's own sample data is a free download but is not redistributable, so
this converts our synthetic flow into the same layout. It lets `lob_replay
--format lobster` be exercised out of the box, and documents exactly what
columns real LOBSTER data has:

    time_seconds, event_type, order_id, size, price_1e4, direction

    event_type  1 submit, 2 partial cancel, 3 delete,
                4 visible execution, 5 hidden execution,
                6 cross trade, 7 halt
    direction   1 buy, -1 sell   (the side of the RESTING order)
    price       in units of 1/10000 of a currency unit

Point the replay tool at a real LOBSTER file the same way:

    build/lob_replay --in AAPL_message_1.csv --format lobster --tick-divisor 100
"""
from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "data" / "synthetic_flow.csv"
DST = ROOT / "data" / "lobster_sample_message.csv"

TICK_TO_LOBSTER = 100    # 1 tick = 1 cent = 100 units of 1/10000

def main() -> int:
    if not SRC.exists():
        print(f"missing {SRC}; run: build/lob_replay --generate 200000 "
              f"--in data/synthetic_flow.csv", file=sys.stderr)
        return 1

    n = 0
    with SRC.open() as fin, DST.open("w") as fout:
        next(fin)                                    # skip the header
        for line in fin:
            ts, action, oid, side, px, qty = line.rstrip("\n").split(",")
            t_sec = int(ts) / 1e9
            direction = 1 if side == "B" else -1
            if action == "N":
                etype, size, price = 1, int(qty), int(px) * TICK_TO_LOBSTER
            elif action == "C":
                etype, size, price = 3, 0, 0
            elif action == "T":
                # An execution is recorded against the RESTING order, so the
                # direction is the opposite of the aggressor's.
                etype, size, price = 4, int(qty), 0
                direction = -direction
            else:
                continue
            fout.write(f"{t_sec:.9f},{etype},{oid},{size},{price},{direction}\n")
            n += 1
            if n >= 200_000:
                break
    print(f"wrote {n} LOBSTER-format messages -> {DST}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
