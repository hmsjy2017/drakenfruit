// SPDX-License-Identifier: GPL-2.0-only
// Adreno 690 (SC8280XP): power, GMU, SMMU, command processor and publishing for Metal.
// Memory, SMMU tables, the ring and the client interface are in drivers/Adreno740; the sequence comes from drm/msm Linux 7.0 (a6xx_gmu.c,
// a6xx_gpu.c, gpucc-sc8280xp.c), the publishing sequence from the UniXNU-sheng port (GpuPowerProbe.cpp).
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSharedPtr.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "NativeAdrenoGmuContext.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoUserClient.h"
#include "AdrenoPM4.h"
#include "AdrenoFirmware.h"
#include "AdrenoHfiStartup.h"
#include "QcomRpmh.h"
#include "DragonA690.h"

#define LOG(...) IOLog("gpu: " __VA_ARGS__)

extern "C" {
extern const uint8_t dragon_gmu_fw[], dragon_sqe_fw[], dragon_zap_fw[];
extern const uint64_t dragon_gmu_fw_size, dragon_sqe_fw_size, dragon_zap_fw_size;
vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned);
void ml_io_unmap(vm_offset_t, vm_size_t);
extern volatile uint32_t native_adreno_wc_enabled, native_adreno_cp_aperture[4], native_adreno_io_coherent, native_adreno_owned_coherent;
bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, NativeAdrenoSurfaceFenceInfo *);
bool native_adreno_ring_done_lockfree(uint32_t done[2], uint32_t *recovery_epoch);
bool native_adreno_both_rings_fences(uint32_t *sent0, uint32_t *done0, uint32_t *sent1, uint32_t *done1);
OSObject *native_legacy_surface_client(IOUserClient *root, uint32_t id);   // retained
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern void (*iokit_surface_lock_hook)(IOUserClient *, uint32_t);
IOReturn native_adreno_publish(NativeAdrenoVm *, NativeAdrenoSubmit *, NativeAdrenoRing *, const NativeAdrenoRingClock *,
                               const NativeAdrenoTimer *, const NativeAdrenoAbiDeviceInfo *, uint32_t, uint32_t);
IOService *native_adreno_published_service(void);
void native_adreno_set_restart(NativeAdrenoRestart, void *);
void native_adreno_gpu_interrupt(uint32_t status);
void native_adreno_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");
IOService *native_adreno_accelerator_allocate(void);
kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern kmod_info_t g_kernel_kmod_info;
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
int get_preemption_level(void);
}
// Strings with which the Metal plug-in reports a failure (NativeAdrenoPublish.cpp); printed with gpu-log=1.
extern "C" {
struct NativeAdrenoClientText {char name[20], text[64];};
extern NativeAdrenoClientText native_adreno_client_text[8];
extern struct NativeAdrenoMetalDiag {
    uint32_t head[29], marks_total, marks[16], tail[9];
    char opener[3][17], reader[3][17], name_reader[17], starter[3][17], report[64], report2[64];
} native_adreno_metal_diag;
extern volatile uint32_t native_legacy_swapstat[16], native_legacy_formats[10], native_legacy_swap_validation_calls, native_legacy_transfer_calls;
extern volatile uint32_t native_legacy_swap_rejected_count, native_legacy_rej_reason, native_legacy_rej_state[3], native_legacy_rej_options[3];
extern volatile uint32_t native_legacy_rej_size[2], native_legacy_pm_calls, native_legacy_pm_ordinal;
extern volatile int native_legacy_transfer_status;
}

