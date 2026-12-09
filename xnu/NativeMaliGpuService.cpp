/* SPDX-License-Identifier: GPL-2.0-only */
/* The XNU surface: one IOService for the GPU node, one IOUserClient per
 * connection, and the dispatch that turns the wire ABI into the pure
 * NativeMaliService / NativeMaliUserClient calls.
 *
 * UNVERIFIED(XNU) - this file has never been compiled against XNU headers
 * (only -fsyntax-only against local IOKit stubs, which prove nothing about the
 * real signatures). There is no kext build in this repository, and tests/run.sh
 * does not see xnu/. Every IOKit call
 * below is used with the same shape in NativeAdreno's in-tree driver (MIT, see
 * NOTICE) and every Mali-specific assumption is tagged and listed in
 * docs/UNVERIFIED.md. Do not treat a successful host test run as evidence that
 * this file works.
 *
 * Division of labour, the same one docs/TODO.md describes:
 *   - the pure layers decide everything about registers, page tables, slots,
 *     fences and ABI records;
 *   - this file maps windows, allocates memory, copies records and holds the
 *     one lock that serialises every method call.
 *
 * Order in start(): map, prepare, start, publish - and refuse to publish when
 * start() did not reach the ready state. With the default write switches
 * (NATIVE_MALI_M2_WRITES/NATIVE_M3_WRITES == 0) start() returns
 * kIOReturnUnsupported after the read-only probe; the probe output is logged and
 * the service is not published. That is the first thing to run on the phone
 * (docs/INTEGRATION.md).
 *
 * Linux GPL-2.0-only upstream provenance (see NOTICE & docs/UPSTREAM.md):
 *   - drivers/gpu/drm/panfrost/panfrost_devfreq.c: GPU hardware busy/idle
 *     accounting state machine across active job-slot transitions (0<->N).
 *   - drivers/irqchip/irq-mtk-sysirq.c: MT6768 intpol (0x0c53a650) polarity
 *     inversion bit layout for active-low Mali SPIs 274..278.
 */
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <string.h>

#include "NativeMaliABI.h"
#include "NativeMaliBoard.h"
#include "NativeMaliGpuCore.h"
#include "NativeMaliPower.h"
#include "NativeMaliRegs.h"
#include "NativeMaliService.h"
#include "NativeMaliUserClient.h"
#include "NativeMaliXnuSupport.h"

extern "C" void native_gop_text(unsigned line, const char *text) __attribute__((weak));
extern "C" void merlinx_usb_log_line(const char *fmt, ...) __attribute__((weak));
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *), void *context, uint32_t *readback,
    uint64_t *router) __attribute__((weak));
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak));
extern "C" int  merlinx_dvfs_current_qos_tier(void) __attribute__((weak));
extern "C" void merlinx_dvfs_report_gpu_window(uint64_t now_ns, uint64_t busy_ns,
    uint64_t total_ns, uint64_t idle_streak_ns, int peak_qos,
    bool *out_want_power_gate) __attribute__((weak));

#ifndef CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS
#define CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS 50
#endif

#ifndef CONFIG_XNU_DW_MALIG52_IRQ
#define CONFIG_XNU_DW_MALIG52_IRQ 1
#endif

namespace {
/* Frame-aligned 16 ms GPU utilization sampling window (~1 frame at 60 Hz).
 * Modelled after Linux drivers/gpu/drm/panfrost/panfrost_devfreq.c:
 * accumulate real hardware busy time across inFlight 0<->N transitions rather
 * than timing the async CPU register-write inside submit(). */
static constexpr uint64_t kMaliPmWindowNs = UINT64_C(16000000);

struct MaliPmState {
    uint64_t windowStartNs = 0;
    uint64_t busyStartNs   = 0;
    uint64_t busyNs        = 0;
    uint64_t lastActiveNs  = 0;
    int      peakQos       = -1;
    bool     gpuBusy       = false;
    bool     coresGated    = false;
    bool     pmEnabled     = true;
    bool     pmChecked     = false;
};
static MaliPmState gMaliPm;

static uint64_t maliNowNs()
{
    uint64_t abs = 0, ns = 0;
    clock_get_uptime(&abs);
    absolutetime_to_nanoseconds(abs, &ns);
    return ns;
}

static bool maliPmEnabled()
{
    if(!gMaliPm.pmChecked) {
        unsigned v = 1;
        if(PE_parse_boot_argn("mali-pm", &v, sizeof(v))) gMaliPm.pmEnabled = (v != 0);
        gMaliPm.pmChecked = true;
    }
    return gMaliPm.pmEnabled;
}

static void maliPmFlushWindowLocked(NativeMaliService &dev, uint64_t now)
{
    if(gMaliPm.windowStartNs == 0) {
        gMaliPm.windowStartNs = now;
        return;
    }
    const uint64_t total = (now > gMaliPm.windowStartNs) ? (now - gMaliPm.windowStartNs) : 0ULL;
    if(total < kMaliPmWindowNs) return;

    const uint64_t idleNs = gMaliPm.gpuBusy
        ? 0ULL
        : ((now > gMaliPm.lastActiveNs) ? (now - gMaliPm.lastActiveNs) : 0ULL);
    const uint64_t clampedBusy = (gMaliPm.busyNs > total) ? total : gMaliPm.busyNs;
    bool wantGate = (!gMaliPm.gpuBusy &&
        idleNs >= static_cast<uint64_t>(CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS) * UINT64_C(1000000));

    if(merlinx_dvfs_report_gpu_window) {
        merlinx_dvfs_report_gpu_window(now, clampedBusy, total, idleNs,
            gMaliPm.peakQos, &wantGate);
    }
    if(maliPmEnabled() && !gMaliPm.gpuBusy && wantGate && !gMaliPm.coresGated) {
        if(dev.suspendCores() == kIOReturnSuccess) gMaliPm.coresGated = true;
    }
    gMaliPm.windowStartNs = now;
    gMaliPm.busyNs = 0;
    gMaliPm.peakQos = -1;
}

static void maliPmBeforeSubmit(NativeMaliService &dev)
{
    const uint64_t now = maliNowNs();
    if(gMaliPm.windowStartNs == 0) gMaliPm.windowStartNs = now;
    if(gMaliPm.coresGated) {
        if(dev.resumeCores() == kIOReturnSuccess) gMaliPm.coresGated = false;
    }
    const int qos = merlinx_dvfs_current_qos_tier ? merlinx_dvfs_current_qos_tier() : 2;
    if(qos > gMaliPm.peakQos) gMaliPm.peakQos = qos;
    gMaliPm.lastActiveNs = now;
}

/* Always called under service->sessionLock() from maliPublishFencesLocked(). */
static void maliPmUpdateBusyLocked(NativeMaliService &dev, uint32_t inFlight,
    uint64_t submitStartNs)
{
    const uint64_t now = maliNowNs();
    if(gMaliPm.windowStartNs == 0) gMaliPm.windowStartNs = now;

    if(gMaliPm.gpuBusy && now > gMaliPm.busyStartNs) {
        gMaliPm.busyNs += (now - gMaliPm.busyStartNs);
        gMaliPm.busyStartNs = now;
        gMaliPm.lastActiveNs = now;
    }

    if(inFlight > 0u) {
        if(!gMaliPm.gpuBusy) {
            gMaliPm.gpuBusy = true;
            gMaliPm.busyStartNs = (submitStartNs != 0 && submitStartNs <= now)
                ? submitStartNs : now;
        }
        gMaliPm.lastActiveNs = now;
    } else {
        if(!gMaliPm.gpuBusy && submitStartNs != 0 && now > submitStartNs) {
            /* Job completed synchronously before publish ran: credit its actual span. */
            gMaliPm.busyNs += (now - submitStartNs);
        }
        if(gMaliPm.gpuBusy) {
            gMaliPm.gpuBusy = false;
            gMaliPm.lastActiveNs = now;
        }
    }
    maliPmFlushWindowLocked(dev, now);
}

static void maliPmCheckIdle(NativeMaliService &dev)
{
    if(!maliPmEnabled() || gMaliPm.lastActiveNs == 0) return;
    const uint64_t now = maliNowNs();
    if(gMaliPm.gpuBusy && now > gMaliPm.busyStartNs) {
        gMaliPm.busyNs += (now - gMaliPm.busyStartNs);
        gMaliPm.busyStartNs = now;
        gMaliPm.lastActiveNs = now;
    }
    maliPmFlushWindowLocked(dev, now);
}
} // namespace


