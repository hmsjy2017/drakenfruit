#!/usr/bin/env python3
"""Wi-Fi stack: mac80211/cfg80211 with mt7921e and ath11k from Linux on top of the Ath12kWifi shim (instead of ath12k). Prints lines "OBJ <path>".
Usage: build-dragon-wifi.py <Ath12kWifi> <output>. Linux sources are downloaded and verified by the module's tools/fetch-sources.sh."""
import os, re, shutil, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
module, out = (Path(p).resolve() for p in sys.argv[1:3])
here = Path(__file__).resolve().parents[1] / 'wifi'
sys.path.insert(0, str(Path.cwd() / 'scripts'))
from kernel_target import TRIPLE  # noqa: E402

out.mkdir(parents=True, exist_ok=True)
linux = module / 'deps/linux'
def sh(*cmd): subprocess.run([str(c) for c in cmd], cwd=module, check=True, stdout=sys.stderr)
stamp = module / 'out/dragon-ready'
if not stamp.exists():
    sh('bash', 'tools/fetch-sources.sh')
    sh('git', '-C', linux, 'sparse-checkout', 'add', 'drivers/net/wireless/mediatek/mt76')
    for step in (['bash', 'tools/pin-headers.sh'], ['python3', 'tools/prepare-mac80211.py'], ['python3', 'tools/prepare-mac80211.py', '--subsystem', 'cfg80211'],
                 ['python3', 'tools/prepare-crypto.py'], ['python3', 'tools/prepare-cfg80211-native.py'], ['python3', 'tools/prepare-cfg80211-events.py']): sh(*step)
    stamp.touch()

# A copy of mt76: tracepoints are empty, edits are below.
source, mt76 = linux / 'drivers/net/wireless/mediatek/mt76', module / 'out/mt76'
shutil.rmtree(mt76, ignore_errors=True)
for name in ('', 'mt7921'):
    (mt76 / name).mkdir(parents=True)
    for f in (source / name).glob('*.[ch]'): shutil.copyfile(f, mt76 / name / f.name)
for h in ('airoha/airoha_offload.h', 'mediatek/mtk_wed.h'):
    (module / 'out/linux/soc' / h).parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(linux / 'include/linux/soc' / h, module / 'out/linux/soc' / h)
traces = {t for f in mt76.rglob('*.[ch]') for t in re.findall(r'\btrace_\w+(?=\()', f.read_text())}
for name in ('trace.h', 'mt792x_trace.h'): (mt76 / name).write_text(''.join(f'#define {t}(...) ((void)0)\n' for t in sorted(traces)))
shutil.copyfile(here / 'include/mt76-worker.h', mt76 / 'worker.h')
def edit(name, *pairs):
    text = (mt76 / name).read_text()
    for old, new in pairs:
        if old not in text: raise SystemExit(f'mt76/{name}: edit location missing: {old[:60]}')
        text = text.replace(old, new)
    (mt76 / name).write_text(text)
exec((here / 'edits.py').read_text())

flags = ['-target', TRIPLE, '-mkernel', '-Os', '-g0', '-ffreestanding', '-fno-builtin', '-fno-common', '-fno-strict-aliasing', '-fwrapv', '-fno-stack-protector', '-ferror-limit=0',
  '-Wno-incompatible-pointer-types', '-Wno-error', '-fno-delete-null-pointer-checks', '-mgeneral-regs-only', '-momit-leaf-frame-pointer', '-std=gnu11', '-w',
  f'-fmacro-prefix-map={module}=wifi', '-DCONFIG_CFG80211=1', '-DCONFIG_MAC80211=1', '-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0', '-DCONFIG_MAC80211_RC_DEFAULT=""',
  '-nostdinc', '-isystem', module / 'shim/libc', '-isystem', subprocess.check_output(['clang', '-print-resource-dir'], text=True).strip() + '/include', '-include', 'lx_pci.h',
  '-I', module / 'shim/include', '-I', module / 'include', '-I', module / 'out/pinned', '-I', module / 'src', '-I', module / 'out']
