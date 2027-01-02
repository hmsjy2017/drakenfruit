#!/usr/bin/env python3
"""Display (GopFramebuffer), software AES and en0 of the board. A shortened build-gop-legacy-display-27.py of the UniXNU-sheng port (82b9ecf).

The class ABI (vtable targets and diversities, instance size, field offsets, original bindings) comes from the reviewed fixture
legacy-display-24A446.json. The kernel is arm64e: every vtable entry of the owned subclass must carry the diversity the original
callers authenticate with, so every original slot is declared under a name whose discriminator is that slot's diversity. Original
code is bound at its fileset address plus the collection slide; no original instruction or vtable is changed.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

sys.path.insert(0, str(Path.cwd() / 'scripts'))
from kernel_target import ARCH, IOS_VERSION, TRIPLE  # noqa: E402

_parser = argparse.ArgumentParser(add_help=False)
_parser.add_argument('--pagesize', default=os.environ.get('UNIXNU_PAGE_SIZE') or '16384')
_cli_args, _ = _parser.parse_known_args()
PAGE_SIZE = int(_cli_args.pagesize)
if PAGE_SIZE not in (4096, 16384):
    raise SystemExit(f'Unsupported --pagesize {PAGE_SIZE} (expected 4096 or 16384)')
# The OS profile's build selects the class fixtures: the reviewed iPadOS 27 ones, or the macOS 27.3 ones that
# gen-board-abi.py writes from the symbols of the macOS collection.
BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
MACOS = os.environ.get('UNIXNU_XNU_TARGET') == 'macosx'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or (BUILD, MACOS) not in (('24A446', False), ('26C5035r', True), ('26C91', True)):
    raise SystemExit('This Legacy display builder supports arm64e iPadOS 27 (24A446) and macOS 27.3 (26C5035r) and 27.3.1 (26C91).')
ROOT = Path.cwd()
VENDOR = Path(os.environ['UNIXNU_DEVICE']) / 'vendor/sheng'
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
ABI_PATH = VENDOR / f'legacy-display-{BUILD}.json'
abi = json.loads(ABI_PATH.read_text())
# IOService's vtable length in this kernel and the pure-virtual target of the collection: fixed for iPadOS 27, recorded
# in the fixture for macOS.
BASE = abi.get('base_slots', 168)
slide = int(abi['collection_slide'], 16)
# Original targets are fixed collection addresses. XnuPrelink recomputes the
# BTI/B adapter displacement after placing native text; no prior build is needed.
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
D, R, N = abi['display'], abi['request'], abi.get('notify', {})


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with the fixed key, modulo 0xffff, plus one."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)
    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


# Prototypes of the original slots the owned backend overrides or calls; every other slot is an opaque dispatch target.
PROTOTYPES = {
    'isMainDisplay': 'bool isMainDisplay()', 'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
    'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
    'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)', 'startHardware': 'bool startHardware()',
    'kickSwapQueue': 'void kickSwapQueue()', 'completeCurrentSwap': 'void completeCurrentSwap()',
    'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
    'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
    'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
    'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
    # Slot 366: swap_wait_gated calls it (this only, result logged) after a swap waited 5 s, then cancels its own queue (slot 367).
    'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
    # Slot 316 initializes optional family state and returns void; x0 is not an IOSurface result.
    'create_default_fb_surface': 'void create_default_fb_surface()',
    # Slot 367 (macOS 26C5035r and 26C91) / 263 (iPadOS 24A446): IOMobileFramebuffer::protection_bits() (div 0x3ede)
    # feeds IOMobileFramebufferGetProtectionOptions (selector 82); returning 0 prevents protected IOSurfaces.
    'protectionBits': 'uint64_t protectionBits()'}
# A macOS fixture carries its own prototypes (the reference labels plus the family hooks it implements).
PROTOTYPES = abi.get('prototypes', PROTOTYPES)
by_slot = {slot: name for name, slot in abi['methods'].items()}
PURE_TARGET = int(abi['pure_target'], 16) if 'pure_target' in abi else slots[214][0]
pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
renames = []
for base, (name, suffix) in abi['names'].items():
    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
# The macOS family's swap request and notification fields (gen-board-abi.py); the iPadOS header has none of them.
MACOS_CONSTANTS = ('#define NATIVE_LEGACY_MACOS 1\n'
    f"static constexpr unsigned kLegacyCurrentSwap={D['current']};\n"
    f"static constexpr unsigned kRequestDropReasons={R.get('drop_reasons', 0)},kRequestSwapInfoA={R.get('swap_info_a', 0)},kRequestSwapInfoB={R.get('swap_info_b', 0)};\n"
    f"static constexpr unsigned kLegacySwapInfoTime={D.get('swap_info_time', 0)},kLegacySwapInfoHeld={D.get('swap_info_held', 0)};\n"
    f"static constexpr unsigned kNotifyAsyncReference={N.get('async_reference', 0)},kNotifyMask={N.get('mask', 0)},kNotifyLastTime={N.get('last_time', 0)};\n"
    ) if MACOS else ''
PROTECTION_DEFINE = '#define NATIVE_LEGACY_PROTECTION_BITS 1\n' if 'protectionBits' in abi['methods'] else ''
header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original iPadOS 27 (24A446) class, generated from {ABI_PATH.name}. Each original slot is declared
// under a name whose pointer-authentication discriminator is the original slot's diversity (the names below), so original
// callers authenticate the owned subclass's entries. Only qualified base prototypes may be called from source.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
{PROTECTION_DEFINE}{MACOS_CONSTANTS}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  // Transfer the factory reference to the family; its stop path releases this field.
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 // Tail queue: head {D['head']}, tail pointer {D['tail']}, each request's next {R['next']} and previous-link {R['prev']}; the head moves
 // to the current-swap slot {D['current']} for the original completion body.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(BASE, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)
# The build tree's link to the display driver is replaced with a copy that has the board's patches.
display = ROOT / 'drivers/GopFramebuffer'
patched = ROOT / 'build/dragon-display'
shutil.rmtree(patched, ignore_errors=True)
shutil.copytree(display.resolve(), patched / 'drivers/GopFramebuffer', ignore=shutil.ignore_patterns('.git'))
for patch in sorted((VENDOR.parents[1] / 'patches/display').glob('*.patch')):
    subprocess.run(['patch', '-p1', '-i', patch], cwd=patched, check=True)
upstream = display.readlink()
display.unlink()
display.symlink_to(patched / 'drivers/GopFramebuffer')
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')
display.unlink()
display.symlink_to(upstream)



def macho(data):
    """Load commands, segments and sections of an arm64e relocatable object."""
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
image = macho(raw)
st = next(p for c, p, _ in image['commands'] if c == 2)
sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for i in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
    symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
entries = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                # extern, 8 bytes, ARM64_RELOC_AUTHENTICATED_POINTER
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', raw, sec['fileoff'] + offset)[0]
                    entries[sec['va'] + offset] = (symbols[bits & 0xffffff][0], word)
compiled = [entries.get(vtable + 16 + i * 8) for i in range(len(slots))]
require(all(compiled) and vtable + 16 + len(slots) * 8 not in entries, f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
legacy_family = range(*(int(x, 16) for x in abi['family_text'])) if 'family_text' in abi else range(0xfffffe000a27c000, 0xfffffe000a29a000)
family = legacy_family
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < BASE and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
late = OUT / 'NativeLegacyDisplay.late.o'
run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

# The board probe and the owned support code, compiled with the kernel's own C++ flags.
r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
source = VENDOR / 'LegacyDisplayProbe.cpp'


def compile_cpp(src, dst, extra=()):
    cmd, args, i = [], r['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == r['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Os', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-I', str(ROOT / '.cache/xnu-work/osfmk'), *extra]
    run(cmd, cwd=r['directory'])


def compile_c(src, dst, recipe='osfmk/DEVELOPMENT/startup.o.json', extra=()):
    """A C board core with the flags of one kernel C file (osfmk for the cores, bsd for the VFS readers)."""
    rc = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837' / recipe).read_text().strip().rstrip(','))
    cmd, args, i = [], rc['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rc['file']:
            cmd.append(str(src))
        elif value in ('-o', '-MF', '-MT', '-MJ'):
            if value == '-o':
                cmd += ['-o', str(dst)]
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Os', '-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only', '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(VENDOR), *extra]
    run(cmd, cwd=rc['directory'])


def compile_cpp_asm(src, dst, extra=()):
    """Compile a kernel C++ source to assembly (-S) for post-processing."""
    cmd, args, i = [], r['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == r['file']:
            cmd.append(str(src))
        elif value == '-c':
            cmd.append('-S')
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Os', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-I', str(ROOT / '.cache/xnu-work/osfmk'), *extra]
    run(cmd, cwd=r['directory'])


compile_cpp(source, OUT / 'LegacyDisplayProbe.o')
support = OUT / 'LegacyDisplaySupport27.cpp'
support.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-gop-legacy-display-27.py. The iPadOS 27 IOSurface has no allocation-size getter: bound the copy by the
// surface's memory descriptor instead. Board probes not yet built for iPadOS 27 start nothing.
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+16383)&~uint64_t(16383);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("sheng-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("sheng-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
// The board diagnostic page is not drawn on iPadOS 27: the keystore service's extension rows go nowhere.
extern "C" {char boot_progress_ext[8][48];}
// No boot progress animation runs on iPadOS 27: the scanout is always free and no pulse anchors to the framebuffer.
extern "C" int boot_progress_prepare_scanout(void) {return 1;}
extern "C" void boot_progress_cancel_scanout(void) {}
extern "C" void boot_progress_stage(const char *) {}
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}
// Backlight is owned by AppleARMBacklight on sheng; strong stubs (not weak, which emits chained-fixup imports rejected by XnuPrelink)
// satisfy GopFramebuffer weak_import hooks on static arm64e kernel links.
extern "C" IOReturn qcom_dsi_backlight_set_level(int32_t) {return kIOReturnUnsupported;}
extern "C" IOReturn sheng_backlight_set_level(int32_t) {return kIOReturnUnsupported;}
extern "C" IOReturn qcom_dsi_backlight_set_nits(int32_t) {return kIOReturnUnsupported;}
''' + ('''// Fixture omits planar IOSurface getters; strong zero/null fallbacks keep static arm64e links free of chained-fixup imports.
extern "C" uint64_t native_legacy_surface_plane_offset(OSObject *,uint32_t) {return 0;}
extern "C" uint64_t native_legacy_surface_plane_stride(OSObject *,uint32_t) {return 0;}
extern "C" uint64_t native_legacy_surface_plane_width(OSObject *,uint32_t) {return 0;}
extern "C" uint64_t native_legacy_surface_plane_height(OSObject *,uint32_t) {return 0;}
extern "C" uint64_t native_legacy_surface_plane_element(OSObject *,uint32_t) {return 0;}
extern "C" uint64_t native_legacy_surface_plane_size(OSObject *,uint32_t) {return 0;}
extern "C" OSObject *native_legacy_surface_copy_value(OSObject *,const char *,uint32_t *) {return nullptr;}
''' if '_native_legacy_surface_plane_offset' not in abi['bindings'] else ''))
compile_cpp(support, OUT / 'LegacyDisplaySupport27.o')
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop = ROOT / 'build/native-gop-presenter'
gop_late = gop / 'NativeGOPPresenter.late.o'
run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp',
     gop / 'NativeGOPPresenter.o', gop_late])
# Key store instead of Secure Enclave (UniXNU drivers/AppleKeyStoreState)
compile_cpp(VENDOR / 'KeyStoreProbe.cpp', OUT / 'KeyStoreProbe.o', ('-I', str(ROOT / 'drivers/AppleKeyStoreState')))
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeKeyStoreEvents'], text=True), end='')
keystore = ROOT / 'build/apple-key-store-state'
run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
     keystore / 'NativeKeyStoreEvents.o', keystore / 'NativeKeyStoreEvents.late.o'])


def object_symbols(data):
    commands = macho(data)['commands']
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    """[(symbol, signed word)] of the first count entries of vtable name (authenticated pointer relocations)."""
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0],
                                                       struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)]


emitted = set()   # family symbols already defined for the previous objects
def family_object(name, source, fixture, cls, base, families, extra, also=()):
    """Compile a subclass of a class of an original family and bind it: its vtable must be the collection's slot for slot,
    every import of the family resolves to the collection's symbol. Returns the objects to link."""
    out = OUT / name
    out.mkdir(parents=True, exist_ok=True)
    compile_cpp(source, out / f'{name}.o', extra)
    raw = (out / f'{name}.o').read_bytes()
    found = object_symbols(raw)
    pure = int(fixture['pure_target'], 16)
    bound = {n: int(v, 16) + slide for n, v in fixture['bindings'].items()}
    in_family = lambda n: any(f'{len(c)}{c}' in n for c in families)
    used, overridden = {n for n, _, k in found if k == 1 and in_family(n)}, {}
    for cls, base, slots in ((cls, base, fixture['slots']), *also):
        slots = [(int(t, 16), int(d, 16)) for t, d in slots]
        own, parent = [tuple(f'__ZN{k}{len(c)}{c}' for k in ('', 'K')) for c in (cls, base)]
        vt = f'__ZTV{len(cls)}{cls}'
        entries = object_vtable(raw, found, vt, len(slots) + 1)
        require(all(entries[:len(slots)]) and not entries[len(slots)], f'{vt}: exactly the {len(slots)} {base} entries')
        for i, (entry, word) in enumerate(entries[:len(slots)]):
            require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
                    f'{vt} slot {i} ({entry}) signed with the original diversity {slots[i][1]:#x}')
            if entry.startswith(own):
                # A qualified call of a method the base inherits itself: the original entry of the slot overridden here.
                overridden.update({q + entry[len(o):]: slots[i][0] + slide for o, q in zip(own, parent) if entry.startswith(o)})
            elif in_family(entry):
                require(slots[i][0] != pure, f'{vt} slot {i}: the abstract original slot is implemented')
                require(bound.setdefault(entry, slots[i][0] + slide) == slots[i][0] + slide, f'{vt} slot {i} ({entry}) is the original entry')
                used.add(entry)
            else:
                require(i < BASE, f'{vt} slot {i} ({entry}) is a kernel method within the IOService slots')
        print(f'{name}: {vt} matches the original {len(slots)} diversities')
    bound = overridden | bound
    require(not used - set(bound), f'{name}: imports bound to the collection: {sorted(used - set(bound))}')
    text, addresses = '.text\n.p2align 2\n', ''
    for n in sorted(used - emitted):
        if n.endswith('10gMetaClassE') or n.startswith('__ZTV'):
            addresses += f'.globl {n}\n.set {n}, {bound[n]:#x}\n'
        else:
            addresses += f'.globl {n}.original\n.set {n}.original, {bound[n]:#x}\n'
            text += f'.globl {n}\n{n}:\n bti c\n b {n}.original\n'
    for stem, body in (('bindings', text), ('addresses', addresses)):
        (out / f'{stem}.S').write_text(body)
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', out / f'{stem}.S', '-o', out / f'{stem}.o'])
    late = out / f'{name}.late.o'
    run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func', f'--globalize-symbol=__GLOBAL__sub_I_{source.name}', out / f'{name}.o', late])
    emitted.update(used)
    return [late, out / 'bindings.o', out / 'addresses.o']


