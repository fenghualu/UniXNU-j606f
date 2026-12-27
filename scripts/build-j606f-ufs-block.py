#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the SM6115 UFS IOBlockStorageDevice provider for TB-J606F.

The driver is compiled with the exact compile record of IOPlatformExpert.cpo
so it uses the same XNU IOKit headers, target and ABI as the kernel. A clean
tree has no compile record yet; that bootstrap pass links a no-op stub so the
final kernel link can run the real driver built from the bootstrap record.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

TREE = Path(__file__).resolve().parents[1]
_env = os.environ.get('UNIXNU_DEVICE')
DEVICE = Path(_env) if _env else Path(__file__).resolve().parents[2]
if not (DEVICE / 'package' / 'J606fUfsBlock.cpp').is_file():
    kit = TREE / 'kits' / 'j606f'
    if kit.exists():
        DEVICE = kit.resolve()
    if not (DEVICE / 'package' / 'J606fUfsBlock.cpp').is_file():
        DEVICE = DEVICE.parent
OUT = TREE / 'build/j606f-ufs-block'
OUT.mkdir(parents=True, exist_ok=True)
ARCHIVE = OUT / 'libJ606fUfsBlock.a'
SOURCE = DEVICE / 'package' / 'J606fUfsBlock.cpp'
BINDINGS = DEVICE / 'scripts/data/j606f-ufs-original-bindings.S'
RECORD = (TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
          / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
KERNELCACHE_SHA256 = 'f18b4df865405f2a287b84977d7aca745e056d656d9fc9df1662970ce2969de7'


def tool_command(name, *arguments):
    xcrun = shutil.which('xcrun')
    if xcrun is not None:
        return [xcrun, name, *arguments]
    executable = shutil.which(name)
    if executable is None:
        raise SystemExit(f'no {name} tool for the J606F UFS block build')
    return [executable, *arguments]


if not RECORD.is_file():
    stub = OUT / 'FirstPassStub.c'
    stub.write_text('// Bootstrap only: the next kernel build links the real UFS block provider.\n'
                    'int j606f_ufs_block_placeholder;\n')
    subprocess.run(tool_command('clang', '-arch', 'arm64', '-mkernel',
                                '-miphoneos-version-min=17.0', '-Os', '-c',
                                str(stub), '-o', str(OUT / 'FirstPassStub.o')),
                   check=True)
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE),
                                str(OUT / 'FirstPassStub.o')), check=True)
    print('j606f UFS block: no compile record yet; linked a no-op bootstrap archive')
    raise SystemExit(0)

if not SOURCE.is_file():
    raise SystemExit(f'missing source: {SOURCE}')

sys.path.insert(0, str(TREE / 'scripts'))
from kernel_target import check_object  # noqa: E402

record = json.loads(RECORD.read_text().strip().rstrip(','))
arguments = list(record['arguments'])
try:
    arguments[arguments.index(record['file'])] = str(SOURCE)
except ValueError:
    raise SystemExit('compile record has no source path')
try:
    arguments[arguments.index('-o') + 1] = str(OUT / 'J606fUfsBlock.o')
except (ValueError, IndexError):
    raise SystemExit('compile record has no output path')
command = []
index = 0
while index < len(arguments):
    value = arguments[index]
    if value == '-Xclang' and arguments[index + 1].startswith('-W'):
        index += 2
        continue
    if not value.startswith('-W'):
        command.append(value)
    index += 1
command += [
    '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
    '-Wno-c99-designator', '-Wno-reorder-init-list',
    '-Wno-deprecated-enum-enum-conversion',
    '-Wno-unnecessary-virtual-specifier',
    '-I', str(TREE / 'build/storage-abi/include'),
    '-I', str(TREE / '.cache/xnu-work/osfmk'),
]
(OUT / 'compile-command.json').write_text(json.dumps(command, indent=2) + '\n')
result = subprocess.run(command, cwd=record['directory'],
                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
(OUT / 'compile.log').write_text(result.stdout)
if result.returncode:
    raise SystemExit(result.stdout[-6000:])
obj_path = OUT / 'J606fUfsBlock.o'
check_object(obj_path.read_bytes(), 'J606fUfsBlock')
# The public-source kernel has no IOBlockStorageDevice implementation; bind the
# original 21H461 kernelcache classes/methods recorded for the pinned
# kernelcache (identical table in UniXNU-uke-macOS and UniXNU-zorn).
if not BINDINGS.is_file():
    raise SystemExit(f'missing original storage bindings: {BINDINGS}')
if KERNELCACHE_SHA256 not in BINDINGS.read_text():
    raise SystemExit('original storage bindings do not pin the 21H461 kernelcache')
bindings_obj = OUT / 'original-bindings.o'
compiler = record['arguments'][0]
subprocess.run([compiler, '-Werror', '--target=arm64-apple-ios17.0',
                '-c', str(BINDINGS), '-o', str(bindings_obj)],
               cwd=record['directory'], check=True)
ARCHIVE.unlink(missing_ok=True)
subprocess.run(tool_command('ar', 'rcs', str(ARCHIVE),
                            str(obj_path), str(bindings_obj)), check=True)
report = {
    'source': SOURCE.name,
    'source_sha256': hashlib.sha256(SOURCE.read_bytes()).hexdigest(),
    'object_sha256': hashlib.sha256(obj_path.read_bytes()).hexdigest(),
    'bindings': BINDINGS.name,
    'bindings_sha256': hashlib.sha256(BINDINGS.read_bytes()).hexdigest(),
    'original_kernelcache_sha256': KERNELCACHE_SHA256,
    'archive_sha256': hashlib.sha256(ARCHIVE.read_bytes()).hexdigest(),
    'compile_record': str(RECORD),
    'mode': 'production read-only SM6115 UFS IOBlockStorageDevice provider',
    'runtime_qualified': False,
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print(f'built {ARCHIVE}')