extern "C" int dragon_cpu_temperature(void);
namespace {
enum Window {Gpu, Gmu, Rscc, Pdc, Cc, Gcc, Smmu, Windows};
constexpr struct {uint64_t phys, bytes;} kWindow[Windows] = {
    {0x03d00000, 0x40000}, {0x03d6a000, 0x34000}, {0x03de0000, 0x10000}, {0x0b290000, 0x10000},
    {0x03d90000, 0x9000}, {0x00100000, 0x90000}, {0x03da0000, 0x20000}};
constexpr uint64_t kZapPhys = 0x8bf00000, kZapBytes = 0x2000, kCmdDbPhys = 0x80860000, kCmdDbBytes = 0x20000;
constexpr uint32_t kChipId = 0x06090000, kGpuIrq = 300 + 32;
OSSharedPtr<IOMemoryMap> gMaps[Windows];
volatile uint32_t *gRegs[Windows];

uint32_t rd(Window w, uint32_t at) {return gRegs[w][at / 4];}
void wr(Window w, uint32_t at, uint32_t v) {gRegs[w][at / 4] = v; __asm__ volatile("dsb sy" ::: "memory");}
void rmw(Window w, uint32_t at, uint32_t clear, uint32_t set) {wr(w, at, (rd(w, at) & ~clear) | set);}
bool poll(Window w, uint32_t at, uint32_t mask, uint32_t want, unsigned us)
{
    for (unsigned i = 0; i <= us / 10; ++i) {
        if ((rd(w, at) & mask) == want) return true;
        IODelay(10);
    }
    return false;
}
// Offsets in words: GPU - from the start of the window, GMU - in GPU space (the GMU window starts at word 0x1a800).
uint32_t gpu(uint32_t reg) {return rd(Gpu, reg * 4);}
void gpu(uint32_t reg, uint32_t v) {wr(Gpu, reg * 4, v);}
void gpu64(uint32_t reg, uint64_t v) {gpu(reg, uint32_t(v)); gpu(reg + 1, uint32_t(v >> 32));}
constexpr uint32_t gmuAt(uint32_t reg) {return reg * 4 - 0x6a000;}
uint32_t gmu(uint32_t reg) {return rd(Gmu, gmuAt(reg));}
void gmu(uint32_t reg, uint32_t v) {wr(Gmu, gmuAt(reg), v);}

OSSharedPtr<IOMemoryMap> mapPhys(uint64_t phys, uint64_t bytes, IOOptionBits mode)
{
    IODeviceMemory *m = IODeviceMemory::withRange(phys, bytes);
    if (!m) return nullptr;
    OSSharedPtr<IOMemoryMap> map(m->map(kIOMapAnywhere | mode), OSNoRetain);
    m->release();
    return map;
}
uint64_t nowUs(void *) {uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000;}

// Clocks and CX: GPLL0 for GPUCC, PLL0/PLL1, GMU 200 MHz and HUB 200 MHz from GPLL0.
bool powerOn()
{
    wr(Gcc, 0x52000, rd(Gcc, 0x52000) | 3u << 15);
    static const uint32_t list1[] = {0x71004u, 0x71010u, 0x71020u, 0x7115cu};
    for (uint32_t branch : list1) rmw(Gcc, branch, 0, 1);
    rmw(Cc, 0x1170, 0, 1);
    rmw(Cc, 0x109c, 0, 1);
    static const uint32_t pll[][2] = {{0x18, 0x20485699}, {0x1c, 0x2261}, {0x20, 0x2a9a699c}, {0x0c, 0}, {0x10, 0x805}, {0x14, 0},
        {0x24, 0}, {0x28, 0}, {0x2c, 0x01800000}, {0x08, 0x44}};
    static const uint32_t list2[] = {0u, 0x100u};
    for (uint32_t base : list2) {
        if (rd(Cc, base) & 1) continue;
        wr(Cc, base + 0x04, base ? 0x1a : 0x1c);
        wr(Cc, base + 0x40, base ? 0x0aaa : 0xa555);
        for (const auto &w : pll) wr(Cc, base + w[0], w[1]);
        rmw(Cc, base, 1, 0);
        wr(Cc, base + 0x38, 0);
        rmw(Cc, base, 0, 4);
    }
    rmw(Cc, 0x106c, 1, 0);                        // CX GDSC
    if (!poll(Cc, 0x1540, 1u << 31, 1u << 31, 1000)) {LOG("CX did not turn on %x %x\n", rd(Cc, 0x106c), rd(Cc, 0x1540)); return false;}
    static const uint32_t rcg[][2] = {{0x1120, 6u << 8 | 2}, {0x117c, 5u << 8 | 5}};
    for (const auto &r : rcg) {
        wr(Cc, r[0] + 4, r[1]);
        rmw(Cc, r[0], 0, 1);
        if (!poll(Cc, r[0], 1, 0, 500)) {LOG("RCG %x did not switch\n", r[0]); return false;}
    }
    static const uint32_t list3[] = {0x1078u, 0x1004u, 0x1098u, 0x1178u, 0x1204u, 0x5000u, 0x107cu};
    for (uint32_t branch : list3) rmw(Cc, branch, 0, 1);
    IODelay(100);
    LOG("CX %x, GMU clk %x, HUB %x, SMMU %x\n", rd(Cc, 0x1540), rd(Cc, 0x1098), rd(Cc, 0x1204), rd(Cc, 0x5000));
    return !(rd(Cc, 0x1098) >> 31) && !(rd(Cc, 0x1204) >> 31);
}

// Global SMMU-500 reset after CX is on: there are no foreign streams, an unmatched stream is an error.
bool smmuReset()
{
    const uint32_t id0 = rd(Smmu, 0x20), id1 = rd(Smmu, 0x24), slots = id0 & 0xff, banks = id1 & 0xff;
    LOG("SMMU id %x %x %x, CR0 %x ACR %x\n", id0, id1, rd(Smmu, 0x28), rd(Smmu, 0), rd(Smmu, 0x10));
    if (!slots || !banks || id1 >> 31) return false;
    const uint32_t contexts = 0x1000u << (((id1 >> 28) & 7) + 1);
    wr(Smmu, 0x48, rd(Smmu, 0x48));
    for (uint32_t i = 0; i < slots; ++i) {wr(Smmu, 0x800 + 4 * i, 0); wr(Smmu, 0xc00 + 4 * i, 2u << 16);}
    rmw(Smmu, 0x10, 1u << 26, 1u << 8 | 1u << 10);
    for (uint32_t i = 0; i < banks && contexts + (i + 1) * 0x1000 <= kWindow[Smmu].bytes; ++i) {
        const uint32_t bank = contexts + i * 0x1000;
        wr(Smmu, bank, 0);
        wr(Smmu, bank + 0x58, ~0u);
        rmw(Smmu, bank + 4, 2, 0);                // no prefetch (errata 841119/826419)
    }
    wr(Smmu, 0x6c, ~0u);
    wr(Smmu, 0x68, ~0u);
    wr(Smmu, 0x70, ~0u);
    if (!poll(Smmu, 0x74, 1, 0, 100000)) {LOG("SMMU: TLB did not flush\n"); return false;}
    uint32_t cr0 = rd(Smmu, 0) & ~(1u | 1u << 13 | 3u << 14);
    cr0 |= 1u << 1 | 1u << 2 | 1u << 4 | 1u << 5 | 1u << 10 | 1u << 11 | 1u << 12 | (id0 >> 8 & 1) << 3;
    wr(Smmu, 0, cr0);
    LOG("SMMU CR0 %x (%u streams, %u banks))\n", rd(Smmu, 0), slots, banks);
    return true;
}
NativeAdrenoGmuContextReport gGmuReport, gGpuReport;
bool contextOk(const char *name, IOReturn status, const NativeAdrenoGmuContextReport &r)
{
    LOG("context %s: %x step %u, program %u/%u, streams %u/%u, sctlr %x tcr %x\n", name, status, r.step, r.program_status, r.program_phase,
        r.route_status, r.route_phase, r.image.sctlr, r.image.tcr);
    return !status;
}

// HFI and GMU cold start.
AdrenoHfi gHfi;
AdrenoHfiStartup gStartupState;
AdrenoHfiStartupConfig gStartup;
OSSharedPtr<IOMemoryMap> gPayloadMaps[5];
constexpr uint32_t kSysReset = 0x1f800, kG2hClear = 0x1f991, kG2hInfo = 0x1f992, kG2hMask = 0x1f993, kH2gSet = 0x1f994;
int hfiNotify(void *) {__asm__ volatile("dsb sy" ::: "memory"); gmu(kH2gSet, 1); return 0;}
int hfiNow(void *, uint64_t *us) {*us = nowUs(nullptr); return 0;}
int hfiWait(void *, unsigned us) {IODelay(us); return 0;}
int hfiWaitOnce(void *) {IODelay(100); return 0;}
int hfiHealth(void *) {return (gmu(0x23b05) & 0x29) || (gmu(kG2hInfo) & 1u << 23);}

// Rail votes: indexes of the primary and secondary rail for the operating point level (cmd-db).
uint32_t arcVote(const QcomRpmhResource &first, const QcomRpmhResource &second, uint32_t level)
{
    uint32_t a = 0, b = 0;
    qcom_rpmh_level_index(&first, level, &a);
    qcom_rpmh_level_index(&second, level, &b);
    return uint32_t(first.levels[a]) << 16 | b << 8 | a;
}
// Full speed of DDR and the system cache: without a vote from the CPU the AOP keeps it low (copying is half as fast as in Linux).
void vote(const uint32_t *address, const uint32_t *value, unsigned commands)
{
    auto rsc = mapPhys(0x18220000, 0x10000, kIOMapInhibitCache);
    if (!rsc) return;
    volatile uint32_t *drv = reinterpret_cast<volatile uint32_t *>(rsc->getVirtualAddress()), *tcs = drv + 0xd00 / 4;
    const QcomRscLayout l = qcom_rsc_layout(drv[0]);
    QcomRpmhWrite w[32];
    const unsigned count = qcom_rpmh_active_request(&l, 0, address, value, commands, w, 32);
    for (unsigned i = 0; i < count; ++i) {tcs[w[i].offset / 4] = w[i].value; __asm__ volatile("dsb sy");}
    unsigned us = 0;
    for (; us < 10000 && !(tcs[l.irq_status / 4] & 1); us += 10) IODelay(10);
    if (us >= 10000) LOG("no reply to the vote for %x, DRV %x\n", address[0], drv[0]);
    for (unsigned i = 0, n = qcom_rpmh_finish(&l, 0, w, 32); i < n; ++i) tcs[w[i].offset / 4] = w[i].value;
}

// Finds resources in the command database of the power controller.
bool resources(const char *const *names, QcomRpmhResource *out, unsigned count)
{
    auto map = mapPhys(kCmdDbPhys, kCmdDbBytes, kIOMapInhibitCache);
    uint8_t *db = map ? static_cast<uint8_t *>(IOMallocData(kCmdDbBytes)) : nullptr;
    if (!db) return false;
    const volatile uint32_t *from = reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress());
    for (size_t i = 0; i < kCmdDbBytes / 4; ++i) reinterpret_cast<uint32_t *>(db)[i] = from[i];
    int bad = 0;
    for (unsigned i = 0; i < count; ++i) bad |= qcom_cmd_db_find(db, kCmdDbBytes, names[i], out + i);
    IOFreeData(db, kCmdDbBytes);
    if (bad) LOG("cmd-db not parsed\n");
    return !bad;
}