# AppleImage4's start waits for an IOAESAccelerator service without a limit (kmod_expert_finalize), holding its expert lock;
# this board has no AES engine.
aes_abi, eth_abi = (json.loads((VENDOR / f'{n}-{BUILD}.json').read_text()) for n in ('software-aes', 'net-ether'))
for fixture in (aes_abi, eth_abi):
    require(fixture['kernelcache_sha256'] == abi['kernelcache_sha256'], 'fixture of the same collection')
require(int(aes_abi['instance_size'], 16) == 0x120, 'IOAESAccelerator instance size of OriginalAESABI.h')
input_objects = family_object('NativeAES', ROOT / 'drivers/SoftwareAES/NativeAES.cpp', aes_abi, 'NativeAES', 'IOAESAccelerator',
                              ('IOCryptoAccelerator', 'IOAESAccelerator'), ('-DNATIVE_AES_DARWIN26=1',))
net_include = OUT / 'include/IOKit/network'
net_include.parent.mkdir(parents=True, exist_ok=True)
net_include.unlink(missing_ok=True)
net_include.symlink_to((ROOT / 'refer/IONetworkingFamily').resolve())
network = ('IONetworkController', 'IOEthernetController', 'IONetworkMedium', 'IONetworkInterface', 'IOEthernetInterface', 'IOOutputQueue')
input_objects += family_object('DragonEthernet', VENDOR.parents[1] / 'package/DragonEthernet.cpp', eth_abi, 'DragonEthernet', 'IOEthernetController', network,
                               ('-I', str(OUT / 'include'), f'-DDRAGON_ETHERNET_CONTROLLER_SIZE={eth_abi["instance_size"]}'))
