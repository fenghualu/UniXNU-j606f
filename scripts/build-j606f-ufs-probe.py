#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the opt-in j606f UFS diagnostic archive.

The probe is compiled with the exact compile record of bsd_init.o so it uses
the same XNU headers, target and ABI as the kernel that calls it. It is
disabled unless the boot argument "j606f-ufs-probe=1" is present: it maps the
UFS host, bengal GCC and apps SMMU windows, reads the controller/link state and
the UFS stream 0x100 mapping, then panics with the summary so the framebuffer
panic screen shows it. It writes no register and no device.

A clean tree has no bsd_init.o compile record yet; that bootstrap pass links a
no-op stub so the final kernel link can run the real probe built from the
bootstrap's record.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

# tree.py copies device scripts into <tree>/scripts, so this file finds the
# assembled tree from its own real path; UNIXNU_DEVICE names the device repo.
TREE = Path(__file__).resolve().parents[1]
_env = os.environ.get('UNIXNU_DEVICE')
DEVICE = Path(_env) if _env else Path(__file__).resolve().parents[2]
if not (DEVICE / 'package' / 'J606fUfsProbe.c').is_file():
    # In an assembled tree kits/j606f is a link to <device>/package.
    kit = TREE / 'kits' / 'j606f'
    if kit.exists():
        DEVICE = kit.resolve()
    if not (DEVICE / 'package' / 'J606fUfsProbe.c').is_file():
        DEVICE = DEVICE.parent
OUT = TREE / 'build/j606f-ufs-probe'
OUT.mkdir(parents=True, exist_ok=True)
ARCHIVE = OUT / 'libJ606fUfsProbe.a'
SOURCE = DEVICE / 'package' / 'J606fUfsProbe.c'
SYMBOLS = ['j606f_ufs_probe_run']
record_path = (TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
               / 'bsd/DEVELOPMENT/bsd_init.o.json')


def tool_command(name, *arguments):
    xcrun = shutil.which('xcrun')
    if xcrun is not None:
        return [xcrun, name, *arguments]
    executable = shutil.which(name)
    if executable is None:
        raise SystemExit(f'no {name} tool for the UFS probe archive build')
    return [executable, *arguments]


if not record_path.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text('// Bootstrap only: the next kernel build links the real probe.\n'
                    + ''.join(f'void {symbol}(void);\nvoid {symbol}(void)\n{{\n}}\n'
                              for symbol in SYMBOLS))
    subprocess.run(tool_command('clang', '-arch', 'arm64', '-mkernel',
                                '-miphoneos-version-min=17.0', '-Os', '-c',
                                str(stub), '-o', str(OUT / 'FirstPassStub.o')),
                   check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE),
                                str(OUT / 'FirstPassStub.o')), check=True)
    print('j606f UFS probe: no compile record yet; linked a no-op bootstrap archive')
    raise SystemExit(0)

if not SOURCE.is_file():
    raise SystemExit(f'missing source: {SOURCE}')

record = json.loads(record_path.read_text().strip().rstrip(','))
arguments = list(record['arguments'])
try:
    arguments[arguments.index(record['file'])] = str(SOURCE)
except ValueError:
    raise SystemExit('compile record has no source path')
try:
    arguments[arguments.index('-o') + 1] = str(OUT / 'J606fUfsProbe.o')
except (ValueError, IndexError):
    raise SystemExit('compile record has no output path')
arguments += [
    '-I', str(SOURCE.parent),
    '-Wall', '-Wextra', '-Wno-missing-include-dirs',
    '-Wno-cast-qual', '-Wno-unsafe-buffer-usage', '-Wno-shadow-header',
]
subprocess.run(arguments, cwd=record['directory'], check=True)
ARCHIVE.unlink(missing_ok=True)
subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE),
                            str(OUT / 'J606fUfsProbe.o')), check=True)
report = {
    'source': SOURCE.name,
    'source_sha256': hashlib.sha256(SOURCE.read_bytes()).hexdigest(),
    'object_sha256': hashlib.sha256((OUT / 'J606fUfsProbe.o').read_bytes()).hexdigest(),
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'compile_record': str(record_path),
    'mode': 'read-only UFS host/GCC/apps SMMU register snapshot; no writes',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE}')