bool votes()
{
    static const uint32_t gpuOpp[][2] = {{0, 0}, {270, 0x40}, {410, 0x80}, {500, 0xc0}, {547, 0xe0}, {606, 0x100}, {640, 0x140},
        {655, 0x180}, {690, 0x1a0}}, gmuOpp[][2] = {{0, 0}, {200, 0x30}, {500, 0x80}};
    static const char *const names[] = {"gfx.lvl", "mx.lvl", "cx.lvl", "MC0", "SH0", "ACV", "CN0"};
    QcomRpmhResource found[7];
    if (!resources(names, found, 7)) return false;
    const QcomRpmhResource &gfx = found[0], &mx = found[1], &cx = found[2], &mc0 = found[3], &sh0 = found[4], &acv = found[5], &cn0 = found[6];
    const uint32_t memory[3] = {mc0.address, sh0.address, acv.address}, full[3] = {0x6fffffff, 0x6fffffff, 0x60000000 | 8u << 14 | 8};
    vote(memory, full, 3);                            // MC0 and SH0 at maximum, ACV: mask 8
    AdrenoHfiStartupConfig &c = gStartup;
    c.gpu_count = sizeof gpuOpp / sizeof *gpuOpp;
    c.gmu_count = sizeof gmuOpp / sizeof *gmuOpp;
    for (unsigned i = 0; i < c.gpu_count; ++i) c.gpu[i] = {gpuOpp[i][0] * 1000000ull, i ? arcVote(gfx, mx, gpuOpp[i][1]) : 0};
    for (unsigned i = 0; i < c.gmu_count; ++i) c.gmu[i] = {gmuOpp[i][0] * 1000000ull, i ? arcVote(cx, mx, gmuOpp[i][1]) : 0};
    // As in a690_build_bw_table: only the bus-off level, CNOC is a constant vote.
    c.bandwidth_count = c.cnoc_count = 1;
    c.ddr_count = 3;
    c.cnoc_wait_mask = c.ddr_wait_mask = 1;
    c.cnoc_addresses[0] = cn0.address;
    c.cnoc_data[0][0] = 0x40000000;
    c.cnoc_data[1][0] = 0x60000001;
    c.ddr_addresses[0] = sh0.address;
    c.ddr_addresses[1] = mc0.address;
    c.ddr_addresses[2] = acv.address;
    for (unsigned i = 0; i < 3; ++i) c.ddr_data[0][i] = 0x40000000;
    return AdrenoHfiStartupValidate(&c) == AdrenoHfiStartupSuccess;
}

bool gmuStart()
{
    NativeAdrenoGmuPayload memory[5];                 // icache (and dcache), dummy, debug, log, hfi
    if (NativeAdrenoGmuContextPayloads(memory)) return false;
    volatile uint32_t *cpu[5];
    for (unsigned i = 0; i < 5; ++i) {
        gPayloadMaps[i] = mapPhys(memory[i].physical, memory[i].bytes, kIOMapWriteCombineCache);
        if (!gPayloadMaps[i]) return false;
        cpu[i] = reinterpret_cast<volatile uint32_t *>(gPayloadMaps[i]->getVirtualAddress());
        if (i < 4) for (size_t k = 0; k < memory[i].bytes / 4; ++k) cpu[i][k] = 0;
    }
    if (AdrenoHfiInitializeStopped(&gHfi, cpu[4], memory[4].bytes, memory[4].iova, nullptr, hfiNotify) != AdrenoHfiSuccess) return false;
    // RSCC and PDC (a6xx_gmu_rpmh_init, a650 family: the PDC sequence is kept by AOP).
    static const uint32_t rscc[][2] = {{0x04, 1u << 24}, {0x0b, 1}, {0x0e, 0}, {0x0d, 0}, {0x10, 0}, {0x0f, 0}, {0x12, 0x80000000}, {0x11, 0},
        {0x100, 0}, {0x08, 0x4520}, {0x09, 0x4510}, {0x0a, 0x4514},
        {0x180, 0xeaaae5a0}, {0x181, 0xe1a1ebab}, {0x182, 0xa2e0a581}, {0x183, 0xecac82e2}, {0x184, 0x0020edad}};
    for (const auto &r : rscc) wr(Rscc, r[0] * 4, r[1]);
    wr(Pdc, 0x1148 * 4, 0);
    wr(Pdc, 0x1140 * 4, 0x80000001);
    gmu(0x23b04, ~0u);
    gmu(0x23b06, ~0x29u);
    gmu(0x1f8f1, 1);
    gmu(0x1f8f0, 1);
    gmu(0x1f9cc, 1);                                  // retention of TCM
    const AdrenoFirmwareRegion regions[] = {{0, 0x4000, 1}, {0x4000, 0xffc000, 2}, {0x10004000, 0x4000, 3}, {0x60000000, 0x4000, 4}};
    AdrenoFirmwareBlock blocks[32];
    size_t count = 0;
    if (AdrenoFirmwarePlanGmu(dragon_gmu_fw, dragon_gmu_fw_size, regions, 4, blocks, 32, &count) != AdrenoFirmwareSuccess) {
        LOG("GMU firmware not parsed\n");
        return false;
    }
    for (size_t i = 0; i < count; ++i) for (uint32_t at = 0; at < blocks[i].bytes; at += 4) {
        const AdrenoFirmwareBlock &b = blocks[i];
        uint32_t word;
        memcpy(&word, dragon_gmu_fw + b.payload_offset + at, 4);
        switch (b.region_identifier) {
        case 1: gmu(0x1b400 + (b.address + at) / 4, word); break;
        case 2: cpu[0][(b.address - 0x4000 + at) / 4] = word; break;
        case 3: gmu(0x1c400 + (b.address - 0x10004000 + at) / 4, word); break;
        case 4: cpu[1][(b.address - 0x60000000 + at) / 4] = word; break;
        }
    }
    gmu(0x1f81c, 0);
    gmu(0x1f801, 2);
    gmu(0x1f985, uint32_t(memory[4].iova));
    gmu(0x1f984, 1);
    gmu(0x23b11, 1u << 31 | 0xau << 18 | 0xa0);
    gmu(0x1f82d, 0x4052);
    gmu(0x1f982, kChipId);
    gmu(0x1f900, uint32_t(memory[3].iova) | 3);
    for (unsigned i = 0; i < 4; ++i) gpu(0x3c03 + i, 0x71620);
    gmu(0x1f40f, 1);
    gmu(0x1f400, 1);
    gmu(0x1f401, 1);
    gmu(0x1f8c0, 0x9c40400);
    rmw(Gmu, gmuAt(0x1f8e8), 0, 0xf11);
    const uint32_t version = gmu(0x1c400 + 0xff8), fresh = version <= 0x20010004;
    gmu(kSysReset, 1);
    gmu(0x1f901, 0);
    gmu(kSysReset, 0);
    const bool booted = poll(Gmu, gmuAt(0x1f81c), fresh ? ~0u : 0x1ff, fresh ? 0xbabeface : 0x100, 20000);
    LOG("GMU %x: start %x, AO %x, CM3 %x\n", version, gmu(0x1f81c), gmu(0x23b05), gmu(kG2hInfo));
    if (!booted) return false;
    gmu(0x1f986, 1);
    if (!poll(Gmu, gmuAt(0x1f980), 1, 1, 20000)) {LOG("HFI not ready %x\n", gmu(0x1f980)); return false;}
    static const AdrenoHfiStartupServices services = {nullptr, hfiNow, hfiWait, hfiHealth, 1000, 100, 100000, 2000000};
    AdrenoHfiStartupResult r;
    const AdrenoHfiStartupStatus status = AdrenoHfiStartupRun(&gStartupState, &gHfi, &gStartup, &services, &r);
    LOG("HFI %u: stage %u, acknowledged %x, error %x, exchange %u, AO %x\n", status, r.stage, r.acknowledged_stages, r.firmware_error, r.transport_status,
        gmu(0x23b05));
    return status == AdrenoHfiStartupSuccess;
}
bool perfVote(uint32_t level)
{
    const uint32_t vote[3] = {1, level, 0};
    uint32_t out[16], error = 0;
    size_t count = 0;
    const AdrenoHfiStatus s = AdrenoHfiExchange(&gHfi, 30, vote, 3, 1000, hfiWaitOnce, out, 16, &count, &error);
    if (s || error) LOG("vote %u: %u/%x\n", level, s, error);
    return !s && !error;
}
constexpr unsigned kCruise = 4, kTop = 8;   // 547 and 690 MHz
bool gxOn()
{
    gmu(kG2hClear, ~0u);
    gmu(kG2hMask, ~(1u << 23));
    unsigned level = kCruise;
    PE_parse_boot_argn("gpu-level", &level, sizeof level);
    if (!level || level >= gStartup.gpu_count || !perfVote(level)) return false;
    // GMU_OOB_GPU_SET: until the request is dropped, the GMU keeps GX on.
    gmu(kH2gSet, 1u << 30);
    const bool ack = poll(Gmu, gmuAt(kG2hInfo), 1u << 31, 1u << 31, 20000);
    gmu(kG2hClear, 1u << 31);
    const uint32_t gx = gmu(0x1f8d0);
    LOG("GX: acknowledge %u, state %x, GDSC %x, level %u\n", ack, gx, rd(Cc, 0x100c), level);
    return ack && !(gx & 0xc0);
}