# Wi-Fi interface: a class from UniXNU-sheng, for macOS it looks like a network card of AirPort.
input_objects += family_object('ShengEthernet', VENDOR / 'wifi/ShengEthernet.cpp', eth_abi, 'ShengEthernet', 'IOEthernetController', network,
                               ('-I', str(OUT / 'include'), f'-DSHENG_ETHERNET_CONTROLLER_SIZE={eth_abi["instance_size"]}',
                                f'-DSHENG_ETHERNET_INTERFACE_SIZE={eth_abi["interface_instance_size"]}'),
                               (('ShengWifiInterface', 'IOEthernetInterface', eth_abi['interface_slots']),))
# USB: subclass of the stock AppleUSBXHCI (method table from UniXNU-sheng).
xhci_abi = json.loads((VENDOR / f'usb-xhci-{BUILD}.json').read_text())
require(xhci_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'fixture of the same collection')
xhci_methods = xhci_abi['methods']
xhci_header = '#pragma once\n#include <IOKit/IOFilterInterruptEventSource.h>\n#include <IOKit/IOService.h>\n' + ''.join(f'#define {m} {xhci_methods[k]["name"]}\n' for k, m in xhci_abi['macros'].items()) + f'''class AppleUSBXHCI : public IOService {{
 OSDeclareAbstractStructors(AppleUSBXHCI)
 unsigned char originalPrivate[{xhci_abi['instance_size']}-sizeof(IOService)];
public:
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 bool didTerminate(IOService *,IOOptionBits,bool *) override;
 void systemWillShutdown(IOOptionBits) override;
 void registerService(IOOptionBits options=0) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool open(IOService *,IOOptionBits options=0,void *arg=nullptr) override;
 void close(IOService *,IOOptionBits options=0) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool terminate(IOOptionBits options=0) override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 bool attach(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn message(UInt32,IOService *,void *arg=nullptr) override;
 void PMstop() override;
 IOReturn setPowerState(unsigned long,IOService *) override;
 unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
 unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
 IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
 IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
'''
for i in range(xhci_abi['base_slots'], len(xhci_abi['slots'])):
    m = xhci_methods[str(i)]
    xhci_header += f' virtual {m["returns"]} {m["name"]}({m["parameters"]});\n'
