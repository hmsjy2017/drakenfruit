#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Builds the board's storage driver against IOStorageFamily. Run from unixnu build kernel."""
import importlib.util
import json
import os
from pathlib import Path
import subprocess

TREE = Path.cwd()
DEVICE = Path(os.environ['UNIXNU_DEVICE'])


def helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


build = helper('source_compile', TREE / 'scripts/build-sheng-source-drivers.py')
headers = helper('source_headers', TREE / 'scripts/prepare-storage-headers.py')
target = helper('source_target', TREE / 'scripts/kernel_target.py')
out = TREE / 'build/dragon-storage'
out.mkdir(parents=True, exist_ok=True)
family = (TREE / 'refer/IOStorageFamily').resolve()
headers.prepare(family, subprocess.check_output(['git', '-C', family, 'rev-parse', 'HEAD'], text=True).strip(), out / 'headers')

# The base class registers after the original one and inherits from it: the original IOBlockStorageDriver recognizes our disk.
base = out / 'IOBlockStorageDevice.cpp'
text = (family / 'IOBlockStorageDevice.cpp').read_text()
macro = 'OSDefineMetaClassAndAbstractStructors(IOBlockStorageDevice,IOService)'
assert text.count(macro) == 1
base.write_text(text.replace(macro, '''extern "C" const OSMetaClass *native_source_storage_parent(void);
OSDefineMetaClassWithInit(IOBlockStorageDevice, IOService, )
IOBlockStorageDevice::MetaClass::MetaClass()
    : OSMetaClass("DragonBlockStorageDevice", native_source_storage_parent(), sizeof(IOBlockStorageDevice)) {}
OSDefineAbstractStructors(IOBlockStorageDevice, IOService)
OSDefineOperatorMethods(IOBlockStorageDevice)'''))
# The kernel targets iOS, while the family's virtual table is built for macOS.
osx = out / 'macos-target.h'
osx.write_text('#include <TargetConditionals.h>\n#undef TARGET_OS_OSX\n#define TARGET_OS_OSX 1\n')

record = json.loads((TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
                    .read_text().strip().rstrip(','))
includes = ['-I', str(out / 'headers/include'), '-I', str(TREE / '.cache/xnu-work/osfmk'), '-I', str(DEVICE / 'vendor/sm8550')]
objects = []
for source in (base, DEVICE / 'package/DragonNvme.cpp', DEVICE / 'package/DragonSd.cpp'):
    output = out / (source.stem + '.o')
    command = build.compile_command(record, source, output, includes, ['-include', str(osx), *(['-Wno-error'] if source == base else [])])
    result = subprocess.run(command, cwd=record['directory'], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode:
        raise SystemExit(result.stdout[-6000:])
    target.check_object(output.read_bytes(), source.name)
    late = output.with_suffix('.late.o')
    subprocess.run([build.tool('llvm-objcopy') if hasattr(build, 'tool') else 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                    f'--globalize-symbol=__GLOBAL__sub_I_{source.name}', output, late], check=True)
    objects.append(late)
archive = out / 'libDragonStorage.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
print(archive)