// Command processor.
NativeAdrenoGpuBuffer gBuffers[GpuBufferCount];
OSSharedPtr<IOMemoryMap> gBufferMaps[GpuBufferCount];
volatile uint32_t *gCpu[GpuBufferCount];
NativeAdrenoRing gRing;
NativeAdrenoTimer gTimer;
bool gSecureLeft;
volatile uint32_t gIrqs;
constexpr uint32_t kIntMask = 0x03d0e242;
constexpr uint64_t kTrapBase = 0x1fffffffff000ull;

int ringWrite(void *, uint32_t reg, uint32_t v) {gpu(reg, v); return 0;}
int ringRead(void *, uint32_t reg, uint32_t *v) {*v = gpu(reg); return 0;}
int ringBarrier(void *) {__asm__ volatile("dsb sy" ::: "memory"); return 0;}
int ringPublish(void *, const volatile uint32_t *, size_t) {return ringBarrier(nullptr);}
int ringAcquire(void *, volatile uint32_t *, size_t) {return ringBarrier(nullptr);}
int ringIdle(void *)
{
    if (gIrqs && ml_get_interrupts_enabled() && !get_preemption_level()) {
        assert_wait_timeout(event_t(&gIrqs), THREAD_UNINT, 1000, NSEC_PER_USEC);
        thread_block(THREAD_CONTINUE_NULL);
    } else IODelay(20);
    return 0;
}
const NativeAdrenoRingClock kClock = {nullptr, nowUs, ringIdle};