xhci_header += f'}};\nstatic_assert(sizeof(AppleUSBXHCI)=={xhci_abi["instance_size"]},"Original controller instance size");\n'
(OUT / 'OriginalUsbXhciABI.h').write_text(xhci_header)
input_objects += family_object('DragonUsb', VENDOR.parents[1] / 'package/DragonUsb.cpp', xhci_abi, 'DragonXhci', 'AppleUSBXHCI', ('AppleUSBXHCI',),
                               ('-I', str(OUT)))
AES_OUT = OUT / 'NativeAES'
compile_cpp(VENDOR / 'SoftwareAesProbe.cpp', AES_OUT / 'SoftwareAesProbe.o', ())
input_objects.append(AES_OUT / 'SoftwareAesProbe.o')
compile_cpp(VENDOR / 'FairPlayIdentity.cpp', OUT / 'FairPlayIdentity.o', ())
input_objects.append(OUT / 'FairPlayIdentity.o')
# ADSP: start, GLINK and QRTR (UniXNU-sheng)
ADSP = VENDOR / 'adsp'
ADSP_OUT = OUT / 'adsp'
ADSP_OUT.mkdir(exist_ok=True)
adsp_flags = ('-I', str(ADSP), '-I', str(VENDOR.parent / 'sm8550'))
BLUETOOTH = VENDOR.parents[2] / 'QcaBluetooth'
adsp_flags += ('-I', str(BLUETOOTH / 'include'))
for src in [*sorted(ADSP.glob('*.c*')), VENDOR.parents[1] / 'package/DragonAdspFile.c', BLUETOOTH / 'src/qbt_tty.c']:
    if src.suffix == '.cpp':
        compile_cpp(src, ADSP_OUT / f'{src.stem}.o', adsp_flags)
    else:
        recipe = 'bsd/DEVELOPMENT/vfs_vnops.o.json' if src.stem in ('DragonAdspFile', 'qbt_tty') else 'osfmk/DEVELOPMENT/startup.o.json'
        compile_c(src, ADSP_OUT / f'{src.stem}.o', recipe, adsp_flags)
    input_objects.append(ADSP_OUT / f'{src.stem}.o')
