#!/usr/bin/env python3
"""Cold-path bisect probe for _ml_parse_cpu_topology.

Every `bl _ml_parse_cpu_topology.cold.N` call site inside _ml_parse_cpu_topology is
rewritten to `b <stub>`:
  - sites for N listed in env COLD_GROUP_A jump to an immediate PSCI SYSTEM_RESET stub;
  - all other cold sites jump to a PSCI SYSTEM_RESET stub after a ~20 s timer wait.

Either group reboots the device back to Android, so bisecting never requires a
manual power cycle: a short boot means group A, a ~20 s longer boot means group B.

Invoked by UniXNU's payload builder as the board's entry_probe_script; extra CLI
arguments from payload.py are ignored on purpose.
"""
import importlib.util
import os
import struct
import sys
import tempfile
from pathlib import Path

WORKSPACE = Path(__file__).resolve().parents[2]
ORIG_SCRIPT = Path(os.environ.get(
    "UNIXNU_ORIG_PROBE", str(WORKSPACE / "UniXNU" / "scripts" / "patch-xnu-entry-probe.py")))

STUB_A_VA = 0xFFFFFFF007A15CD0
STUB_B_VA = 0xFFFFFFF007A15D40
DELAY_B_SECONDS = 20

IMMEDIATE_RESET = """.text
.global _start
_start:
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
1:
  wfe
  b 1b
"""

DELAY_RESET = """.text
.global _start
_start:
  mrs x1, cntpct_el0
  ldr x2, ={ticks}
  add x2, x1, x2
1:
  isb
  mrs x1, cntpct_el0
  cmp x1, x2
  b.lo 1b
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
1:
  wfe
  b 1b
"""


def main():
    if len(sys.argv) < 2:
        raise SystemExit("usage: cold-bisect-patch.py <kernel.macho> [ignored args]")
    kernel = Path(sys.argv[1])

    spec = importlib.util.spec_from_file_location("orig_probe", str(ORIG_SCRIPT))
    m = importlib.util.module_from_spec(spec)
    sys.path.insert(0, str(ORIG_SCRIPT.parent))
    spec.loader.exec_module(m)

    data = bytearray(kernel.read_bytes())
    m.load_segments(data)

    group_a_raw = os.environ.get("COLD_GROUP_A", "").strip()
    group_a = {int(x) for x in group_a_raw.split(",") if x.strip()} if group_a_raw else set()

    low, high = m.function_range(m.kernel_symbols(kernel), "_ml_parse_cpu_topology")
    symbols = m.kernel_symbols(kernel)
    cold_sites = {}
    for va in range(low, high, 4):
        word = struct.unpack_from("<I", data, m.file_offset(va))[0]
        if word >> 26 == 0b100101:
            delta = word & 0x3FFFFFF
            if delta & (1 << 25):
                delta -= 1 << 26
            t = va + delta * 4
            name = symbols.get(t, "")
            prefix = "_ml_parse_cpu_topology.cold."
            if name.startswith(prefix) and name[len(prefix):].isdigit():
                cold_sites[int(name[len(prefix):])] = va

    if group_a_raw.upper() == "ALL":
        group_a = set(cold_sites)
    elif group_a_raw.upper() == "NONE":
        group_a = set()

    if len(cold_sites) < 10:
        raise SystemExit(f"expected ~23 cold sites, found {sorted(cold_sites)}")

    with tempfile.TemporaryDirectory() as tmp:
        code_a = m.assemble(IMMEDIATE_RESET, STUB_A_VA, {}, Path(tmp) / "a")
        code_b = m.assemble(DELAY_RESET.format(ticks=m.TIMEBASE * DELAY_B_SECONDS),
                            STUB_B_VA, {}, Path(tmp) / "b")
        for va, code in ((STUB_A_VA, code_a), (STUB_B_VA, code_b)):
            off = m.file_offset(va)
            if any(data[off:off + len(code)]):
                raise SystemExit(f"cave at {va:#x} is not zero-filled")
            data[off:off + len(code)] = code

    in_a, in_b = [], []
    for n, site_va in sorted(cold_sites.items()):
        target = STUB_A_VA if n in group_a else STUB_B_VA
        struct.pack_into("<I", data, m.file_offset(site_va), m.branch(site_va, target))
        (in_a if n in group_a else in_b).append(n)

    kernel.write_bytes(data)
    print(f"patched {kernel.name}: {len(in_a)} cold sites -> immediate reset {in_a}; "
          f"{len(in_b)} cold sites -> 20s delayed reset {in_b}", flush=True)


if __name__ == "__main__":
    main()