void hwInit()
{
    gpu(0x3c45, 0); (void)gpu(0x3c45);                // GBIF_HALT
    gpu(0x0016, 0); (void)gpu(0x0016);
    gpu(0xf803, 0);
    gpu64(0xf800, 0);
    gpu(0xf802, 0);
    static const uint32_t list4[] = {0x0842u, 0x0c01u, 0x8601u, 0x8e05u, 0x9e01u, 0xbe05u, 0xa601u, 0x9601u, 0x0e00u, 0xae01u, 0xb601u, 0xf810u};
    for (uint32_t reg : list4)
        gpu(reg, 1);                                  // 64-bit addresses in all blocks
    gmu(0x23b09, 0x00020200);
    gmu(0x23b0a, 0x10111);
    gmu(0x23b0b, 0x5555);
    if (gpu(0x00ae) != 0x8aa8aa82) {
        rmw(Gmu, gmuAt(0x1a880), 1, 0);
        for (const auto &r : kA690Hwcg) gpu(r[0], r[1]);
        rmw(Gmu, gmuAt(0x1a880), 0, 1);
        gpu(0x00ae, 0x8aa8aa82);
    }
    gpu(0x0011, 3);
    gpu(0x050b, ~0u);
    gpu64(0x0e05, kTrapBase + 0xfc0);
    gpu64(0x0e09, kTrapBase);
    gpu64(0x0e07, kTrapBase);
    gpu(0x0e18, 0x804);
    gpu(0x0e17, 4);
    gpu(0x08c2, 0x02000140);
    gpu(0x08c1, 0x8040362c);
    gpu(0x0b34, 0x20);
    gpu(0x08c3, 128);
    gpu(0x9e00, 0x00800200);
    gpu(0x098d, 1);
    gpu(0x0500, 1);
    gpu(0x08d0, 0);
    gpu(0x8e08, 1u << 11 | 1u << 4 | 3u << 1);        // UBWC 4.0, highest bank bit 16
    gpu(0xb604, 3u << 1);
    gpu(0xae02, 2u << 4 | 3u << 1);
    gpu(0x0e01, 3u << 21);
    gpu(0x0534, 1);
    gpu(0x001f, 1u << 30 | 0x4fffff);
    gpu(0x0e19, 1u << 7 | 1);
    static const uint32_t bicubic[] = {0, 0x3fe05ff4, 0x3fa0ebee, 0x3f5193ed, 0x3f0243f0};
    for (unsigned i = 0; i < 5; ++i) gpu(0xb608 + i, bicubic[i]);
    gmu(0x23b0e, 0xff000000);
    rmw(Gmu, gmuAt(0x1f841), 0xff, 1u << 5);
    gmu(0x1f840, 1);
    gpu(0x084f, 0xb);
    constexpr unsigned protect = sizeof kA690Protect / sizeof *kA690Protect;
    for (unsigned i = 0; i + 1 < protect; ++i) gpu(0x0850 + i, kA690Protect[i]);
    gpu(0x0850 + 47, kA690Protect[protect - 1]);
    gpu(0x0841, 0x28801);
    gpu(0x0011, 0);
    gpu(0x0e3c, 0x90);
    gpu(0x0844, 0x6e);
    gpu(0x0038, kIntMask);
    gpu64(0x0830, gBuffers[0].iova);
}
void cpState(const char *what)
{
    const uint32_t bank0 = 0x1000u << (((rd(Smmu, 0x24) >> 28) & 7) + 1);
    LOG("%s: RBBM %x INT %x CP %x/%x RPTR %x WPTR %x shadow %x marker %x, SMMU FSR %x FAR %x%08x FSYNR %x GFSR %x\n", what, gpu(0x0210), gpu(0x0201),
        gpu(0x0821), gpu(0x0824), gpu(0x0806), gpu(0x0807), gCpu[2][0], gCpu[2][1], rd(Smmu, bank0 + 0x58), rd(Smmu, bank0 + 0x64),
        rd(Smmu, bank0 + 0x60), rd(Smmu, bank0 + 0x68), rd(Smmu, 0x48));
}
bool run(const uint32_t *words, size_t count, const char *what)
{
    uint32_t fence = 0, seen = 0;
    const bool ok = !gRing.submit(words, count, &fence) && gRing.wait(fence, &kClock, 500000, &seen) == NativeAdrenoRingFenceComplete;
    if (!ok) cpState(what);
    return ok;
}
IOReturn cpInitWords(uint32_t (&words)[9])
{
    memset(words, 0, sizeof words);
    if (AdrenoPM4Type7(0x48, 8, &words[0]) != AdrenoPM4Success) return kIOReturnInternalError;
    words[1] = 0x2f;
    words[2] = 3;
    words[3] = 0x20000000;
    return kIOReturnSuccess;
}

struct ScmResult {int64_t status; uint64_t value;};
ScmResult scm(uint32_t fn, uint64_t info, uint64_t a, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0)
{
    uint64_t first = fn, resume = 0;
    for (unsigned tries = 0; tries < 10000; ++tries) {
        register uint64_t x0 asm("x0") = first, x1 asm("x1") = info, x2 asm("x2") = a, x3 asm("x3") = b, x4 asm("x4") = c, x5 asm("x5") = d;
        register uint64_t x6 asm("x6") = resume, x7 asm("x7") = 0;
        asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
        if (x0 == 1) {first = 1; resume = x6; continue;}
        if (int64_t(x0) == -12) {first = fn; resume = 0; IOSleep(30); continue;}
        return {int64_t(x0), x1};
    }
    return {-1000, 0};
}
constexpr uint32_t sip(uint32_t service, uint32_t command) {return 0x42000000u | service << 8 | command;}