compile_cpp(VENDOR.parents[1] / 'package/DragonDp.cpp', ADSP_OUT / 'DragonDp.o', ('-I', str(VENDOR), '-I', str(VENDOR.parent / 'sm8550')))
input_objects.append(ADSP_OUT / 'DragonDp.o')
WIFI = VENDOR.parents[2] / 'Ath12kWifi'
for name in ('DragonCodec', 'DragonWifi', 'DragonBluetooth'):
    compile_cpp(VENDOR.parents[1] / f'package/{name}.cpp', ADSP_OUT / f'{name}.o', ('-I', str(WIFI / 'include'), '-I', str(BLUETOOTH / 'include')))
    input_objects.append(ADSP_OUT / f'{name}.o')
compile_cpp(VENDOR / 'wifi/WifiNet.cpp', ADSP_OUT / 'WifiNet.o', ('-I', str(WIFI / 'include')))
run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func', ADSP_OUT / 'WifiNet.o', ADSP_OUT / 'WifiNet.late.o'])
input_objects.append(ADSP_OUT / 'WifiNet.late.o')
compile_cpp(VENDOR / 'wifi/WifiAwdl.cpp', ADSP_OUT / 'WifiAwdl.o', ('-I', str(WIFI / 'include')))
input_objects.append(ADSP_OUT / 'WifiAwdl.o')
input_objects += [Path(line[4:]) for line in run(['python3', VENDOR.parents[1] / 'scripts/build-dragon-wifi.py', WIFI, OUT / 'wifi'], text=True).splitlines() if line.startswith('OBJ ')]
for name in ('DragonAudio', 'DragonVideo'):
    compile_cpp(VENDOR.parents[1] / f'package/{name}.cpp', ADSP_OUT / f'{name}.o', adsp_flags)
    run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func', f'--globalize-symbol=__GLOBAL__sub_I_{name}.cpp', ADSP_OUT / f'{name}.o', ADSP_OUT / f'{name}.late.o'])
    input_objects.append(ADSP_OUT / f'{name}.late.o')