ath = module / 'out/ath11k'
sh('bash', here / 'ath11k/prepare.sh', module)
def sources(qualcomm):
    jobs = []
    for line in (module / 'tools/sources.txt').read_text().splitlines():
        tree, _, name = line.strip().rpartition(':')
        if not name or line.startswith('#') or tree == 'ath12k' or re.search(r'nw_(wifi|debug)\.c$', name): continue
        path = module / ('out' if tree == 'generated' else f'out/{tree}' if tree else '') / name
        if qualcomm:
            if name in ('src/nw_pci.c', 'src/nw_control.c', 'src/nw_cfg80211_control.c'):
                path = ath / path.name
            if tree == 'mhi': path = module / 'out/mhi-src' / name
            if tree == 'qmi': path = linux / 'drivers/soc/qcom' / name
        else:
            if tree in ('mhi', 'qmi') or re.search(r'nw_(mhi|qrtr|qrtr_mhi|pci)\.c$|mhi_hook', name): continue
            if 'nw_awdl_' in name: path = mt76 / path.name
        extra = {'mac80211', 'cfg80211', 'crypto'} & {tree} or ({'cfg80211'} if tree or 'nw_cfg80211_' in name or 'awdl_bridge' in name else {'mac80211'} if 'nw_fils' in name else {'crypto', 'mac80211'} if 'nw_crypto_mac' in name else set())
        include = [i for t in sorted(extra) for i in (['-I', module / 'shim/crypto', '-I', module / 'out/crypto'] if t == 'crypto' else ['-I', module / 'out' / t])]
        if name == 'aes-siv.c': include += ['-Daes_siv_encrypt=nw_aes_siv_encrypt', '-Daes_siv_decrypt=nw_aes_siv_decrypt']
        jobs.append((path, (tree + '_' if tree else '') + path.stem, include))
    return jobs

jobs = sources(False)
for name in ('mmio util dma mac80211 eeprom tx agg-rx mcu scan channel mt76_connac_mcu mt76_connac_mac mt76_connac3_mac mt792x_core mt792x_mac mt792x_dma '
             'mt7921/mac mt7921/mcu mt7921/main mt7921/init mt7921/pci mt7921/pci_mac mt7921/pci_mcu').split():
    jobs.append((mt76 / f'{name}.c', 'mt76_' + name.replace('/', '_'), ['-I', mt76]))
jobs += [(f, 'dragon_' + f.stem, ['-I', mt76]) for f in sorted(here.glob('*.c'))]

def compile_object(*args):
    result = subprocess.run(['clang', '-c', *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if result.stdout:
        sys.exit(result.stdout)
    result.check_returncode()

def compile_stack(jobs, prefix, include_dir):
    # Both stacks have their own mac80211, shim state and work queues.
    dest = out / prefix
    dest.mkdir(exist_ok=True)
    stack_flags = ['-I', include_dir, *flags]
    objects = [dest / f'{name}.raw.o' for _, name, _ in jobs]
    if len(objects) != len(set(objects)): raise SystemExit(f'{prefix}: duplicate object name')
    def build(job):
        path, name, include = job
        compile_object(*include, *stack_flags, path, '-o', dest / f'{name}.raw.o')
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        list(pool.map(build, jobs))
    def symbols(flag):
        lines = subprocess.check_output(['llvm-nm', '-g', flag, *objects], text=True).splitlines()
        return {line.split()[-1] for line in lines if line and not line.endswith(':')}
    defined = symbols('--defined-only')
    (dest / 'undefined.txt').write_text('\n'.join(sorted(symbols('--undefined-only') - defined)) + '\n')
    mapping = dest / 'rename.txt'
    mapping.write_text(''.join(f'{n} _{prefix}{n}\n' for n in sorted(defined)))
    for obj in objects:
        target = dest / (prefix + '_' + obj.name.replace('.raw.o', '.o'))
        subprocess.run(['llvm-objcopy', f'--redefine-syms={mapping}', obj, target], check=True)
        print('OBJ', target)

compile_stack(jobs, 'mt76', here / 'include')
jobs = sources(True)
jobs.append((here / 'ath11k/dragon.c', 'dragon11', []))
for name in ('core hal hal_tx hal_rx wmi mac reg htc qmi dp dp_tx dp_rx debug ce peer dbring hw pcic fw p2p mhi pci').split():
    jobs.append((ath / f'{name}.c', 'ath11k_' + name, ['-include', ath / 'q8b.h', '-I', ath]))
compile_stack(jobs, 'ath11k', module / 'out/mhi-src')
dispatch = out / 'dragon_wifi_dispatch.o'
compile_object(*flags, here / 'dispatch/dispatch.c', '-o', dispatch)
print('OBJ', dispatch)