// Zap-shader (PAS 13) takes the GPU out of secure mode: it is verified and started by TrustZone.
NativeAdrenoMemory gZapMetadata;
bool loadZap()
{
    const uint8_t *fw = dragon_zap_fw;
    const uint64_t size = dragon_zap_fw_size;
    auto u32 = [&](uint64_t at) {uint32_t v; memcpy(&v, fw + at, 4); return v;};
    if (size < 52 || u32(0) != 0x464c457f || fw[4] != 1) return false;
    const uint32_t headers = u32(28), count = u32(44) & 0xffff;
    if ((u32(40) >> 16) != 32 || count < 2 || count > 16 || headers + uint64_t(count) * 32 > size) return false;
    auto ph = [&](unsigned i, unsigned field) {return u32(headers + i * 32 + field * 4);};   // type off va pa filesz memsz flags
    auto loadable = [&](unsigned i) {return ph(i, 0) == 1 && (ph(i, 6) >> 24 & 7) != 2 && ph(i, 5);};
    unsigned hash = 0;
    uint64_t low = ~0ull, high = 0;
    bool relocate = false;
    for (unsigned i = 0; i < count; ++i) {
        if (i && !hash && (ph(i, 6) >> 24 & 7) == 2) hash = i;
        if (!loadable(i)) continue;
        relocate |= ph(i, 6) >> 27 & 1;
        low = IOMin(low, uint64_t(ph(i, 3)));
        high = IOMax(high, (uint64_t(ph(i, 3)) + ph(i, 5) + 0xfff) & ~0xfffull);
    }
    const uint64_t head = ph(0, 4), hashAt = ph(hash, 1), hashBytes = ph(hash, 4);
    if (!hash || low >= high || high - low > kZapBytes || head > size || hashAt + hashBytes > size || head + hashBytes > PAGE_SIZE) return false;
    if (gZapMetadata.allocate(PAGE_SIZE, 40, true, PAGE_SIZE) || gZapMetadata.spanCount() != 1) return false;
    uint8_t *meta = static_cast<uint8_t *>(gZapMetadata.mapping());
    memcpy(meta, fw, head);
    memcpy(meta + head, fw + hashAt, hashBytes);
    if (gZapMetadata.publishForDevice(0, PAGE_SIZE, true)) return false;
    ScmResult r = scm(sip(2, 1), 2 | 2u << 6, 13, gZapMetadata.spans()[0].physical);
    if (r.status || r.value) {LOG("zap: init_image %lld/%llx\n", r.status, r.value); return false;}
    if (relocate) {
        r = scm(sip(2, 2), 3, 13, kZapPhys, high - low);
        if (r.status || r.value) {LOG("zap: mem_setup %lld/%llx\n", r.status, r.value); return false;}
    }
    {
        auto map = mapPhys(kZapPhys, PAGE_SIZE, kIOMapWriteCombineCache);
        if (!map) return false;
        volatile uint8_t *to = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        for (unsigned i = 0; i < count; ++i) {
            if (!loadable(i)) continue;
            const uint64_t at = ph(i, 3) - (relocate ? low : kZapPhys), file = ph(i, 1), bytes = ph(i, 4), total = ph(i, 5);
            if (at + total > kZapBytes || bytes > total || file + bytes > size) return false;
            for (uint64_t b = 0; b < total; ++b) to[at + b] = b < bytes ? fw[file + b] : 0;
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }
    r = scm(sip(2, 5), 1, 13);
    LOG("zap: auth %lld/%llx\n", r.status, r.value);
    return !r.status && !r.value;
}

void gpuInterrupt(void *)
{
    const uint32_t status = gpu(0x0201);
    if (status) gpu(0x0037, status);
    gIrqs = gIrqs + 1;
    if (status & kIntMask & ~(7u << 13 | 1u << 20)) {
        static unsigned logged;
        if (logged < 8) {++logged; LOG("interrupt %x: CP %x/%x RBBM %x\n", status, gpu(0x0821), gpu(0x0824), gpu(0x0210));}
        else gpu(0x0038, 1u << 20);
    }
    native_adreno_gpu_interrupt(status);
    thread_wakeup(event_t(&gIrqs));
}

bool cpStart()
{
    if (!contextOk("GPU", NativeAdrenoGpuContextBringup(reinterpret_cast<volatile uint8_t *>(gRegs[Smmu]), kWindow[Smmu].bytes, 0, 2, 0, 0, 1, 1,
                                                        nullptr, &gGpuReport), gGpuReport)) return false;
    if (NativeAdrenoGpuContextBuffers(gBuffers)) return false;
    for (unsigned i = 0; i < GpuBufferCount; ++i) {
        gBufferMaps[i] = mapPhys(gBuffers[i].physical, gBuffers[i].bytes, kIOMapWriteCombineCache);
        if (!gBufferMaps[i]) return false;
        gCpu[i] = reinterpret_cast<volatile uint32_t *>(gBufferMaps[i]->getVirtualAddress());
    }
    if (dragon_sqe_fw_size - 4 > gBuffers[0].bytes) return false;
    for (uint64_t at = 4; at < dragon_sqe_fw_size; at += 4) {
        uint32_t word;
        memcpy(&word, dragon_sqe_fw + at, 4);
        gCpu[0][at / 4 - 1] = word;
    }
    hwInit();
    gmu(0x23b14, 7);
    gmu(0x23b10, 0);
    static const NativeAdrenoRingIo io = {nullptr, ringWrite, ringRead, ringBarrier, nullptr, nullptr};
    static const NativeAdrenoRingCache cache = {nullptr, ringPublish, ringAcquire};
    const IOReturn attached = gRing.attach(&io, &cache, const_cast<uint32_t *>(gCpu[1]), gBuffers[1].bytes, gBuffers[1].iova,
                                           const_cast<uint32_t *>(gCpu[2]), gBuffers[2].bytes, gBuffers[2].iova);
    if (attached) {LOG("ring %x\n", attached); return false;}
    gpu(0x0808, 1);                                   // start of SQE
    uint32_t init[9];
    if (cpInitWords(init) || !run(init, 9, "CP_ME_INIT")) return false;
    uint32_t words[4] = {};
    gCpu[4][0] = 0;
    AdrenoPM4Type7(0x3d, 3, &words[0]);
    words[1] = uint32_t(gBuffers[4].iova); words[2] = uint32_t(gBuffers[4].iova >> 32); words[3] = kChipId;
    if (!run(words, 4, "CP_MEM_WRITE") || gCpu[4][0] != kChipId) return false;
    if (!loadZap()) return false;
    AdrenoPM4Type7(0x66, 1, &words[0]);
    words[1] = 0;
    if (!run(words, 2, "CP_SET_SECURE_MODE")) return false;
    gSecureLeft = true;
    uint32_t readback = 0;
    uint64_t router = 0;
    const IOReturn irq = armcpu_spi_attach(kGpuIrq, false, gpuInterrupt, nullptr, &readback, &router);
    AdrenoPM4Type7(0x10, 0, &words[0]);
    const bool nop = run(words, 1, "CP_NOP");
    IOSleep(5);
    LOG("CP works; interrupt %x, received %u\n", irq, gIrqs);
    return nop;
}
// a6xx_recover: GPU core reset under a running GMU and reinitialization of the CP.
IOReturn restart(void *, NativeAdrenoRing *ring, uint32_t completed)
{
    if (!ring) return kIOReturnBadArgument;
    cpState("restart");
    gpu(0x0808, 3);
    IOReturn status = ring->busHalt(true, 1000000);
    if (status) return status;
    gpu(0x0043, 1); (void)gpu(0x0043); IODelay(100);
    gpu(0x0043, 0); (void)gpu(0x0043); IODelay(100);
    hwInit();
    if ((status = ring->restart(completed))) return status;
    gpu(0x0808, 1);
    const NativeAdrenoRingClock clock = {nullptr, nowUs, nullptr};
    uint32_t init[9];
    if ((status = cpInitWords(init)) || (status = ring->submitUnfenced(init, 9)) || (status = ring->idle(&clock, 1000000))) return status;
    if (gSecureLeft) {
        uint32_t words[2] = {};
        AdrenoPM4Type7(0x66, 1, &words[0]);
        if ((status = ring->submitUnfenced(words, 2)) || (status = ring->idle(&clock, 1000000))) return status;
    }
    return kIOReturnSuccess;
}

NativeAdrenoAbiDeviceInfo gInfo = {kChipId, 4u << 20, 0, kTrapBase, GpuClientVaStart, 0, 16, 6, 1, 4, NativeAdrenoDeviceClientIova, 0};
int timerRead(void *, uint32_t reg, uint32_t *v) {*v = gpu(reg); return 0;}
const NativeAdrenoTimeIo kTimerIo = {nullptr, timerRead};

// Whether the GPU sees CPU caches: copies a page whose new values are only in the cache over one the CPU has read.
void coherenceTest(NativeAdrenoVm *vm)
{
    constexpr uint64_t iova = 0x18000000;
    constexpr unsigned words = 1024;
    uint32_t *buf = static_cast<uint32_t *>(IOMallocAligned(PAGE_SIZE, PAGE_SIZE));
    if (!buf) return;
    volatile uint32_t *src = buf, *dst = buf + words;
    NativeAdrenoMemory mem;
    uint64_t handle = 0;
    unsigned dirty = 0, copied = 0;
    for (unsigned i = 0; i < words; ++i) {src[i] = i; dst[i] = 0;}
    IOReturn status = mem.importTask(kernel_task, uint64_t(uintptr_t(buf)), PAGE_SIZE, 40, PAGE_SIZE);
    if (!status) status = vm->map(&mem, 0, iova, 3, 1, 3, &handle);
    if (!status) status = NativeAdrenoMaintainOwnedPages(buf, PAGE_SIZE, NativeAdrenoCleanInvalidate);
    const vm_offset_t dram = status ? 0 : ml_io_map_unmappable(mem.spans()[0].physical, PAGE_SIZE, 7 /* VM_WIMG_IO */);
    if (dram) {
        for (unsigned i = 0; i < words; ++i) {src[i] = ~i; copied += dst[i];}
        __asm__ volatile("dsb sy" ::: "memory");
        const volatile uint32_t *old = reinterpret_cast<const volatile uint32_t *>(dram);
        for (unsigned i = 0; i < words; ++i) dirty += old[i] == i;
        ml_io_unmap(dram, PAGE_SIZE);
        uint32_t copy[7] = {0, words, uint32_t(iova), uint32_t(iova >> 32), uint32_t(iova + words * 4), uint32_t((iova + words * 4) >> 32), 0};
        AdrenoPM4Type7(0x75, 5, &copy[0]);
        AdrenoPM4Type7(0x12, 0, &copy[6]);
        if (run(copy, 7, "CP_MEMCPY")) for (unsigned i = 0; i < words; ++i) copied += dst[i] == ~i;
    }
    const bool shared = dirty > words / 2 && copied == words;
    native_adreno_io_coherent = shared;
    native_adreno_owned_coherent = shared;
    LOG("shared cache: %x, only in cache %u, copied %u of %u\n", status, dirty, copied, words);
    if (handle) (void)vm->unmap(handle);
    (void)NativeAdrenoMaintainOwnedPages(buf, PAGE_SIZE, NativeAdrenoCleanInvalidate);
    (void)mem.release();
    IOFreeAligned(buf, PAGE_SIZE);
}

// Metal promises that IOSurfaceLock waits for the scheduled GPU writes of the surface: CoreGraphics and WebKit read canvases that way.
// XNU calls this before the lock trap of IOSurfaceRootUserClient.
void surfaceLock(IOUserClient *root, uint32_t id)
{
    uint32_t done[2], sent[2], epoch;
    if (!native_adreno_both_rings_fences(&sent[0], &done[0], &sent[1], &done[1]) || (done[0] == sent[0] && done[1] == sent[1])) return;
    uint64_t pages[3] = {};
    OSObject *surface = nullptr;
    NativeAdrenoSurfaceFenceInfo info = {};
    OSObject *client = native_legacy_surface_client(root, id);
    if (!client) return;
    memcpy(&surface, reinterpret_cast<const char *>(client) + 0x40, sizeof(surface));
    if (surface) __asm__("xpacd %0" : "+r"(surface));   // the field is signed
    IOMemoryDescriptor *memory = surface ? native_legacy_surface_descriptor(surface) : nullptr;
    if (memory && memory->getLength() >= PAGE_SIZE && memory->prepare() == kIOReturnSuccess) {
        const uint64_t bytes = memory->getLength(), offsets[3] = {0, (bytes / 2) & ~4095ull, (bytes - 4096) & ~4095ull};
        for (unsigned i = 0; i < 3; ++i) {IOByteCount length = 0; pages[i] = memory->getPhysicalSegment(offsets[i], &length, kIOMemoryMapperNone);}
        (void)memory->complete();
    }
    client->release();
    if (!pages[0]) return;
    auto pause = [] {assert_wait_timeout(&gInfo, THREAD_UNINT, 50, NSEC_PER_USEC); (void)thread_block(THREAD_CONTINUE_NULL);};
    for (unsigned i = 0; !native_adreno_surface_fence(pages[0], pages[1], pages[2], &info); ++i) {
        if (info.detail_state != 1 || i == 200) return;   // 1: the lock was busy
        pause();
    }
    for (unsigned i = 0; i < 20000 && native_adreno_ring_done_lockfree(done, &epoch) && epoch == info.recovery_epoch; ++i) {
        bool pending = false;
        for (unsigned r = 0; r < 2; ++r) pending |= info.surf_target[r] && int32_t(done[r] - info.surf_target[r]) < 0;
        if (!pending) return;
        pause();
    }
}

bool publish()
{
    NativeAdrenoSubmit *submit = new NativeAdrenoSubmit;
    NativeAdrenoVm *vm = NativeAdrenoGpuContextVm();
    if (!submit || !vm || submit->attach(vm, &gRing)) return false;
    const IOReturn timer = gTimer.attach(&kTimerIo, NativeAdrenoTimeCp);
    native_adreno_wc_enabled = 1;
    coherenceTest(vm);
    iokit_surface_lock_hook = surfaceLock;
    // Without this TrustZone permission the CP cannot change process page tables by itself (CP_SMMU_TABLE_UPDATE).
    const ScmResult available = scm(sip(6, 1), 1, 0x02000c1b);
    native_adreno_cp_aperture[0] = available.status ? 0 : uint32_t(available.value);
    native_adreno_cp_aperture[1] = native_adreno_cp_aperture[0] ?
        uint32_t(scm(sip(0xc, 0x1b), 4, 0xffff0000u, 0xffffffffu, 0xffffffffu, 0xffffffffu).status) : 0xffffffffu;
    native_adreno_set_restart(restart, nullptr);
    const unsigned bits = NativeAdrenoGpuContextInputBits();
    gInfo.va_size = (1ull << bits) - GpuClientVaStart;
    const IOReturn status = native_adreno_publish(vm, submit, &gRing, &kClock, timer ? nullptr : &gTimer, &gInfo, bits, 40);
    LOG("service %x, aperture %x/%x, addresses %u bits\n", status, native_adreno_cp_aperture[0], native_adreno_cp_aperture[1], bits);
    return !status;
}
// Metal looks for descendants of IOAccelerator; that class is in IOGraphicsFamily, so ours is registered after the family is loaded.
bool publishMetal()
{
    const kern_return_t kext = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
    const OSSymbol *name = OSSymbol::withCString("IOAccelerator");
    const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    void *handle = parent && parent->getClassSize() == 136 ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
    if (!handle) {LOG("IOAccelerator not found: %x\n", kext); return false;}
    native_adreno_accelerator_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) return false;
    IOService *accelerator = native_adreno_accelerator_allocate();
    if (!accelerator || !accelerator->init()) return false;
    accelerator->setProperty("MetalPluginName", "NativeAdrenoMetal");
    accelerator->setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
    accelerator->setProperty("NativeSandboxGrantProcess", "*");
    accelerator->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
    accelerator->setProperty("model", "Adreno 690");
    accelerator->setProperty("gpu-core-count", 8, 32);
    IOService *node = new IOService;                  // "System Information" takes the GPU from the sgx node
    if (!node || !node->init()) return false;
    node->setName("sgx");
    if (!node->attach(native_adreno_published_service()) || !accelerator->attach(node)) return false;
    accelerator->registerService();
    node->registerService();
    LOG("Metal accelerator published\n");
    return true;
}