# Second display: one more descendant of IOMobileFramebufferLegacy, bindings shared with the main one
ext = OUT / 'DragonDisplay.o'
compile_cpp(VENDOR.parents[1] / 'package/DragonDisplay.cpp', ext, ('-I', str(OUT), '-I', str(ROOT / 'drivers/GopFramebuffer'), '-I', str(VENDOR), *adsp_flags))
found = object_symbols(ext.read_bytes())
entries = object_vtable(ext.read_bytes(), found, '__ZTV13DragonDisplay', len(slots) + 1)
require(all(entries[:len(slots)]) and not entries[len(slots)], f'DragonDisplay: vtable of {len(slots)} entries')
for i, (name, word) in enumerate(entries[:len(slots)]):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1], f'DragonDisplay slot {i} ({name}): diversity')
    if '25IOMobileFramebufferLegacy' in name:
        require(i not in pure and bindings.setdefault(name, slots[i][0] + slide) == slots[i][0] + slide, f'DragonDisplay slot {i} ({name})')
    elif '13DragonDisplay' not in name:
        require(i < BASE and slots[i][0] not in legacy_family, f'DragonDisplay slot {i} ({name})')
unbound = {n for n, _, k in found if k == 1 and 'IOMobileFramebufferLegacy' in n} - set(bindings)
require(not unbound, f'DragonDisplay: unbound {sorted(unbound)}')
run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_DragonDisplay.cpp', ext, OUT / 'DragonDisplay.late.o'])
input_objects.append(OUT / 'DragonDisplay.late.o')
asm = OUT / 'original-bindings.S'
# Absolute symbols get no fixup: a pointer to one is neither signed nor moved. Every original function is therefore reached through
# an owned stub in kernel text (the vtable signs and moves it like any native code), whose branch lands on the original. Data
# symbols are reached through GOT entries, which keep their absolute value.
DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    target = f'{va:#x}'
    if name in DATA:
        # Reached through GOT entries: plain pointers that the emitter does not move.
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        # The absolute target lives in the other object, so the branch stays a relocation the linker resolves.
        addresses += f'.globl {name}.original\n.set {name}.original, {target}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