namespace {

static void maliMark(const char *text)
{
    if(native_gop_text)native_gop_text(23, text);
}

/* Live userland status on spare GOP text rows. The bring-up rows use 20..31
 * and the mount/bootstrap rows use 0..13, so a user client reports through
 * 14..19: connection, last method, its result, the method's reply and the
 * fault counters. This is deliberately independent of IOLog: the phone has no
 * log transport, and the panel is the only result channel. */
static void maliClientLine(unsigned line, const char *text)
{
    if(native_gop_text)native_gop_text(line, text);
}

static const char *maliMethodName(uint32_t method)
{
    switch(method) {
    case NativeMaliMethodQuery: return "QUERY";
    case NativeMaliMethodGetDeviceInfo: return "INFO";
    case NativeMaliMethodBoAlloc: return "ALLOC";
    case NativeMaliMethodBoMap: return "MAP";
    case NativeMaliMethodBoFree: return "FREE";
    case NativeMaliMethodBoCpuMap: return "CPUMAP";
    case NativeMaliMethodBoCpuUnmap: return "CPUUNMAP";
    case NativeMaliMethodSubmit: return "SUBMIT";
    case NativeMaliMethodWaitFence: return "WAIT";
    case NativeMaliMethodGetStatus: return "STATUS";
    case NativeMaliMethodReset: return "RESET";
    case NativeMaliMethodBoImportHost: return "IMPORT";
    case NativeMaliMethodBoSync: return "SYNC";
    default: return "?";
    }
}

/* The Mali node and the five blocks M2 programs. The GPU window is the
 * provider's own reg; the others are separate DT nodes whose bases are fixed in
 * the vendor DTS and quoted in NativeMaliPower.h/NativeMaliPwrap.h.
 *
 * UNVERIFIED(XNU): mapping them by physical address assumes nothing else owns
 * those ranges on this kernel, and that IODeviceMemory::withRange is the right
 * way to get them; a DT phandle walk is the alternative. The bases themselves
 * are sourced (NativeMaliPower.h section 1), the access is not. */
constexpr uint64_t kGpuBase = 0x13040000;      /* NativeMaliBoard.h */
constexpr uint64_t kGpuBytes = 0x4000;
constexpr uint64_t kSpmBase = 0x10006000;      /* NativeMaliPower.h section 1 */
constexpr uint64_t kInfracfgBase = 0x10001000;
constexpr uint64_t kTopckgenBase = 0x10000000;
constexpr uint64_t kMfgcfgBase = 0x13000000;
constexpr uint64_t kPwrapBase = 0x1000D000;
constexpr uint64_t kPowerWindowBytes = 0x1000;

/* MT6768 intpol-controller@0 (mediatek,mt6577-sysirq, reg = 0x0c53a650 0x50).
 * Mali-G52 SPIs 274..278 (GPU, MMU, JOB, EVENT, PWR) are active-low in DT
 * (IRQ_TYPE_LEVEL_LOW = 8). GIC-500 SPIs are active-high, so we invert bits
 * 18..22 (0x007C0000) in intpol word 8 (0x0c53a650 + 8*4 = 0x0c53a670). */
constexpr uint64_t kIntpolPageBase   = 0x0C53A000;
constexpr uint64_t kIntpolPageBytes  = 0x1000;
constexpr uint32_t kIntpolMaliOffset = 0x670;       /* 0x650 + (274/32)*4 */
constexpr uint32_t kIntpolMaliMask   = 0x007C0000u; /* bits 18..22 (SPI 274..278) */
constexpr uint32_t kMaliJobSpiIntid  = 32u + 276u;  /* GIC INTID 308 = JOB IRQ */

bool advertisesMali(IOService *provider)
{
    OSObject *property = provider ? provider->getProperty("compatible") : nullptr;
    OSData *data = OSDynamicCast(OSData, property);
    if(!data || !data->getBytesNoCopy() || !data->getLength())return false;
    const uint8_t *text = static_cast<const uint8_t *>(data->getBytesNoCopy());
    const size_t length = data->getLength();
    static const char needle[] = "mediatek,mali";
    for(size_t at = 0; at + sizeof(needle) - 1 <= length; ++at)
        if(memcmp(text + at, needle, sizeof(needle) - 1) == 0)return true;
    return false;
}

uint32_t cellProperty(IOService *provider, const char *name, uint32_t fallback)
{
    OSData *data = OSDynamicCast(OSData, provider ? provider->getProperty(name) : nullptr);
    if(!data || data->getLength() < 4 || !data->getBytesNoCopy())return fallback;
    return *static_cast<const uint32_t *>(data->getBytesNoCopy());
}

/* One fixed power/clock window. The IOMemoryMap stays in the service; the
 * register target only borrows the virtual address. The map is a raw pointer
 * with an explicit release in free()/stop(): an IOKit object's C++ destructor
 * (and therefore a member's destructor, such as OSSharedPtr's) is not
 * guaranteed to run on this kernel, so every owned reference is dropped by
 * hand, the same way NativeAdrenoService.cpp does it. */
IOReturn mapFixedWindow(uint64_t base, uint64_t bytes,
    IOMemoryMap **map, volatile uint8_t **virtual_address)
{
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        base, bytes, kIODirectionInOut);
    if(!memory)return kIOReturnNoMemory;
    *map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    if(!*map)return kIOReturnNoMemory;
    *virtual_address = reinterpret_cast<volatile uint8_t *>((*map)->getVirtualAddress());
    return *virtual_address ? kIOReturnSuccess : kIOReturnNoMemory;
}

} // namespace

class NativeMaliGpuClient;

class IOAcceleratorES : public IOService {
    OSDeclareDefaultStructors(IOAcceleratorES)
};
OSDefineMetaClassAndStructors(IOAcceleratorES, IOService)

class NativeMaliGpuService final : public IOAcceleratorES {
    OSDeclareDefaultStructors(NativeMaliGpuService)

    NativeMaliService device_;
    NativeMaliXnuWindow gpu_window_;
    NativeMaliXnuWindow spm_window_;
    NativeMaliXnuWindow infracfg_window_;
    NativeMaliXnuWindow topckgen_window_;
    NativeMaliXnuWindow mfgcfg_window_;
    NativeMaliXnuWindow pwrap_window_;
    IOMemoryMap *gpu_map_ = nullptr;
    IOMemoryMap *spm_map_ = nullptr;
    IOMemoryMap *infracfg_map_ = nullptr;
    IOMemoryMap *topckgen_map_ = nullptr;
    IOMemoryMap *mfgcfg_map_ = nullptr;
    IOMemoryMap *pwrap_map_ = nullptr;
    IOMemoryMap *intpol_map_ = nullptr;
    volatile uint8_t *gpu_base_ = nullptr;
    NativeMaliGpuClient *clients_[NativeMaliServiceMaxClients]{};
    IOLock *lock_ = nullptr;
    bool ready_ = false;
    bool irq_ready_ = false;
    bool irq_first_logged_ = false;
    uint32_t irq_event_ = 0;
    volatile uint64_t irq_seq_ = 0;
    volatile uint64_t irq_count_ = 0;
    uint64_t irq_wakeups_ = 0;

    static void jobIrqHandler(void *context);
    void setupJobIrq();
    void teardownJobIrq();
    void releaseWindows();

public:
    bool init(OSDictionary *dictionary = nullptr) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
        OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;

    /* Used by the user client. All of them except observation() expect the
     * caller to hold sessionLock(). */
    IOLock *sessionLock() const { return lock_; }
    NativeMaliService &device() { return device_; }
    const NativeMaliGpuObservation &observation() const
    {
        return device_.observation();
    }
    bool ready() const { return ready_; }
    bool irqReady() const { return irq_ready_; }
    uint64_t irqSeq() const { return __atomic_load_n(&irq_seq_, __ATOMIC_ACQUIRE); }
    uint64_t irqCount() const { return __atomic_load_n(&irq_count_, __ATOMIC_RELAXED); }
    void armJobIrq();
    void noteIrqWakeup();
    void *irqEvent() { return &irq_event_; }
    bool attachSession(NativeMaliGpuClient *client);
    void detachSession(NativeMaliGpuClient *client);
};
OSDefineMetaClassAndStructors(NativeMaliGpuService, IOAcceleratorES)

/* One connection. It owns the pure client and everything the client needs:
 * its page tables, its buffers and its cache maintainer. A teardown that fails
 * keeps the Session (and therefore every pointer the pure service stores)
 * alive on purpose; free() then leaks it instead of deleting memory the GPU may
 * still reference. That is the same rule NativeAdrenoPublish.cpp applies to a
 * core whose teardown failed. */
