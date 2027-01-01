#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build build/j606f-backlight/libJ606fBacklight.a: DSI DCS 0x51 backlight.

J606fBacklight.c (C, bsd_init.o compile record) carries the DSI0 command
backend and the j606f-bl=<mask> probe; J606fBacklight.cpp (C++,
IOPlatformExpert.cpo compile record) carries the OS-facing
AppleARMBacklight service ported from the gta4l service.

Inert unless j606f-bl=<mask> is present (1 = DSI test pulse, 2 = service).
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

TREE = Path(__file__).resolve().parents[1]
OUT = TREE / 'build/j606f-backlight'
OUT.mkdir(parents=True, exist_ok=True)
ARCHIVE = OUT / 'libJ606fBacklight.a'

_env = os.environ.get('UNIXNU_DEVICE')
DEVICE = Path(_env) if _env else Path(__file__).resolve().parents[2]
if not (DEVICE / 'package' / 'J606fBacklight.c').is_file():
    kit = TREE / 'kits' / 'j606f'
    if kit.exists():
        DEVICE = kit.resolve()
    if not (DEVICE / 'package' / 'J606fBacklight.c').is_file():
        DEVICE = DEVICE.parent
PKG = DEVICE / 'package'

C_RECORD = (TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
            / 'bsd/DEVELOPMENT/bsd_init.o.json')
CPP_RECORD = (TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
              / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')


def tool_command(name, *arguments):
    xcrun = shutil.which('xcrun')
    if xcrun is not None:
        return [xcrun, name, *arguments]
    executable = shutil.which(name)
    if executable is None:
        raise SystemExit(f'no {name} tool for the backlight archive build')
    return [executable, *arguments]


def cleaned_record_arguments(record, source, obj, extra):
    arguments = list(record['arguments'])
    arguments[arguments.index(record['file'])] = str(source)
    arguments[arguments.index('-o') + 1] = str(obj)
    cleaned = []
    index = 0
    while index < len(arguments):
        value = arguments[index]
        if value == '-Xclang' and index + 1 < len(arguments) and \
                arguments[index + 1].startswith('-W'):
            index += 2
            continue
        if value.startswith('-W'):
            index += 1
            continue
        cleaned.append(value)
        index += 1
    cleaned += extra
    return cleaned


if not C_RECORD.is_file() or not CPP_RECORD.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text('// Bootstrap only: the next kernel build links the real service.\n'
                    'void j606f_bl_probe(void) {}\n'
                    'void j606f_backlight_start(void) {}\n'
                    'unsigned j606f_bl_diag(char *o, unsigned c) { (void)o; (void)c; return 0u; }\n'
                    'int j606f_bl_set(unsigned v) { (void)v; return 0; }\n'
                    'volatile unsigned j606f_backlight_state[8];\n'
                    'volatile unsigned j606f_bl_dsi_state[8];\n')
    subprocess.run(tool_command('clang', '-arch', 'arm64', '-mkernel',
                                '-miphoneos-version-min=17.0', '-Os', '-c',
                                str(stub), '-o', str(OUT / 'FirstPassStub.o')),
                   check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE),
                                str(OUT / 'FirstPassStub.o')), check=True)
    print('j606f backlight: no compile records yet; linked a no-op bootstrap archive')
    raise SystemExit(0)

record = json.loads(C_RECORD.read_text().strip().rstrip(','))
objects = []
source_records = []
for source, rec_path, extra in (
        (PKG / 'J606fBacklight.c', C_RECORD,
         ['-Wall', '-Wextra', '-Wno-missing-include-dirs', '-Wno-cast-qual',
          '-Wno-unsafe-buffer-usage', '-Wno-shadow-header',
          '-Wno-unused-parameter']),
        (PKG / 'J606fBacklight.cpp', CPP_RECORD,
         ['-Wall', '-Wextra', '-Wno-error', '-Wno-sign-conversion',
          '-Wno-unused-parameter',
          '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
          '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
          '-Wno-missing-designated-field-initializers',
          '-Wno-missing-include-dirs'])):
    if not source.is_file():
        raise SystemExit(f'missing source: {source}')
    rec = json.loads(rec_path.read_text().strip().rstrip(','))
    obj = OUT / (source.name + '.o')
    arguments = cleaned_record_arguments(rec, source, obj, extra)
    subprocess.run(arguments, cwd=rec['directory'], check=True)
    objects.append(obj)
    source_records.append({
        'source': source.name,
        'source_sha256': hashlib.sha256(source.read_bytes()).hexdigest(),
        'object_sha256': hashlib.sha256(obj.read_bytes()).hexdigest(),
    })

ARCHIVE.unlink(missing_ok=True)
subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE), *[str(o) for o in objects]),
               check=True)
report = {
    'sources': source_records,
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'mode': 'DSI DCS 0x51 panel backlight backend and OS service',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE} sha256 {report["archive_sha256"]}')