// Scanout: MDSS0, INTF 6 (HDMI). Lines are counted from the start of the sync pulse.
struct {volatile uint32_t *regs; uint32_t total, first, end; uint64_t period;} gScan;

bool scanLine(uint64_t *at, uint32_t *line, uint32_t *frame)
{
    for (unsigned i = 0; i < 8; ++i) {
        const uint64_t before = mach_absolute_time();
        *frame = gScan.regs[0xac / 4]; *line = gScan.regs[0xb0 / 4];
        *at = mach_absolute_time();
        if (*at - before < 120 && *line < gScan.total) return true;
    }
    return false;
}

void scanStart()
{
    IOMemoryMap *map = mapPhys(0xae01000, 0x40000, kIOMapInhibitCache).detach();   // always needed
    if (!map) return;
    volatile uint32_t *r = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + 0x3a000);
    const uint32_t row = r[8 / 4] >> 16;   // HSYNC_CTL
    if (!(r[0] & 1) || !row) return;
    gScan.total = r[0xc / 4] / row; gScan.first = r[0x1c / 4] / row; gScan.end = r[0x24 / 4] / row + 1;
    gScan.regs = r;
    uint64_t t0, t1; uint32_t l0, l1, f0, f1;
    if (gScan.end > gScan.total || !scanLine(&t0, &l0, &f0)) return;
    IOSleep(500);
    if (!scanLine(&t1, &l1, &f1) || f1 == f0) return;
    gScan.period = (t1 - t0) * gScan.total / (int64_t(f1 - f0) * gScan.total + l1 - l0);
    LOG("scanout: %u lines, visible %u-%u, period %llu\n", gScan.total, gScan.first, gScan.end, gScan.period);
}

