#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the opt-in j606f USB CDC-ACM debug console archive.

Ported from the gta4l SM6115 Rung U1 USB bring-up (Gta4lUsbCore/Gta4lUsb):
GCC 0x1400000, QUSB2 PHY 0x1613000, EUD 0x1612000, DWC3 0x4e00000,
QSCRATCH 0x4ef8800, TCSR clamp 0x3cb250 and EFUSE 0x1b40258 are the same
SM6115 blocks in the j606f stock device tree; only the QUSB2 init sequence
values come from the j606f DT.  The device enumerates as a CDC-ACM serial
port (1209:0001).  The host can send "ping" (reply pong), "state" (a
J606F-USB state line carrying the Legacy display diagnostics) and
"reboot.recovery" (PSCI system reset).

Inert unless the boot argument j606f-usb=<mask> is present (15 enables
audit+PHY+DWC3+CDC enumeration); 0 disables.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

TREE = Path(__file__).resolve().parents[1]
_env = os.environ.get('UNIXNU_DEVICE')
DEVICE = Path(_env) if _env else Path(__file__).resolve().parents[2]
if not (DEVICE / 'package' / 'J606fUsb.c').is_file():
    kit = TREE / 'kits' / 'j606f'
    if kit.exists():
        DEVICE = kit.resolve()
    if not (DEVICE / 'package' / 'J606fUsb.c').is_file():
        DEVICE = DEVICE.parent
OUT = TREE / 'build/j606f-usb'
OUT.mkdir(parents=True, exist_ok=True)
ARCHIVE = OUT / 'libJ606fUsb.a'
SOURCES = [DEVICE / 'package' / 'J606fUsbCore.c',
           DEVICE / 'package' / 'J606fUsb.c']
record_path = (TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
               / 'bsd/DEVELOPMENT/bsd_init.o.json')


def tool_command(name, *arguments):
    xcrun = shutil.which('xcrun')
    if xcrun is not None:
        return [xcrun, name, *arguments]
    executable = shutil.which(name)
    if executable is None:
        raise SystemExit(f'no {name} tool for the USB console archive build')
    return [executable, *arguments]


if not record_path.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text('// Bootstrap only: the next kernel build links the real USB console.\n'
                    'void j606f_usb_start(void);\nvoid j606f_usb_start(void)\n{\n}\n')
    subprocess.run(tool_command('clang', '-arch', 'arm64', '-mkernel',
                                '-miphoneos-version-min=17.0', '-Os', '-c',
                                str(stub), '-o', str(OUT / 'FirstPassStub.o')),
                   check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE),
                                str(OUT / 'FirstPassStub.o')), check=True)
    print('j606f USB console: no compile record yet; linked a no-op bootstrap archive')
    raise SystemExit(0)

record = json.loads(record_path.read_text().strip().rstrip(','))
objects = []
for source in SOURCES:
    if not source.is_file():
        raise SystemExit(f'missing source: {source}')
    obj = OUT / (source.stem + '.o')
    arguments = list(record['arguments'])
    try:
        arguments[arguments.index(record['file'])] = str(source)
    except ValueError:
        raise SystemExit('compile record has no source path')
    try:
        arguments[arguments.index('-o') + 1] = str(obj)
    except (ValueError, IndexError):
        raise SystemExit('compile record has no output path')
    arguments += [
        '-I', str(source.parent),
        '-Wall', '-Wextra', '-Wno-missing-include-dirs',
        '-Wno-cast-qual', '-Wno-unsafe-buffer-usage', '-Wno-shadow-header',
        '-Wno-unused-parameter',
    ]
    subprocess.run(arguments, cwd=record['directory'], check=True)
    objects.append(obj)
ARCHIVE.unlink(missing_ok=True)
subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE), *[str(o) for o in objects]),
               check=True)
report = {
    'sources': [s.name for s in SOURCES],
    'source_sha256': {s.name: hashlib.sha256(s.read_bytes()).hexdigest()
                      for s in SOURCES},
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'compile_record': str(record_path),
    'mode': 'SM6115 USB DWC3/QUSB2 CDC-ACM debug console (j606f PHY sequence)',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE}')
