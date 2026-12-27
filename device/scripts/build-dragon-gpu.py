#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Builds the Adreno 690 driver: common code of drivers/Adreno740 with patches/gpu, DragonGpu.cpp and the firmware from linux-firmware.
The accelerator class is added to the same archive by the common build-adreno740-accelerator.py. Run from unixnu build kernel."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

TREE = Path.cwd()
DEVICE = Path(os.environ['UNIXNU_DEVICE'])
sys.path.insert(0, str(DEVICE / 'scripts'))
from absent import close_absent  # noqa: E402
from kernel_target import TRIPLE  # noqa: E402

FIRMWARE = {
    'dragon_gmu_fw': ('a660_gmu.bin', '8acab7b417d9ebde89a1de9ae1e2c261d352fcab122e31ecd580cec9fe2ae5e7'),
    'dragon_sqe_fw': ('a660_sqe.fw', 'd222f3fe290ef0516ee0ec43082596bad2df0fcbc2e0bbb26987623cef90cf76'),
    'dragon_zap_fw': ('qcdxkmsuc8280.mbn', 'd7b8cc648c2f020c0fb7770b2d844b40688e99fb541e45514533049611b34d5c'),
}
ABSENT = ['_sheng_sched_note_gpu_client_thread', '_boot_log_export_put', '_native_pmap_user_mappings', '_native_gpu_dcvs']
out = TREE / 'build/adreno740'
source = TREE / 'build/dragon-gpu'
cache = DEVICE.parent / 'fw-gpu'   # tools/firmware.txt
out.mkdir(parents=True, exist_ok=True)
shutil.rmtree(source, ignore_errors=True)
for name in ('drivers/Adreno740', 'kits/ArmSmmu4K', 'kits/AdrenoPM4', 'kits/AdrenoFirmware'):
    shutil.copytree((TREE / name).resolve(), source / name, ignore=shutil.ignore_patterns('.git', 'tests'))
for patch in sorted((DEVICE / 'patches/gpu').glob('*.patch')):
    subprocess.run(['patch', '-p1', '-i', patch], cwd=source, check=True)

spec = importlib.util.spec_from_file_location('source_compile', TREE / 'scripts/build-sheng-source-drivers.py')
build = importlib.util.module_from_spec(spec)
spec.loader.exec_module(build)
objdir = TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
records = {suffix: json.loads((objdir / name).read_text().strip().rstrip(','))
           for suffix, name in (('.c', 'bsd/DEVELOPMENT/bsd_init.o.json'), ('.cpp', 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'))}
driver, kits = source / 'drivers/Adreno740', source / 'kits'
sources = [p for p in sorted(driver.glob('NativeAdreno*.cpp'))
           if p.stem not in ('NativeAdrenoClient', 'NativeAdrenoService', 'NativeAdrenoAccelerator', 'NativeAdrenoGmuConfig',
                             'NativeAdrenoGmuPlatform', 'NativeAdrenoGmuService', 'NativeAdrenoKernelTime')]
sources += [*sorted((kits / 'ArmSmmu4K').glob('ArmSmmu4K*.c')), kits / 'AdrenoPM4/AdrenoPM4.c',
            *(kits / 'AdrenoFirmware' / f'{n}.c' for n in ('AdrenoHfi', 'AdrenoHfiStartup', 'AdrenoHfiVotes', 'AdrenoFirmware')),
            DEVICE / 'vendor/sm8550/QcomRpmh.c', DEVICE / 'package/DragonGpu.cpp']
identity = hashlib.sha256(b''.join(p.read_bytes() for p in sources)).hexdigest()[:16]
includes = [part for path in (driver, *(kits / k for k in ('ArmSmmu4K', 'AdrenoPM4', 'AdrenoFirmware')), DEVICE / 'vendor/sm8550',
                              TREE / '.cache/xnu-work/osfmk') for part in ('-I', str(path))]
extra = ['-DNATIVE_ADRENO_A6XX=1', f'-DNATIVE_GPU_BUILD_ID=0x{identity}ULL', '-Wno-incompatible-sysroot']
jobs, objects = [], []
for path in sources:
    objects.append(out / f'{path.stem}.o')
    jobs.append((path, records[path.suffix]))
running = [(path, subprocess.Popen(build.compile_command(record, path, output, includes, extra), cwd=record['directory'], text=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)) for (path, record), output in zip(jobs, objects)]
failed = [f'{path.name}:\n{text[:4000]}' for path, process in running for text in [process.communicate()[0]] if process.returncode]
if failed:
    raise SystemExit('\n'.join(failed))

assembly = ['.section __DATA_CONST,__const']
for label, (name, digest) in FIRMWARE.items():
    path = cache / name
    if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise SystemExit(f'{path}: wrong checksum')
    assembly += ['.p2align 12', f'.globl _{label}', f'_{label}:', f'.incbin "{path}"', f'_{label}_end:',
                 '.p2align 3', f'.globl _{label}_size', f'_{label}_size:', f'.quad _{label}_end-_{label}']
(out / 'firmware.S').write_text('\n'.join(assembly) + '\n')
subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-c', out / 'firmware.S', '-o', out / 'firmware.o'], check=True)
objects += [close_absent(objects, ABSENT, out / 'absent'), out / 'firmware.o']
archive = out / 'libAdreno740.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
env = dict(os.environ)
if not shutil.which('brew'):
    # The common script asks Homebrew for the LLVM directory; under Linux we answer ourselves.
    shim = source / 'bin/brew'
    shim.parent.mkdir()
    shim.write_text(f'#!/bin/sh\necho {Path(shutil.which("llvm-objcopy")).parents[1]}\n')
    shim.chmod(0o755)
    env['PATH'] = f'{shim.parent}:{env["PATH"]}'
subprocess.run(['python3', TREE / 'scripts/build-adreno740-accelerator.py'], env=env, check=True)
