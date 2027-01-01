#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the opt-in j606f Novatek NT36523W touch bring-up archive.

Compiles the QcomGeniSpi component (GeniSpi.c) and the board driver
package/J606fNovatekTouch.c with the compiled bsd_init.o record and archives
them as libJ606fNovatekTouch.a.  The archive is force-loaded and inert unless
the boot argument j606f-touch=<stage> is present.  A first pass without a
compile record links a no-op bootstrap archive that defines the same two
entries: j606f_touch_probe (no-op) and j606f_touch_diag (returns 0).
"""
import json
import os
import shutil
import subprocess
from pathlib import Path

TREE = Path(__file__).resolve().parents[1]
_env = os.environ.get('UNIXNU_DEVICE')
DEVICE = Path(_env) if _env else Path(__file__).resolve().parents[2]
if not (DEVICE / 'package' / 'J606fNovatekTouch.c').is_file():
    kit = TREE / 'kits' / 'j606f'
    if kit.exists():
        DEVICE = kit.resolve()
    if not (DEVICE / 'package' / 'J606fNovatekTouch.c').is_file():
        DEVICE = DEVICE.parent

OUT = TREE / 'build/j606f-novatek'
OUT.mkdir(parents=True, exist_ok=True)
ARCHIVE = OUT / 'libJ606fNovatekTouch.a'

GENI_CANDIDATES = [
    TREE / 'drivers' / 'QcomGeniSpi',
    TREE.parent / 'drivers' / 'QcomGeniSpi',
    DEVICE.parent / 'UniXNU' / 'drivers' / 'QcomGeniSpi',
]
GENI = next((p for p in GENI_CANDIDATES if (p / 'GeniSpi.c').is_file()), None)

record_path = (TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
               / 'bsd/DEVELOPMENT/bsd_init.o.json')


def tool_command(name, *arguments):
    xcrun = shutil.which('xcrun')
    if xcrun is not None:
        return [xcrun, name, *arguments]
    executable = shutil.which(name)
    if executable is None:
        raise SystemExit(f'no {name} tool for the Novatek touch archive build')
    return [executable, *arguments]


if not record_path.is_file() or GENI is None:
    reason = ('no compile record yet' if not record_path.is_file()
              else 'QcomGeniSpi component not fetched')
    stub = OUT / 'FirstPassStub.c'
    stub.write_text(
        '/* Bootstrap only: the next kernel build links the real archive. */\n'
        'void j606f_touch_probe(void);\n'
        'void j606f_touch_probe(void)\n{\n}\n'
        'unsigned j606f_touch_diag(char *out, unsigned cap);\n'
        'unsigned j606f_touch_diag(char *out, unsigned cap)\n{\n'
        '\t(void)out;\n\t(void)cap;\n\treturn 0u;\n}\n')
    subprocess.run(tool_command('clang', '-arch', 'arm64', '-mkernel',
                                '-miphoneos-version-min=17.0', '-Os', '-c',
                                str(stub), '-o', str(OUT / 'FirstPassStub.o')),
                   check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE),
                                str(OUT / 'FirstPassStub.o')), check=True)
    print(f'j606f Novatek touch: {reason}; linked a no-op bootstrap archive')
    raise SystemExit(0)

record = json.loads(record_path.read_text().strip().rstrip(','))
sources = [GENI / 'GeniSpi.c', DEVICE / 'package' / 'J606fNovatekTouch.c']
objects = []
for source in sources:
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
    arguments += ['-I', str(GENI), '-I', str(DEVICE / 'package'),
                  '-Wall', '-Wextra', '-Wno-missing-include-dirs',
                  '-Wno-cast-qual', '-Wno-unsafe-buffer-usage',
                  '-Wno-shadow-header', '-Wno-unused-parameter',
                  '-Wno-sign-conversion']
    subprocess.run(arguments, cwd=record['directory'], check=True)
    objects.append(obj)

# Embed the controller firmware (package/novatek_ts_fw.bin) as an assembly
# .incbin object so the archive carries the host-download image.
fw_bin = DEVICE / 'package' / 'novatek_ts_fw.bin'
if not fw_bin.is_file():
    raise SystemExit(f'missing touch firmware: {fw_bin}')
fw_s = OUT / 'J606fNovatekFw.S'
fw_s.write_text(
    '\t.section __DATA,__const\n'
    '\t.p2align 4\n'
    '\t.globl _j606f_novatek_fw\n'
    '_j606f_novatek_fw://n'
    '\t.incbin "' + str(fw_bin.resolve()).replace('\\', '/') + '"\n'
    '\t.p2align 3\n'
    '\t.globl _j606f_novatek_fw_len\n'
    '_j606f_novatek_fw_len://n'
    '\t.quad ' + str(fw_bin.stat().st_size) + '\n')
fw_o = OUT / 'J606fNovatekFw.o'
subprocess.run(tool_command('clang', '-arch', 'arm64', '-mkernel',
                            '-miphoneos-version-min=17.0', '-c',
                            str(fw_s), '-o', str(fw_o)), check=True)
objects.append(fw_o)

ARCHIVE.unlink(missing_ok=True)
subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE),
                            *[str(p) for p in objects]), check=True)
print('built ' + str(ARCHIVE))