asm.write_text(text)
(OUT / 'original-addresses.S').write_text(addresses)
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-addresses.S', '-o', OUT / 'original-addresses.o'])
objects = [late, OUT / 'original-bindings.o', OUT / 'original-addresses.o', OUT / 'LegacyDisplayProbe.o', OUT / 'LegacyDisplaySupport27.o',
           gop_late, OUT / 'KeyStoreProbe.o', keystore / 'NativeKeyStoreEvents.late.o', *input_objects]


# Optional functions of other boards (DPU): see absent.py. The GPU functions come from build-dragon-gpu.py.
sys.path.insert(0, str(VENDOR.parents[1] / 'scripts'))
from absent import close_absent  # noqa: E402
objects.append(close_absent(objects, ['_native_' + name for name in """dpu_query_ubwc_surface dpu_retain_ubwc_companion dpu_set_scanout_slot
dpu_ubwc_companion_matches dpu_ubwc_ready""".split()] +
    ['_sheng_' + name for name in """backlight_display display_standby_notify display_standby_wait_awake dpu_vblank_arm dpu_vblank_last_abs
dpu_vblank_register gpu_note_display_wait""".split()], OUT / 'absent'))
archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, *objects])
sources = [*sorted((ROOT / 'drivers/GopFramebuffer').glob('Native*')), ROOT / 'drivers/SoftwareAES/NativeAES.cpp']
(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={str(p.relative_to(ROOT)): sha(p) for p in sources}, archive_sha256=sha(archive)), indent=2) + '\n')
print(f'{len(owned)} owned, {len(native)} native, {len(bindings)} original bindings')
