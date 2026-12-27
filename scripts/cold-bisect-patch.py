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
import json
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

    # Parse Mach-O segments and symbol table directly (prefer non-empty names).
    ncmds = struct.unpack_from("<I", data, 16)[0]
    off = 32
    segs = []
    symtab = None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, off)
        if cmd == 0x19:
            _nm, vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<16sQQQQ", data, off + 8)
            if filesize:
                segs.append((vmaddr, vmsize, fileoff, filesize))
        elif cmd == 0x2:
            symtab = struct.unpack_from("<IIII", data, off + 8)
        off += size

    def file_offset(va):
        for vmaddr, vmsize, fileoff, filesize in segs:
            if vmaddr <= va < vmaddr + min(vmsize, filesize):
                return fileoff + va - vmaddr
        raise SystemExit(f"{va:#x} is not in a file-backed segment")

    so, ns, stro, _ = symtab
    addr_name = {}
    name_addr = {}
    for i in range(ns):
        nso, _t, _sec, _d, nv = struct.unpack_from("<IBBHQ", data, so + i * 16)
        if nso == 0 or nv == 0:
            continue
        nm = bytes(data[stro + nso:data.find(b"\x00", stro + nso)]).decode("latin1")
        if not nm:
            continue
        if nv not in addr_name or not addr_name[nv]:
            addr_name[nv] = nm
        name_addr.setdefault(nm, nv)

    low = name_addr["_ml_parse_cpu_topology"]
    high = min(v for v in addr_name if v > low and v - low < 0x10000)
    prefix = "_ml_parse_cpu_topology.cold."
    cold_sites = {}
    for va in range(low, high, 4):
        word = struct.unpack_from("<I", data, file_offset(va))[0]
        if word >> 26 == 0b100101:
            delta = word & 0x3FFFFFF
            if delta & (1 << 25):
                delta -= 1 << 26
            nm = addr_name.get(va + delta * 4, "")
            if nm.startswith(prefix) and nm[len(prefix):].isdigit():
                cold_sites[int(nm[len(prefix):])] = va

    group_a_raw = os.environ.get("COLD_GROUP_A", "").strip()

    if len(cold_sites) < 10:
        raise SystemExit(f"expected ~23 cold sites, found {sorted(cold_sites)}")

    delays_json = os.environ.get("COLD_DELAYS_JSON", "").strip()
    delays = {}
    if delays_json:
        spec_map = json.loads(delays_json)
        for n in cold_sites:
            delays[n] = float(spec_map.get(str(n), spec_map.get(n, 0.0)))
    else:
        group_a = set(cold_sites) if group_a_raw.upper() == "ALL" else (
            set() if group_a_raw.upper() in ("", "NONE") else {int(x) for x in group_a_raw.split(",") if x.strip()})
        for n in cold_sites:
            delays[n] = 0.0 if n in group_a else float(DELAY_B_SECONDS)

    distinct = sorted(set(delays.values()))
    stub_va_for = {}
    with tempfile.TemporaryDirectory() as tmp:
        for k, d in enumerate(distinct):
            va = STUB_A_VA + k * 0x100
            src = IMMEDIATE_RESET if d <= 0 else DELAY_RESET.format(ticks=int(m.TIMEBASE * d))
            workdir = Path(tmp) / ("s%d" % k)
            workdir.mkdir(parents=True, exist_ok=True)
            code = m.assemble(src, va, {}, workdir)
            off = file_offset(va)
            if len(code) > 0x100 or any(data[off:off + len(code)]):
                raise SystemExit(f"cave at {va:#x} is not usable (size {len(code)})")
            data[off:off + len(code)] = code
            stub_va_for[d] = va

    for n, site_va in sorted(cold_sites.items()):
        struct.pack_into("<I", data, file_offset(site_va), m.branch(site_va, stub_va_for[delays[n]]))

    kernel.write_bytes(data)
    summary = ", ".join(f"{n}:{delays[n]:g}s@{cold_sites[n]:#x}" for n in sorted(cold_sites))
    print(f"patched {kernel.name} ({len(cold_sites)} cold sites): {summary}", flush=True)


if __name__ == "__main__":
    main()
