#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify the j606f board inputs.

The firmware step runs this from out/<device>/tree, where kits/j606f links to
the device package. Resolve that link back to the device repository so the
check works both in-tree and from an assembled build tree.
"""
import pathlib
import sys


def main() -> int:
    tree = pathlib.Path(__file__).resolve().parent.parent
    device = tree
    kit_link = tree / "kits" / "j606f"
    if kit_link.exists():
        # kits/j606f -> <device>/package
        device = kit_link.resolve().parent

    board_toml = device / "board.toml"
    defconfig = device / "configs" / "j606f_defconfig"
    missing = [str(p) for p in (board_toml, defconfig) if not p.exists()]
    if missing:
        print(f"[check-j606f] Missing: {', '.join(missing)}", file=sys.stderr)
        return 1
    print("[check-j606f] SM6115P (j606f) board layout verified.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