class NativeMaliGpuClient final : public IOUserClient {
    OSDeclareDefaultStructors(NativeMaliGpuClient)
    friend class NativeMaliGpuService;

    /* Declaration order is destruction order reversed: core refers to vm and
     * the buffer source, vm refers to the page source, so core must die first
     * and the sources last. closeClient() normally empties all of them before
     * delete; this ordering only matters if a Session is ever deleted while
     * still prepared. */
    struct Session {
        NativeMaliXnuCache cache;
        NativeMaliXnuPages pages;
        NativeMaliXnuBuffers buffers;
        NativeMaliVm vm;
        NativeMaliUserClient core;
    };
    /* One user view per BO token, cached for clientMemoryForType() the way
     * NativeAdrenoPublish.cpp explains: IOConnectUnmapMemory64 calls
     * clientMemoryForType again and only unmaps a mapping of the same
     * descriptor. Tokens are the BO table's slot index + 1.
     * UNVERIFIED(XNU): that unmap behaviour is taken from the reference's
     * panic record, not reproduced here (docs/UNVERIFIED.md). */
    struct View {
        uint32_t token = 0;
        IOMemoryDescriptor *descriptor = nullptr;
    };

    NativeMaliGpuService *service_ = nullptr;
    task_t owningTask_ = nullptr;
    Session *session_ = nullptr;
    View *views_ = nullptr;
    bool registered_ = false;

    static IOReturn action(OSObject *target, void *reference,
        IOExternalMethodArguments *arguments);
    IOReturn shutdownLocked();
    void afterMethod(uint32_t method, const void *input, const void *output);
    IOReturn waitFenceYielding(NativeMaliGpuService *service, uint64_t fence,
        uint64_t timeoutNs);
    void dropViews();
    void dropViewForSlot(uint32_t slotIndex);
    void dropDeadViews();
    View *viewSlot(uint32_t token);

public:
    void free() APPLE_KEXT_OVERRIDE;
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
        OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose() APPLE_KEXT_OVERRIDE;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
        IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector,
        IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
        OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;

    IOReturn mount(NativeMaliGpuService *service);
    IOReturn shutdown();
};
OSDefineMetaClassAndStructors(NativeMaliGpuClient, IOUserClient)

/* --- the service ------------------------------------------------------- */

bool NativeMaliGpuService::init(OSDictionary *dictionary)
{
    if(!IOService::init(dictionary))return false;
    lock_ = IOLockAlloc();
    return lock_ != nullptr;
}

void NativeMaliGpuService::free()
{
    releaseWindows();
    if(lock_) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
    IOService::free();
}

void NativeMaliGpuService::releaseWindows()
{
    /* The window objects must stop naming the virtual range before the maps go
     * away; a later start() binds them again. */
    gpu_window_.bind(nullptr, 0);
    spm_window_.bind(nullptr, 0);
    infracfg_window_.bind(nullptr, 0);
    topckgen_window_.bind(nullptr, 0);
    mfgcfg_window_.bind(nullptr, 0);
    pwrap_window_.bind(nullptr, 0);
    if(gpu_map_) { gpu_map_->release(); gpu_map_ = nullptr; }
    if(spm_map_) { spm_map_->release(); spm_map_ = nullptr; }
    if(infracfg_map_) { infracfg_map_->release(); infracfg_map_ = nullptr; }
    if(topckgen_map_) { topckgen_map_->release(); topckgen_map_ = nullptr; }
    if(mfgcfg_map_) { mfgcfg_map_->release(); mfgcfg_map_ = nullptr; }
    if(pwrap_map_) { pwrap_map_->release(); pwrap_map_ = nullptr; }
    if(intpol_map_) { intpol_map_->release(); intpol_map_ = nullptr; }
    gpu_base_ = nullptr;
}

/* Global monotonic GPU fence counters and display wake hook for
 * NativeLegacyDisplay::gpuWrote() (CPU-copy scanout sync). */
static volatile uint32_t gMaliFenceSubmitted = 0;
static volatile uint32_t gMaliFenceRetired = 0;
static void (*gMaliDisplayWakeCb)(void *) = nullptr;
static void *gMaliDisplayWakeCtx = nullptr;
static volatile uint32_t gMaliDisplayWatchArmed = 0;
static volatile uint32_t gMaliDisplayWatchTarget = 0;

static void maliMaybeWakeDisplay(uint32_t retired)
{
    if(__atomic_load_n(&gMaliDisplayWatchArmed, __ATOMIC_ACQUIRE) == 0u)
        return;
    const uint32_t target = __atomic_load_n(&gMaliDisplayWatchTarget, __ATOMIC_RELAXED);
    if(static_cast<int32_t>(retired - target) < 0)
        return;
    if(__atomic_exchange_n(&gMaliDisplayWatchArmed, 0u, __ATOMIC_ACQ_REL) != 0u) {
        void (*cb)(void *) = __atomic_load_n(&gMaliDisplayWakeCb, __ATOMIC_ACQUIRE);
        void *ctx = __atomic_load_n(&gMaliDisplayWakeCtx, __ATOMIC_RELAXED);
        if(cb)cb(ctx);
    }
}

