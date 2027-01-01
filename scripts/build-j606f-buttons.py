#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build build/j606f-buttons/libJ606fButtons.a: PM6125 button poll.

J606fButtons.c reads PM6125 PON (power/resin) and GPIO5 (volume up) through
the SPMI observer and feeds NativeHidInput's report-2 button sink.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

TREE = Path(__file__).resolve().parents[1]
OUT = TREE / 'build/j606f-buttons'
OUT.mkdir(parents=True, exist_ok=True)
ARCHIVE = OUT / 'libJ606fButtons.a'

_env = os.environ.get('UNIXNU_DEVICE')
DEVICE = Path(_env) if _env else Path(__file__).resolve().parents[2]
if not (DEVICE / 'package' / 'J606fButtons.c').is_file():
    kit = TREE / 'kits' / 'j606f'
    if kit.exists():
        DEVICE = kit.resolve()
    if not (DEVICE / 'package' / 'J606fButtons.c').is_file():
        DEVICE = DEVICE.parent
PKG = DEVICE / 'package'
C_RECORD = (TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
            / 'bsd/DEVELOPMENT/bsd_init.o.json')


def tool_command(name, *arguments):
    xcrun = shutil.which('xcrun')
    if xcrun is not None:
        return [xcrun, name, *arguments]
    executable = shutil.which(name)
    if executable is None:
        raise SystemExit(f'no {name} tool for the button archive build')
    return [executable, *arguments]


if not C_RECORD.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text('// Bootstrap only: the next kernel build links the real button poll.\n'
                    'int j606f_buttons_start(void (*cb)(unsigned)) { (void)cb; return 0; }\n'
                    'unsigned j606f_buttons_diag(char *o, unsigned c) { (void)o; (void)c; return 0u; }\n'
                    'volatile unsigned j606f_buttons_state[8];\n')
    subprocess.run(tool_command('clang', '-arch', 'arm64', '-mkernel',
                                '-miphoneos-version-min=17.0', '-Os', '-c',
                                str(stub), '-o', str(OUT / 'FirstPassStub.o')),
                   check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE),
                                str(OUT / 'FirstPassStub.o')), check=True)
    print('j606f buttons: no compile record yet; linked a no-op bootstrap archive')
    raise SystemExit(0)

rec = json.loads(C_RECORD.read_text().strip().rstrip(','))
source = PKG / 'J606fButtons.c'
obj = OUT / (source.name + '.o')
arguments = list(rec['arguments'])
arguments[arguments.index(rec['file'])] = str(source)
arguments[arguments.index('-o') + 1] = str(obj)
arguments += ['-Wall', '-Wextra', '-Wno-missing-include-dirs', '-Wno-cast-qual',
              '-Wno-unsafe-buffer-usage', '-Wno-shadow-header',
              '-Wno-unused-parameter']
subprocess.run(arguments, cwd=rec['directory'], check=True)
ARCHIVE.unlink(missing_ok=True)
subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE), str(obj)), check=True)
report = {
    'source': source.name,
    'source_sha256': hashlib.sha256(source.read_bytes()).hexdigest(),
    'object_sha256': hashlib.sha256(obj.read_bytes()).hexdigest(),
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'mode': 'PM6125 PON/GPIO5 SPMI button poll feeding NativeHidInput report 2',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE} sha256 {report["archive_sha256"]}')