void pluginLog()
{
    static NativeAdrenoClientText last[8];
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("gpu-log", &enabled, sizeof enabled) || !enabled) return;
    const volatile NativeAdrenoMetalDiag &d = native_adreno_metal_diag;
    for (uint32_t mark = 0;; IOSleep(100)) {
        for (unsigned i = 0; i < 8; ++i)
            if (memcmp(&last[i], &native_adreno_client_text[i], sizeof last[i])) {
                last[i] = native_adreno_client_text[i];
                LOG("%.19s: %.63s\n", last[i].name, last[i].text);
            }
        static uint32_t shown = ~0u, ticks;
        const uint32_t swaps = native_legacy_swap_validation_calls;
        if (++ticks % 10 == 0 && swaps != shown) {
            shown = swaps;
            LOG("display: validated %u, submitted %u, copies %u, taken off %u, copy %x (%u), power %u (%u)\n", swaps, native_legacy_swapstat[1],
                native_legacy_swapstat[7], native_legacy_swapstat[11], native_legacy_transfer_status, native_legacy_transfer_calls,
                native_legacy_pm_ordinal, native_legacy_pm_calls);
            if (native_legacy_swap_rejected_count)
                LOG("display: rejected %u, reason %u, state %x %x %x, parameters %x %x %x, size %ux%u, format %x\n",
                    native_legacy_swap_rejected_count, native_legacy_rej_reason, native_legacy_rej_state[0], native_legacy_rej_state[1],
                    native_legacy_rej_state[2], native_legacy_rej_options[0], native_legacy_rej_options[1], native_legacy_rej_options[2],
                    native_legacy_rej_size[0], native_legacy_rej_size[1], native_legacy_formats[4]);
        }
        for (const uint32_t total = d.marks_total; mark != total; ++mark)
            if (total - mark <= 16) LOG("mark %x (%.16s)\n", d.marks[mark % 16], const_cast<const char *>(d.opener[0]));
    }
}

// Raises the frequency while the GPU is busy, by a 19.2 MHz counter in the GMU, as Linux does, but only while the cores are not hot: with
// all of it loaded for minutes the board lost power. A frequency below the usual one saves nothing at idle.
void govern()
{
    unsigned level = kCruise;
    if (PE_parse_boot_argn("gpu-level", &level, sizeof level)) return;
    uint32_t last = gmu(0x1f844);
    for (uint64_t at = nowUs(nullptr);;) {
        IOSleep(50);
        const uint64_t now = nowUs(nullptr);
        const uint32_t count = gmu(0x1f844), busy = uint32_t((count - last) * 1000ull / (192 * (now - at) / 10 + 1));   // of 1000
        last = count; at = now;
        const int cpu = dragon_cpu_temperature();   // tenths of a degree
        const unsigned want = level == kTop ? (busy < 450 || cpu > 850 ? kCruise : kTop) : busy > 700 && cpu < 750 ? kTop : kCruise;
        if (want != level && perfVote(want)) level = want;
    }
}

void start(void *, wait_result_t)
{
    bool ok = true;
    for (unsigned i = 0; ok && i < Windows; ++i) {
        gMaps[i] = mapPhys(kWindow[i].phys, kWindow[i].bytes, kIOMapInhibitCache);
        ok = !!gMaps[i];
        if (ok) gRegs[i] = reinterpret_cast<volatile uint32_t *>(gMaps[i]->getVirtualAddress());
    }
    ok = ok && powerOn() && smmuReset() &&
        contextOk("GMU", NativeAdrenoGmuContextBringup(reinterpret_cast<volatile uint8_t *>(gRegs[Smmu]), kWindow[Smmu].bytes, 1, 1, 2, 5,
                                                       nullptr, &gGmuReport), gGmuReport) &&
        votes() && gmuStart() && gxOn() && cpStart() && publish() && publishMetal();
    LOG("%s\n", ok ? "ready" : "stopped");
    scanStart();
    pluginLog();
    if (ok) govern();
    thread_terminate(current_thread());
}
}  // namespace

// For the video decoder (DragonVideo.cpp).
extern "C" void sheng_scm_lock(void);
extern "C" void sheng_scm_unlock(void);
extern "C" int64_t dragon_scm(uint32_t service, uint32_t command, uint64_t info, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    sheng_scm_lock();
    const ScmResult r = scm(sip(service, command), info, a, b, c, d);
    sheng_scm_unlock();
    return r.status ? r.status : int64_t(r.value);
}
extern "C" bool dragon_rpmh_find(const char *const *names, QcomRpmhResource *out, unsigned count) {return resources(names, out, count);}
extern "C" void dragon_rpmh_vote(const uint32_t *address, const uint32_t *value, unsigned count)
{
    static bool busy;                                  // the video decoder and the microSD slot share one command set
    while (__atomic_exchange_n(&busy, true, __ATOMIC_ACQUIRE)) IOSleep(1);
    vote(address, value, count);
    __atomic_store_n(&busy, false, __ATOMIC_RELEASE);
}

extern "C" void dragon_gpu_start(void)
{
    thread_t thread = nullptr;
    if (kernel_thread_start(start, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}

// Another mode: lines from the start of the sync pulse; no period while there is no picture.
extern "C" void dragon_scan_set(uint32_t total, uint32_t first, uint64_t period)
{
    gScan.period = 0;
    __asm__ volatile("dmb ish" ::: "memory");
    gScan.total = total; gScan.first = first; gScan.end = total;
    __asm__ volatile("dmb ish" ::: "memory");
    gScan.period = period;
}

// Last and next display time; 1 - the frame may be copied, 0 - too early, -1 - scanout line unknown.
// The copy (0.6 ms) is 27 times faster than the beam: started 30 lines before blanking it does not catch it at the bottom, and one that is 2 ms late touches only the top.
extern "C" int dragon_vblank(uint64_t *last, uint64_t *next)
{
    uint64_t at; uint32_t line, frame;
    if (!gScan.period || !scanLine(&at, &line, &frame)) return -1;
    const uint32_t since = (line + gScan.total - gScan.end + 30) % gScan.total;
    *last = at - since * gScan.period / gScan.total; *next = *last + gScan.period;
    return since < 30 + gScan.total - (gScan.end - gScan.first) + 135;
}