static void maliPublishFencesLocked(NativeMaliService &dev, bool onSubmit,
    uint64_t submitStartNs = 0)
{
    uint32_t sub = onSubmit
        ? __atomic_add_fetch(&gMaliFenceSubmitted, 1u, __ATOMIC_RELEASE)
        : __atomic_load_n(&gMaliFenceSubmitted, __ATOMIC_ACQUIRE);
    uint32_t inFlight = 0;
    for(uint32_t js = 0; js < NativeMaliJobSlotCount; ++js) {
        const uint32_t em = dev.jobs().latestSeqno(js);
        const uint32_t co = dev.jobs().completedSeqno(js);
        if(em > co)inFlight += (em - co);
    }
    const uint32_t newRet = (sub >= inFlight) ? (sub - inFlight) : 0u;
    uint32_t curRet = __atomic_load_n(&gMaliFenceRetired, __ATOMIC_RELAXED);
    while(static_cast<int32_t>(newRet - curRet) > 0 &&
        !__atomic_compare_exchange_n(&gMaliFenceRetired, &curRet, newRet,
            false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
    maliPmUpdateBusyLocked(dev, inFlight, onSubmit ? submitStartNs : 0ULL);
    maliMaybeWakeDisplay(newRet);
}

extern "C" bool native_adreno_fences(uint32_t *submitted, uint32_t *retired)
{
    if(!submitted || !retired)return false;
    *submitted = __atomic_load_n(&gMaliFenceSubmitted, __ATOMIC_ACQUIRE);
    *retired = __atomic_load_n(&gMaliFenceRetired, __ATOMIC_ACQUIRE);
    return true;
}

extern "C" bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *detail)
{
    (void)detail;
    return native_adreno_fences(submitted, retired);
}

extern "C" void native_adreno_register_display_wake(void (*cb)(void *ctx), void *ctx)
{
    __atomic_store_n(&gMaliDisplayWatchArmed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gMaliDisplayWakeCtx, ctx, __ATOMIC_RELAXED);
    __atomic_store_n(&gMaliDisplayWakeCb, cb, __ATOMIC_RELEASE);
}

extern "C" void native_adreno_arm_display_watch(
    uint32_t r0Target, uint32_t r1Target, uint32_t globalTarget, bool useSurface)
{
    (void)r0Target;
    (void)r1Target;
    (void)useSurface;
    __atomic_store_n(&gMaliDisplayWatchTarget, globalTarget, __ATOMIC_RELAXED);
    __atomic_store_n(&gMaliDisplayWatchArmed, 1u, __ATOMIC_RELEASE);
    const uint32_t curRet = __atomic_load_n(&gMaliFenceRetired, __ATOMIC_ACQUIRE);
    if(static_cast<int32_t>(curRet - globalTarget) >= 0) {
        maliMaybeWakeDisplay(curRet);
    }
}

extern "C" void native_adreno_disarm_display_watch(void)
{
    __atomic_store_n(&gMaliDisplayWatchArmed, 0u, __ATOMIC_RELEASE);
}

void NativeMaliGpuService::jobIrqHandler(void *context)
{
    NativeMaliGpuService *self = static_cast<NativeMaliGpuService *>(context);
    volatile uint8_t *gpu = self ? self->gpu_base_ : nullptr;
    if(!gpu)return;
    const uint32_t stat = *reinterpret_cast<volatile uint32_t *>(gpu + JOB_INT_STAT);
    if(stat == 0)return;
    /* Mask JOB_INT_MASK immediately so the level-triggered line de-asserts
     * without clearing JOB_INT_RAWSTAT (NativeMaliJobSlot still reads and
     * clears RAWSTAT under sessionLock() in waitForCompletion()). */
    *reinterpret_cast<volatile uint32_t *>(gpu + JOB_INT_MASK) = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    __atomic_add_fetch(&self->irq_count_, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&self->irq_seq_, 1u, __ATOMIC_RELEASE);
    if(self->lock_)
        IOLockWakeup(self->lock_, &self->irq_event_, /*oneThread=*/false);
}

void NativeMaliGpuService::armJobIrq()
{
    if(!irq_ready_ || !gpu_base_)return;
    *reinterpret_cast<volatile uint32_t *>(gpu_base_ + JOB_INT_MASK) =
        NativeMaliAllJobInterrupts;
    __asm__ volatile("dsb sy" ::: "memory");
}

void NativeMaliGpuService::noteIrqWakeup()
{
    ++irq_wakeups_;
    if(!irq_first_logged_ || (irq_wakeups_ % 500ULL) == 0ULL) {
        irq_first_logged_ = true;
        const unsigned long long cnt = static_cast<unsigned long long>(irqCount());
        const unsigned long long wks = static_cast<unsigned long long>(irq_wakeups_);
        IOLog("NativeMali: JOB IRQ wakeup active (intid=%u count=%llu wakeups=%llu)\n",
            kMaliJobSpiIntid, cnt, wks);
        if(merlinx_usb_log_line) {
            merlinx_usb_log_line("[MALI-IRQ] wakeup active intid=%u count=%llu wakeups=%llu\n",
                kMaliJobSpiIntid, cnt, wks);
        }
    }
}

void NativeMaliGpuService::setupJobIrq()
{
#if !CONFIG_XNU_DW_MALIG52_IRQ
    IOLog("NativeMali: JOB IRQ disabled by config (polling mode)\n");
    return;
#else
    unsigned irqArg = 1;
    PE_parse_boot_argn("mali-irq", &irqArg, sizeof(irqArg));
    if(irqArg == 0) {
        IOLog("NativeMali: JOB IRQ disabled by boot-arg mali-irq=0 (polling mode)\n");
        return;
    }
    if(!armcpu_spi_attach || !gpu_base_) {
        IOLog("NativeMali: armcpu_spi_attach unavailable (polling mode)\n");
        return;
    }
    volatile uint8_t *intpolPage = nullptr;
    if(mapFixedWindow(kIntpolPageBase, kIntpolPageBytes, &intpol_map_,
        &intpolPage) != kIOReturnSuccess || !intpolPage) {
        IOLog("NativeMali: intpol window map failed (polling mode)\n");
        return;
    }
    /* Flip MT6768 intpol polarity for Mali SPIs 274..278 (active-low -> active-high)
     * while JOB_INT_MASK is still 0, so the GIC line is quiescent during attach. */
    *reinterpret_cast<volatile uint32_t *>(gpu_base_ + JOB_INT_MASK) = 0;
    volatile uint32_t *intpolReg =
        reinterpret_cast<volatile uint32_t *>(intpolPage + kIntpolMaliOffset);
    const uint32_t before = *intpolReg;
    *intpolReg = before | kIntpolMaliMask;
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t after = *intpolReg;

    uint32_t readback = 0;
    uint64_t router = 0;
    const IOReturn rc = armcpu_spi_attach(kMaliJobSpiIntid, /*edge=*/false,
        &NativeMaliGpuService::jobIrqHandler, this, &readback, &router);
    if(rc != kIOReturnSuccess) {
        IOLog("NativeMali: armcpu_spi_attach(%u) failed 0x%x (polling mode)\n",
            kMaliJobSpiIntid, rc);
        return;
    }
    irq_ready_ = true;
    IOLog("NativeMali: JOB IRQ attached intid=%u intpol=%08x->%08x gic_rb=%04x router=%llx\n",
        kMaliJobSpiIntid, before, after, readback,
        static_cast<unsigned long long>(router));
    if(merlinx_usb_log_line) {
        merlinx_usb_log_line("[MALI-IRQ] attached intid=%u intpol=%08x->%08x gic_rb=%04x router=%llx\n",
            kMaliJobSpiIntid, before, after, readback,
            static_cast<unsigned long long>(router));
    }
#endif
}

void NativeMaliGpuService::teardownJobIrq()
{
    if(!irq_ready_)return;
    irq_ready_ = false;
    if(gpu_base_) {
        *reinterpret_cast<volatile uint32_t *>(gpu_base_ + JOB_INT_MASK) = 0;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    if(armcpu_spi_mask)
        (void)armcpu_spi_mask(kMaliJobSpiIntid, /*masked=*/true);
    IOLog("NativeMali: JOB IRQ masked (count=%llu wakeups=%llu)\n",
        static_cast<unsigned long long>(irqCount()),
        static_cast<unsigned long long>(irq_wakeups_));
}

IOService *NativeMaliGpuService::probe(IOService *provider, SInt32 *score)
{
    if(!advertisesMali(provider))return nullptr;
    if(native_gop_text)
        native_gop_text(20, "MALI MATCH");
    if(score)*score = 1000;
    return this;
}

bool NativeMaliGpuService::start(IOService *provider)
{
    if(!IOService::start(provider))return false;
    if(!provider || !lock_) {
        maliMark("MALI E1 lock");
        IOLog("NativeMali: no provider or no session lock\n");
        stop(provider);
        return false;
    }
    maliMark("MALI START");

    OSData *reg = OSDynamicCast(OSData, provider->getProperty("reg"));
    NativeMaliWindow windows[2]{};
    size_t count = 0;
    const uint32_t address_cells = cellProperty(provider, "#address-cells", 2);
    const uint32_t size_cells = cellProperty(provider, "#size-cells", 2);
    bool use_provider_memory = false;
    if(reg && NativeMaliBoard::parseReg(
        static_cast<const uint8_t *>(reg->getBytesNoCopy()), reg->getLength(),
        address_cells, size_cells, windows, 2, &count) == kIOReturnSuccess &&
        count >= 1 && windows[0].base == kGpuBase && windows[0].bytes >= kGpuBytes)
        use_provider_memory = true;

    if(use_provider_memory) {
        IODeviceMemory *gpu_memory = getDeviceMemoryWithIndex(0);
        if(!gpu_memory) {
            maliMark("MALI E3 memory");
            IOLog("NativeMali: provider has no GPU device memory\n");
            stop(provider);
            return false;
        }
        gpu_map_ = gpu_memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    } else {
        /* The ADT stores property cells little-endian; the DT parser expects
         * big-endian. The GPU window is fixed for this board, so map it the
         * same way as the power windows instead of trusting the ADT reg. */
        volatile uint8_t *fixed = nullptr;
        if(mapFixedWindow(kGpuBase, kGpuBytes, &gpu_map_, &fixed) !=
            kIOReturnSuccess || !fixed) gpu_map_ = nullptr;
    }
    if(!gpu_map_) {
        maliMark("MALI E4 map");
        IOLog("NativeMali: GPU window did not map\n");
        stop(provider);
        return false;
    }
    /* Bound by the mapped length, not the `reg` length: a register target must
     * never point past the range it was handed. If the map is shorter than the
     * window the pure layers need, refuse rather than alias the next block. */
    if(gpu_map_->getLength() < kGpuBytes) {
        maliMark("MALI E5 short");
        IOLog("NativeMali: GPU map is %llu bytes, need 0x%llx\n",
            static_cast<unsigned long long>(gpu_map_->getLength()),
            static_cast<unsigned long long>(kGpuBytes));
        stop(provider);
        return false;
    }
    gpu_base_ = reinterpret_cast<volatile uint8_t *>(gpu_map_->getVirtualAddress());
    gpu_window_.bind(gpu_base_, static_cast<size_t>(gpu_map_->getLength()));
    if(!gpu_window_.bound()) {
        maliMark("MALI E6 va");
        IOLog("NativeMali: GPU window has no virtual address\n");
        stop(provider);
        return false;
    }

    volatile uint8_t *base = nullptr;
    if(mapFixedWindow(kSpmBase, kPowerWindowBytes, &spm_map_, &base) !=
        kIOReturnSuccess) {
        maliMark("MALI E7 spm");
        IOLog("NativeMali: SPM window did not map\n");
        stop(provider);
        return false;
    }
    spm_window_.bind(base, kPowerWindowBytes);
    if(mapFixedWindow(kInfracfgBase, kPowerWindowBytes, &infracfg_map_, &base) !=
        kIOReturnSuccess) {
        maliMark("MALI E8 infracfg");
        IOLog("NativeMali: INFRACFG window did not map\n");
        stop(provider);
        return false;
    }
    infracfg_window_.bind(base, kPowerWindowBytes);
    if(mapFixedWindow(kTopckgenBase, kPowerWindowBytes, &topckgen_map_, &base) !=
        kIOReturnSuccess) {
        maliMark("MALI E9 topckgen");
        IOLog("NativeMali: topckgen window did not map\n");
        stop(provider);
        return false;
    }
    topckgen_window_.bind(base, kPowerWindowBytes);
    if(mapFixedWindow(kMfgcfgBase, kPowerWindowBytes, &mfgcfg_map_, &base) !=
        kIOReturnSuccess) {
        maliMark("MALI E10 mfgcfg");
        IOLog("NativeMali: mfgcfg window did not map\n");
        stop(provider);
        return false;
    }
    mfgcfg_window_.bind(base, kPowerWindowBytes);
    if(mapFixedWindow(kPwrapBase, kPowerWindowBytes, &pwrap_map_, &base) !=
        kIOReturnSuccess) {
        maliMark("MALI E11 pwrap");
        IOLog("NativeMali: pwrap window did not map\n");
        stop(provider);
        return false;
    }
    pwrap_window_.bind(base, kPowerWindowBytes);

    /* Mapping self-check: GICD_PIDR2 is a known register ArmCpu also reads. */
    IOMemoryMap *gic_map = nullptr;
    volatile uint8_t *gic = nullptr;
    if(mapFixedWindow(0x0C000000, 0x10000, &gic_map, &gic) ==
        kIOReturnSuccess && gic && native_gop_text) {
        char gicLine[32];
        const uint32_t pidr2 =
            *reinterpret_cast<volatile uint32_t *>(gic + 0xFFE8);
        snprintf(gicLine, sizeof(gicLine), "MALI GIC %08x", pidr2);
        native_gop_text(28, gicLine);
    }
    if(gic_map)gic_map->release();

    NativeMaliBringupBlocks blocks{};
    blocks.power.spm = &spm_window_;
    blocks.power.infracfg = &infracfg_window_;
    blocks.power.topckgen = &topckgen_window_;
    blocks.power.mfgcfg = &mfgcfg_window_;
    blocks.power.pwrap = &pwrap_window_;
    blocks.gpu = &gpu_window_;
    IOReturn status = device_.prepare(blocks);
    if(status != kIOReturnSuccess) {
        maliMark("MALI E12 prepare");
        IOLog("NativeMali: prepare failed 0x%x\n", status);
        stop(provider);
        return false;
    }

    if(native_gop_text) {
#if NATIVE_MALI_M2_WRITES
        native_gop_text(30, "MALI M2W");
#endif
        if(NativeMaliPower::writesAuthorized())
            native_gop_text(31, "MALI M2P");
        uint16_t pmic_id = 0;
        char pmicLine[32];
        const IOReturn pmic_status = device_.bringup().power().readPmicId(&pmic_id);
        snprintf(pmicLine, sizeof(pmicLine), "MALI PMIC %04x",
            pmic_status == kIOReturnSuccess ? pmic_id : 0xFFFFu);
        native_gop_text(29, pmicLine);
    }

    NativeMaliBringupState state{};
    IOReturn teardown = kIOReturnSuccess;
    status = device_.start(&state, &teardown);
    /* Log the read-only probe output even when a later step refused, so the
     * first run on the phone (writes compiled out) has numbers to accept. */
    IOLog("NativeMali: probe spm=%08x/%08x protect=%08x/%08x clk=%08x/%08x gate=%08x vgpu=%u/%u vsram=%u/%u gpu_id=%08x ias=%u oas=%u\n",
        state.power.spmStatus, state.power.spmStatus2,
        state.power.infraProtectEnable, state.power.infraProtectStatus1,
        state.power.topMfgClockConfig, state.power.topClockUpdate,
        state.power.mfgClockGateStatus,
        state.power.vgpu.enabled, state.power.vgpu.microvolts,
        state.power.vsram.enabled, state.power.vsram.microvolts,
        state.gpu.gpuId, state.gpu.ias, state.gpu.oas);
    if(native_gop_text) {
        char trace[96];
        snprintf(trace, sizeof(trace), "MALI ID %08x VG %u VS %u",
            state.gpu.gpuId, state.power.vgpu.microvolts,
            state.power.vsram.microvolts);
        native_gop_text(21, status == kIOReturnSuccess ? "MALI OK" : "MALI PROBE");
        native_gop_text(22, trace);
        snprintf(trace, sizeof(trace), "MALI RC %08x", status);
        native_gop_text(24, trace);
        snprintf(trace, sizeof(trace), "MALI SPM %08x/%08x",
            state.power.spmStatus, state.power.spmStatus2);
        native_gop_text(25, trace);
        snprintf(trace, sizeof(trace), "MALI PROT %08x/%08x",
            state.power.infraProtectEnable, state.power.infraProtectStatus1);
        native_gop_text(26, trace);
        snprintf(trace, sizeof(trace), "MALI CLK %08x/%08x GATE %08x",
            state.power.topMfgClockConfig, state.power.topClockUpdate,
            state.power.mfgClockGateStatus);
        native_gop_text(27, trace);
        static const char *const stageNames[] = {"V", "C", "D", "G"};
        for(uint32_t stage = 0; stage < state.powerStagesDone &&
            stage < NativeMaliBringupState::PowerStageCount; ++stage) {
            const NativeMaliPowerObservation &observation =
                state.powerStages[stage];
            snprintf(trace, sizeof(trace),
                "M2%s S%08x P%08x C%08x G%08x V%u/%u",
                stageNames[stage], observation.spmStatus,
                observation.infraProtectEnable,
                observation.topMfgClockConfig,
                observation.mfgClockGateStatus,
                observation.vgpu.microvolts, observation.vsram.microvolts);
            native_gop_text(9 + stage, trace);
        }
        if(state.powerStageStatus != kIOReturnSuccess) {
            snprintf(trace, sizeof(trace), "M2 ERR %08x",
                state.powerStageStatus);
            native_gop_text(13, trace);
        }
    }
    if(status != kIOReturnSuccess) {
        if(status == kIOReturnUnsupported)
            IOLog("NativeMali: GPU not brought up: writes are compiled out (NATIVE_MALI_M2_WRITES/M3_WRITES)\n");
        else
            IOLog("NativeMali: bring-up stopped 0x%x (teardown 0x%x)\n",
                status, teardown);
        stop(provider);
        return false;
    }
    if(teardown != kIOReturnSuccess)
        IOLog("NativeMali: bring-up rollback reported 0x%x\n", teardown);

    setupJobIrq();
    ready_ = true;
    setProperty("MetalPluginName", "NativeMaliMetal");
    setProperty("MetalPluginClassName", "NativeMaliMetalDevice");
    setProperty("NativeSandboxGrantProcess", "*");
    if(OSDictionary *compat = OSDictionary::withCapacity(1)) {
        if(OSString *cls = OSString::withCString("IOAcceleratorES")) {
            compat->setObject("IOClass", cls);
            cls->release();
        }
        setProperty("IOCompatibilityProperties", compat);
        compat->release();
    }
    registerService();
    maliClientLine(19, "MALI SVC UP");
    IOLog("NativeMali: ready, publishing\n");
    return true;
}

void NativeMaliGpuService::stop(IOService *provider)
{
    if(!lock_) {
        IOService::stop(provider);
        return;
    }
    IOLockLock(lock_);
    ready_ = false;
    teardownJobIrq();
    for(auto &slot : clients_)
        if(slot) {
            const IOReturn status = slot->shutdownLocked();
            if(status != kIOReturnSuccess)
                IOLog("NativeMali: a client did not close at stop (0x%x)\n", status);
        }
    const size_t left = device_.clients();
    IOLockUnlock(lock_);

    if(left != 0) {
        /* A session that could not release its address space still owns pages
         * the GPU may be walking. Powering down now would free them under the
         * hardware, so the block is left up and the next stop/start is the
         * documented recovery (docs/OPEN_QUESTIONS.md). */
        IOLog("NativeMali: %lu clients still open, not powering down\n",
            static_cast<unsigned long>(left));
        IOService::stop(provider);
        return;
    }

    IOReturn teardown = kIOReturnSuccess;
    IOReturn status = kIOReturnSuccess;
    /* start() may have failed before bring-up began (bad DT, no map); then
     * there is nothing to power down and device_.stop() would only report
     * NotReady. */
    if(device_.started()) {
        status = device_.stop(&teardown);
        if(status != kIOReturnSuccess)
            IOLog("NativeMali: power down failed 0x%x\n", status);
        if(teardown != kIOReturnSuccess)
            IOLog("NativeMali: power-down rollback reported 0x%x\n", teardown);
    }
    if(device_.started()) {
        /* A failed stop leaves the GPU powered. Releasing the mappings now
         * would remove the only way to finish the teardown; keep them and
         * report the failure (docs/OPEN_QUESTIONS.md: stop/start recovery). */
        IOLog("NativeMali: GPU still up after stop; keeping windows mapped\n");
        IOService::stop(provider);
        return;
    }
    releaseWindows();
    IOService::stop(provider);
}

bool NativeMaliGpuService::attachSession(NativeMaliGpuClient *client)
{
    for(auto &slot : clients_)
        if(!slot) {
            slot = client;
            return true;
        }
    return false;
}

void NativeMaliGpuService::detachSession(NativeMaliGpuClient *client)
{
    for(auto &slot : clients_)
        if(slot == client)slot = nullptr;
}

IOReturn NativeMaliGpuService::newUserClient(task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if(handler)*handler = nullptr;
    if(!lock_)return kIOReturnNotReady;
    NativeMaliGpuClient *client = new NativeMaliGpuClient;
    if(!client)return kIOReturnNoMemory;
    if(!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnNoMemory;
    }
    /* An override of newUserClient owns the whole open path: the client must be
     * attached to this service and started before it is returned, or it has no
     * provider chain (NativeAdrenoPublish.cpp's newUserClient does the same).
     * UNVERIFIED(XNU): whether the caller of newUserClient expects the driver
     * to do this, or does it itself, has not been observed on this kernel
     * (docs/UNVERIFIED.md). */
    if(!client->attach(this)) {
        IOLog("NativeMali: client attach failed\n");
        maliClientLine(14, "MALI ATTACH ERR");
        client->release();
        return kIOReturnNoResources;
    }
    if(!client->start(this)) {
        IOLog("NativeMali: client start failed\n");
        maliClientLine(14, "MALI START ERR");
        client->detach(this);
        client->release();
        return kIOReturnNoResources;
    }
    IOLockLock(lock_);
    if(!ready_) {
        IOLockUnlock(lock_);
        maliClientLine(14, "MALI NOT RDY");
        client->terminate();
        client->release();
        return kIOReturnNotReady;
    }
    const IOReturn status = client->mount(this);
    IOLockUnlock(lock_);
    if(status != kIOReturnSuccess) {
        char trace[32];
        snprintf(trace, sizeof(trace), "MALI OPEN %08x", status);
        maliClientLine(14, trace);
        client->terminate();
        client->release();
        return status;
    }
    maliClientLine(14, "MALI CLIENT");
    if(handler)*handler = client;
    return kIOReturnSuccess;
}

/* --- the user client --------------------------------------------------- */

bool NativeMaliGpuClient::initWithTask(task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties)
{
    if(!IOUserClient::initWithTask(owningTask, securityID, type, properties))
        return false;
    views_ = IONewData(View, NativeMaliBoTableCapacity);
    if(!views_)return false;
    for(size_t i = 0; i < NativeMaliBoTableCapacity; ++i)
        views_[i] = View{};
    owningTask_ = owningTask;
    return true;
}

IOReturn NativeMaliGpuClient::mount(NativeMaliGpuService *service)
{
    if(!service || session_)return kIOReturnBadArgument;
    Session *session = new Session;
    if(!session)return kIOReturnNoMemory;
    service_ = service;
    const uint32_t oas = service->observation().oas;
    session->pages.setOutputLimit(oas);
    session->buffers.setOutputLimit(oas);
    session->buffers.setOwningTask(owningTask_);
    /* The phone's DT has no "dma-coherent" property, so both the walker and the
     * buffers are non-coherent (docs/DEVICE.md, NativeMaliMemory.h). The
     * maintainer is required by NativeMaliMemory::prepare() in that case. */
    const IOReturn status = service->device().openClient(&session->core,
        &session->vm, &session->pages, &session->buffers, &session->cache,
        false, NATIVE_MALI_ABI_MAX_BO_BYTES);
    if(status != kIOReturnSuccess) {
        IOLog("NativeMali: openClient failed 0x%x\n", status);
        delete session;
        service_ = nullptr;
        return status;
    }
    if(!service->attachSession(this)) {
        /* openClient() and the session table have the same capacity and are
         * changed under the same lock, so this should be unreachable. If
         * closeClient() also fails, the Session is kept alive rather than
         * deleted: the service still holds a pointer into it. */
        const IOReturn closed = service->device().closeClient(&session->core);
        if(closed != kIOReturnSuccess) {
            IOLog("NativeMali: no session slot and closeClient failed 0x%x; session leaks\n",
                closed);
            session_ = session;
            return closed;
        }
        delete session;
        service_ = nullptr;
        return kIOReturnNoResources;
    }
    session_ = session;
    registered_ = true;
    return kIOReturnSuccess;
}

IOReturn NativeMaliGpuClient::shutdownLocked()
{
    if(!registered_ || !session_ || !service_)return kIOReturnSuccess;
    dropViews();
    const IOReturn status = service_->device().closeClient(&session_->core);
    if(status != kIOReturnSuccess) {
        /* Keep the Session and the registration: the pure service still holds
         * these pointers and the address space, and closeClient() is written
         * to be retried. */
        IOLog("NativeMali: closeClient failed 0x%x, session kept\n", status);
        return status;
    }
    maliPublishFencesLocked(service_->device(), false);
    delete session_;
    session_ = nullptr;
    registered_ = false;
    service_->detachSession(this);
    return kIOReturnSuccess;
}

IOReturn NativeMaliGpuClient::shutdown()
{
    if(!service_)return kIOReturnNotReady;
    IOLockLock(service_->sessionLock());
    const IOReturn status = shutdownLocked();
    IOLockUnlock(service_->sessionLock());
    return status;
}

IOReturn NativeMaliGpuClient::clientClose()
{
    const IOReturn status = shutdown();
    if(status != kIOReturnSuccess)return status;
    terminate();
    return kIOReturnSuccess;
}

void NativeMaliGpuClient::free()
{
    /* A failed teardown leaves session_ and registered_ set on purpose; the
     * pure service still points into that Session. Leaking it keeps those
     * pointers valid until stop()/start(); deleting it here would turn the next
     * register access into use-after-free.
     * UNVERIFIED(XNU): this takes the service lock, so a synchronous free() from
     * inside stop() (which holds it) would deadlock; the call order has not been
     * observed (docs/UNVERIFIED.md). */
    if(service_) {
        IOLockLock(service_->sessionLock());
        dropViews();
        if(session_)
            IOLog("NativeMali: freeing a client whose teardown failed; its session leaks\n");
        service_->detachSession(this);
        IOLockUnlock(service_->sessionLock());
    }
    if(views_) {
        IODeleteData(views_, View, NativeMaliBoTableCapacity);
        views_ = nullptr;
    }
    session_ = nullptr;
    IOUserClient::free();
}

NativeMaliGpuClient::View *NativeMaliGpuClient::viewSlot(uint32_t token)
{
    if(!views_ || token == 0 || token > NativeMaliBoTableCapacity)return nullptr;
    return &views_[token - 1];
}

void NativeMaliGpuClient::dropViews()
{
    if(!views_)return;
    for(size_t i = 0; i < NativeMaliBoTableCapacity; ++i)
        if(views_[i].descriptor) {
            views_[i].descriptor->release();
            views_[i] = View{};
        }
}

void NativeMaliGpuClient::dropViewForSlot(uint32_t slotIndex)
{
    if(!views_ || slotIndex >= NativeMaliBoTableCapacity)return;
    if(views_[slotIndex].descriptor) {
        views_[slotIndex].descriptor->release();
        views_[slotIndex] = View{};
    }
}

void NativeMaliGpuClient::dropDeadViews()
{
    /* After a BoFree the freed token no longer resolves; every other live
     * mapping keeps its view so a later IOConnectUnmapMemory64 still sees the
     * same descriptor. */
    if(!session_ || !views_)return;
    for(size_t i = 0; i < NativeMaliBoTableCapacity; ++i)
        if(views_[i].descriptor) {
            if(session_->core.memoryForToken(views_[i].token))continue;
            views_[i].descriptor->release();
            views_[i] = View{};
        }
}

IOReturn NativeMaliGpuClient::clientMemoryForType(UInt32 type,
    IOOptionBits *options, IOMemoryDescriptor **memory)
{
    if(memory)*memory = nullptr;
    if(!memory || !options)return kIOReturnBadArgument;
    if(!service_)return kIOReturnNotReady;
    IOLockLock(service_->sessionLock());
    /* Re-read under the lock: clientClose() can delete the Session while this
     * call was waiting for it. */
    Session *session = session_;
    if(!session) {
        IOLockUnlock(service_->sessionLock());
        return kIOReturnNotReady;
    }
    IOReturn status = kIOReturnNotFound;
    View *view = viewSlot(type);
    if(view && view->descriptor && view->token == type) {
        view->descriptor->retain();
        *memory = view->descriptor;
        *options = kIOMapAnywhere | kIOMapWriteCombineCache;
        status = kIOReturnSuccess;
    } else if(view) {
        NativeMaliMemory *backing = session->core.memoryForToken(type);
        IOMemoryDescriptor *descriptor =
            backing ? session->buffers.descriptor(backing->cpu()) : nullptr;
        if(descriptor) {
            /* buffers.descriptor() returned one retained ref for *memory (which
             * IOKit consumes and releases). Retain a second ref for view_ so
             * dropDeadViews()/dropViews() does not double-release it. */
            descriptor->retain();
            view->token = type;
            view->descriptor = descriptor;
            *memory = descriptor;
            *options = kIOMapAnywhere | kIOMapWriteCombineCache;
            status = kIOReturnSuccess;
        } else {
            status = kIOReturnBadArgument;
        }
    }
    IOLockUnlock(service_->sessionLock());
    return status;
}

void NativeMaliGpuClient::afterMethod(uint32_t method, const void *input,
    const void *output)
{
    if(!session_)return;
    if(method == NativeMaliMethodBoCpuUnmap && input) {
        const NativeMaliAbiBoCpuUnmap *request =
            static_cast<const NativeMaliAbiBoCpuUnmap *>(input);
        /* cpuUnmap() already cleared the token before afterMethod() runs, so
         * look up by handle; otherwise memoryForToken() always returns null
         * and the cache clean is silently skipped. */
        NativeMaliMemory *memory = session_->core.memory(request->handle);
        if(memory) {
            const IOReturn status = memory->cleanForDevice(0, memory->bytes());
            if(status != kIOReturnSuccess)
                IOLog("NativeMali: clean before unmap failed 0x%x\n", status);
        }
        /* The view is kept until BoFree: IOConnectUnmapMemory64 asks
         * clientMemoryForType for the same descriptor and only unmaps that
         * one, and this repository has no equivalent of the reference's
         * removeMappingForDescriptor() to force the user mapping down first.
         * Dropping the view here would make a later unmap a no-op. The client
         * contract is to unmap the user range before BoFree; docs/UNVERIFIED.md
         * records that this is not enforced. */
    } else if(method == NativeMaliMethodBoCpuMap && output) {
        const NativeMaliAbiBoCpuMapReply *reply =
            static_cast<const NativeMaliAbiBoCpuMapReply *>(output);
        NativeMaliMemory *memory = session_->core.memoryForToken(reply->token);
        /* Drop stale CPU lines so a read sees what the GPU last wrote. */
        if(memory) {
            const IOReturn status = memory->invalidateForCpu(0, memory->bytes());
            if(status != kIOReturnSuccess)
                IOLog("NativeMali: invalidate on map failed 0x%x\n", status);
        }
    }
    if(native_gop_text) {
        char trace[96];
        switch(method) {
        case NativeMaliMethodQuery: {
            const NativeMaliAbiQuery *reply =
                static_cast<const NativeMaliAbiQuery *>(output);
            if(reply) {
                snprintf(trace, sizeof(trace), "MALI Q ABI %u IN %u OUT %u",
                    reply->abi_version, reply->input_bits, reply->output_bits);
                native_gop_text(16, trace);
            }
            break;
        }
        case NativeMaliMethodGetDeviceInfo: {
            const NativeMaliAbiDeviceInfo *reply =
                static_cast<const NativeMaliAbiDeviceInfo *>(output);
            if(reply) {
                snprintf(trace, sizeof(trace), "MALI INFO %08x F%u T%u",
                    reply->gpu_id, reply->flags, reply->thread_max_threads);
                native_gop_text(16, trace);
            }
            break;
        }
        case NativeMaliMethodGetStatus: {
            const NativeMaliAbiStatus *reply =
                static_cast<const NativeMaliAbiStatus *>(output);
            if(reply && (reply->faults != 0 || reply->resets != 0)) {
                snprintf(trace, sizeof(trace), "MALI F%u R%u",
                    static_cast<uint32_t>(reply->faults),
                    static_cast<uint32_t>(reply->resets));
                native_gop_text(18, trace);
            }
            break;
        }
        default:
            break;
        }
    }
}

namespace {

/* IOExternalMethodDispatch wants exact sizes. They come from the same table the
 * pure dispatch checks, so the two cannot drift; a selector outside the table
 * is refused before IOKit copies anything.
 * UNVERIFIED(XNU): the dispatch entry lives on the stack for one call; whether
 * externalMethod() may keep or re-read it is not documented here, and the
 * structure-size field width has not been compiled (docs/UNVERIFIED.md). */
IOReturn allocateDispatch(uint32_t selector, IOExternalMethodDispatch *entry,
    IOExternalMethodAction action)
{
    if(!entry || selector < NativeMaliMethodQuery || selector > NativeMaliMethodLast)
        return kIOReturnUnsupported;
    const size_t input = NativeMaliUserClient::inputSize(selector);
    const size_t output = NativeMaliUserClient::outputSize(selector);
    if(input == NativeMaliUserClient::kUnsupportedSize ||
        output == NativeMaliUserClient::kUnsupportedSize)
        return kIOReturnUnsupported;
    entry->function = action;
    entry->checkScalarInputCount = 0;
    entry->checkStructureInputSize = static_cast<uint32_t>(input);
    entry->checkScalarOutputCount = 0;
    entry->checkStructureOutputSize = static_cast<uint32_t>(output);
    return kIOReturnSuccess;
}

} // namespace

IOReturn NativeMaliGpuClient::waitFenceYielding(NativeMaliGpuService *service,
    uint64_t fence, uint64_t timeoutNs)
{
    NativeMaliAbiWaitFence pollReq{};
    pollReq.fence = fence;
    pollReq.timeout_ns = 0;

    uint64_t startAbs = 0;
    clock_get_uptime(&startAbs);
    uint64_t startNs = 0;
    absolutetime_to_nanoseconds(startAbs, &startNs);
    /* Two-stage spin before falling back to IOSleep(1):
     *   - 0..500 us:    10 us poll (catches fast vertex/tiler/small passes immediately)
     *   - 500..8000 us: 50 us poll (catches 1-8 ms App Switcher / blur UI passes without
     *                   paying XNU's multi-ms timer-coalesced IOSleep(1) wakeup latency)
     *   - >8000 us:     IOSleep(1) so genuinely heavy jobs yield the CPU cleanly.
     * sessionLock() is always released between polls so concurrent Metal clients run freely. */
    /* When MT6768 JOB IRQ is attached, do a brief 100 us fast-spin for tiny
     * vertex/tiler passes, then sleep cleanly on IOLockSleepDeadline() with a
     * 2 ms safety cap so the thread wakes immediately on JOB_INT_STAT without
     * burning CPU (and can never hang even if an IRQ were lost). */
    const uint64_t irqFastSpinNs = UINT64_C(100000);
    const uint64_t irqSafetyCapNs = UINT64_C(2000000);
    const uint64_t fastSpinNs = UINT64_C(500000);
    const uint64_t medSpinNs = UINT64_C(8000000);

    for(;;) {
        Session *session = session_;
        if(!session || !service->device().clientUsable(&session->core))
            return kIOReturnNotReady;
        const IOReturn status = session->core.dispatch(
            NativeMaliMethodWaitFence, &pollReq, sizeof(pollReq), nullptr, 0);
        if(status != kIOReturnTimeout) {
            maliPublishFencesLocked(service->device(), false);
            return status;
        }
        if(timeoutNs == 0)return kIOReturnTimeout;

        uint64_t nowAbs = 0;
        clock_get_uptime(&nowAbs);
        uint64_t nowNs = 0;
        absolutetime_to_nanoseconds(nowAbs, &nowNs);
        const uint64_t elapsedNs = nowNs - startNs;
        if(elapsedNs >= timeoutNs)return kIOReturnTimeout;

        if(service->irqReady() && elapsedNs >= irqFastSpinNs) {
            const uint64_t seqBefore = service->irqSeq();
            service->armJobIrq();
            if(service->irqSeq() != seqBefore) {
                service->noteIrqWakeup();
                continue;
            }
            const uint64_t remNs = timeoutNs - elapsedNs;
            const uint64_t sleepNs = remNs < irqSafetyCapNs ? remNs : irqSafetyCapNs;
            uint64_t deltaAbs = 0;
            nanoseconds_to_absolutetime(sleepNs, &deltaAbs);
            const int waitRes = IOLockSleepDeadline(service->sessionLock(),
                service->irqEvent(), nowAbs + deltaAbs, THREAD_UNINT);
            if(waitRes == THREAD_AWAKENED || service->irqSeq() != seqBefore)
                service->noteIrqWakeup();
            continue;
        }

        IOLockUnlock(service->sessionLock());
        if(elapsedNs < (service->irqReady() ? irqFastSpinNs : fastSpinNs))
            IODelay(10);
        else if(elapsedNs < medSpinNs)
            IODelay(50);
        else
            IOSleep(1);
        IOLockLock(service->sessionLock());
    }
}

IOReturn NativeMaliGpuClient::action(OSObject *target, void *,
    IOExternalMethodArguments *arguments)
{
    NativeMaliGpuClient *client = OSDynamicCast(NativeMaliGpuClient, target);
    if(!client || !arguments)return kIOReturnBadArgument;
    NativeMaliGpuService *service = client->service_;
    if(!service)return kIOReturnNotReady;

    IOLockLock(service->sessionLock());
    /* session_ is re-read under the lock: clientClose() can delete it while
     * this call waits. */
    Session *session = client->session_;
    IOReturn status = kIOReturnNotReady;
    if(session && service->device().clientUsable(&session->core)) {
        if(arguments->selector == NativeMaliMethodWaitFence &&
            arguments->structureInput &&
            arguments->structureInputSize == sizeof(NativeMaliAbiWaitFence)) {
            const NativeMaliAbiWaitFence *req =
                static_cast<const NativeMaliAbiWaitFence *>(arguments->structureInput);
            if(req->timeout_ns != 0)
                status = client->waitFenceYielding(service, req->fence, req->timeout_ns);
            if(status == kIOReturnSuccess) {
                maliPmCheckIdle(service->device());
            } else {
                status = session->core.dispatch(arguments->selector,
                    arguments->structureInput, arguments->structureInputSize,
                    arguments->structureOutput, arguments->structureOutputSize);
                if(status != kIOReturnTimeout)
                    maliPublishFencesLocked(service->device(), false);
            }
        } else if(arguments->selector == NativeMaliMethodSubmit &&
            arguments->structureInput &&
            arguments->structureInputSize == sizeof(NativeMaliAbiSubmit)) {
            const NativeMaliAbiSubmit *req =
                static_cast<const NativeMaliAbiSubmit *>(arguments->structureInput);
            status = kIOReturnSuccess;
            if(req->wait_fence != 0 && req->wait_timeout_ns != 0)
                status = client->waitFenceYielding(service, req->wait_fence,
                    req->wait_timeout_ns);
            uint64_t busyStartAbs = 0;
            uint64_t busyStartNs = 0;
            bool busyTiming = false;
            constexpr uint64_t kSlotWaitBudgetNs = UINT64_C(5000000000);
            while(status == kIOReturnSuccess) {
                session = client->session_;
                if(!session || !service->device().clientUsable(&session->core)) {
                    status = kIOReturnNotReady;
                    break;
                }
                /* If this client still has an in-flight job on the preferred
                 * hardware slot, drain it via waitFenceYielding() so we NEVER
                 * spin-wait inside NativeMaliUserClient::submit() while holding
                 * the global sessionLock(). */
                uint64_t ownFence = 0;
                if(session->core.pendingOwnSlotFence(req->job_chain, &ownFence)) {
                    status = client->waitFenceYielding(service, ownFence, kSlotWaitBudgetNs);
                    continue;
                }
                maliPmBeforeSubmit(service->device());
                const uint64_t submitT0 = maliNowNs();
                status = session->core.dispatch(arguments->selector,
                    arguments->structureInput, arguments->structureInputSize,
                    arguments->structureOutput, arguments->structureOutputSize);
                if(status == kIOReturnSuccess) {
                    maliPublishFencesLocked(service->device(), true, submitT0);
                }
                if(status != kIOReturnBusy)break;
                /* Another client (e.g. SpringBoard / mediaserverd) currently
                 * owns the hardware slot: release sessionLock() and yield so
                 * it can reap its fence, then retry. */
                uint64_t nowAbs = 0, nowNs = 0;
                clock_get_uptime(&nowAbs);
                absolutetime_to_nanoseconds(nowAbs, &nowNs);
                if(!busyTiming) {
                    busyStartAbs = nowAbs;
                    busyStartNs = nowNs;
                    busyTiming = true;
                    (void)busyStartAbs;
                }
                const uint64_t elapsedNs = nowNs - busyStartNs;
                if(elapsedNs >= kSlotWaitBudgetNs)break;
                IOLockUnlock(service->sessionLock());
                if(elapsedNs < UINT64_C(500000))
                    IODelay(20);
                else
                    IOSleep(1);
                IOLockLock(service->sessionLock());
                status = kIOReturnSuccess;
            }
        } else if(arguments->selector == NativeMaliMethodBoFree &&
            arguments->structureInput &&
            arguments->structureInputSize == sizeof(NativeMaliAbiBoFree)) {
            const NativeMaliAbiBoFree *req =
                static_cast<const NativeMaliAbiBoFree *>(arguments->structureInput);
            const uint32_t freedSlot = session->core.slotIndexForHandle(req->handle);
            status = session->core.dispatch(arguments->selector,
                arguments->structureInput, arguments->structureInputSize,
                arguments->structureOutput, arguments->structureOutputSize);
            if(status == kIOReturnSuccess)
                client->dropViewForSlot(freedSlot);
        } else {
            status = session->core.dispatch(arguments->selector,
                arguments->structureInput, arguments->structureInputSize,
                arguments->structureOutput, arguments->structureOutputSize);
        }
    }
    if(status == kIOReturnSuccess)
        client->afterMethod(arguments->selector, arguments->structureInput,
            arguments->structureOutput);
    const bool benignPollTimeout =
        (arguments->selector == NativeMaliMethodWaitFence &&
         status == kIOReturnTimeout &&
         arguments->structureInput &&
         arguments->structureInputSize == sizeof(NativeMaliAbiWaitFence) &&
         static_cast<const NativeMaliAbiWaitFence *>(arguments->structureInput)->timeout_ns == 0);
    if(native_gop_text &&
        ((status != kIOReturnSuccess && !benignPollTimeout) ||
         arguments->selector == NativeMaliMethodQuery ||
         arguments->selector == NativeMaliMethodGetDeviceInfo ||
         arguments->selector == NativeMaliMethodReset)) {
        char trace[64];
        snprintf(trace, sizeof(trace), "MALI M%u %s %s",
            arguments->selector, maliMethodName(arguments->selector),
            status == kIOReturnSuccess ? "OK" : "ERR");
        native_gop_text(15, trace);
        if(status != kIOReturnSuccess) {
            snprintf(trace, sizeof(trace), "MALI M%u RC %08x",
                arguments->selector, status);
            native_gop_text(16, trace);
        }
    }
    IOLockUnlock(service->sessionLock());
    return status;
}

IOReturn NativeMaliGpuClient::externalMethod(uint32_t selector,
    IOExternalMethodArguments *arguments, IOExternalMethodDispatch *,
    OSObject *, void *)
{
    if(!arguments)return kIOReturnBadArgument;
    IOExternalMethodDispatch entry{};
    /* Passing the static action from here, not from the free helper, keeps
     * access to the private member. */
    const IOReturn status =
        allocateDispatch(selector, &entry, &NativeMaliGpuClient::action);
    if(status != kIOReturnSuccess)return status;
    return IOUserClient::externalMethod(selector, arguments, &entry, this, nullptr);
}
