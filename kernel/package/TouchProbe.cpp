// SPDX-License-Identifier: BSD-2-Clause-Patent
// Default-off staged bring-up of the NT36532E touch controller. `touch=<n>`:
//   1  read-only snapshot of the GCC branches, the S4 DFS levels and the touch pins
//   2  vote the QUP clocks, wait for them, configure the pins, read the GENI engine identity
//   3  GENI SPI init and clock, then reset the touch bootloader and read the chip id
//   4  host-download the firmware, start scanning and process THP frames (needs the generated firmware object)
// Every stage reports on the diagnostic page; the first failure stops the sequence. Nothing here is validated on the
// device until a boot has shown it. Board constants and their sources are in TouchBoard.h.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <string.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include "BootTime.h"
#include <mach/mach_time.h>
#include <IOKit/IOLocks.h>
#include <pexpert/pexpert.h>
#include "AppsSmmuLock.h"
#include "Nt01NvtContact.h"
extern "C" {
#include "GeniSpi.h"
#include "NvtProtocol.h"
#include "NvtTouchCore.h"
#include "TouchBoard.h"
#include "TouchLid.h"
#include "TouchTrace.h"
#include "SmmuBypass.h"
#include "Nt01TlmmPdc.h"
extern const uint8_t native_touch_firmware[] __attribute__((weak_import));
extern const uint32_t native_touch_firmware_size __attribute__((weak_import));
// KeyboardProbe.cpp: 1 while the keyboard cover is closed over the screen (TouchLid.h).
extern volatile uint32_t native_keyboard_lid_closed __attribute__((weak_import));
}

extern "C" {
char native_touch_rows[4][120];
char native_touch_trace[8][120];
volatile uint32_t native_touch_loop_step;
volatile uint32_t native_touch_stage_req, native_touch_stage_done, native_touch_step, native_touch_frames,
    native_touch_valid, native_touch_contacts, native_touch_hid_reports;
volatile int native_touch_error;
volatile int native_touch_last_x = -1, native_touch_last_y = -1;
// Latest finger set for the HID digitizer source (see NativeHidInput); sequence is odd while being written.
volatile uint32_t native_touch_seq;
volatile uint32_t native_touch_count;
volatile int native_touch_xs[NVT_SLOTS], native_touch_ys[NVT_SLOTS], native_touch_ids[NVT_SLOTS];
// Finished strokes as published (int-150, for edge gestures that did nothing in int-148/149): a ring of {start ms, duration ms, first x, first y,
// last x, last y, frames} in published units (0.1 px, y already mirrored), and the extent every published contact reached {min x, max x,
// min y, max y}. Read by kits/sheng BootLog.c.
volatile int32_t native_touch_strokes[16][7];
volatile uint32_t native_touch_stroke_count;
volatile int32_t native_touch_extent[4] = {0x7fffffff, -1, 0x7fffffff, -1};
extern volatile int native_hid_input_results[8] __attribute__((weak_import));
extern volatile uint32_t native_touch_edge_stats[4] __attribute__((weak_import));
// How the thread waits for the serial engine during a frame read (SpiWait below): [0] 0 polling (touch-spi-irq=0, or the scan has not
// started), 1 sleeping until the engine's interrupt, 2 the interrupt could not be attached, 3 back to polling after kSpiMissLimit
// transfers in a row whose sleep the interrupt did not end near the transfer's end; [1] the attach status; [2] engine interrupts
// taken; [3] transfers that slept; [4] sleeps the interrupt ended; [5] sleeps the deadline ended; [6] microseconds polled from the
// last wake to the end of the transfer, summed over the transfers of [3], and [7] the longest of them.
volatile uint32_t native_touch_spi_wait[8];
int armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));
}

namespace {
struct Region {OSSharedPtr<IOMemoryMap> keep; uintptr_t va = 0;};

bool mapRegion(uint64_t phys, uint64_t length, Region &region) {
    IODeviceMemory *memory = IODeviceMemory::withRange(phys, length);
    if (!memory) return false;
    region.keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    memory->release();
    region.va = region.keep ? static_cast<uintptr_t>(region.keep->getVirtualAddress()) : 0;
    return region.va != 0;
}
uint32_t rd32(uintptr_t base, uint32_t reg) {return *reinterpret_cast<volatile uint32_t *>(base + reg);}
void wr32(uintptr_t base, uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

// The serial engine's DMA master reads and writes two 64 KiB buffers. The apps SMMU is firmware-managed; the stream gets the
// same pass-through mapping the UFS driver uses, so the engine addresses physical memory. Caches are maintained explicitly:
// the DT marks the wrapper dma-coherent, but whether bypass traffic snoops is not assumed.
constexpr size_t kDmaBytes = 64 * 1024;
void cacheRange(void *p, size_t len, int op) {   // 0 clean, 1 clean+invalidate, 2 invalidate
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t line = 4u << ((ctr >> 16) & 15);
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1), end = reinterpret_cast<uintptr_t>(p) + len;
    for (; a < end; a += line) {
        if (op == 0) __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
        else if (op == 1) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        else __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
void dmaClean(void *, void *p, size_t len) {cacheRange(p, len, 0);}
void dmaCleanInval(void *, void *p, size_t len) {cacheRange(p, len, 1);}
void dmaInval(void *, void *p, size_t len) {cacheRange(p, len, 2);}
uint32_t smmuRd(void *ctx, unsigned o) {return rd32(reinterpret_cast<uintptr_t>(ctx), o);}
void smmuWr(void *ctx, unsigned o, uint32_t v) {wr32(reinterpret_cast<uintptr_t>(ctx), o, v);}
int smmuErrorCode(const char *e) {
    static const char *const names[] = {"SMMU AArch64 stage 1 unsupported", "DMA exceeds SMMU address width", "unsupported SMMU geometry",
        "conflicting stream mapping", "reserved context bank is not a bypass bank", "no free stream-match group",
        "SMMU bypass bank readback", "SMMU stream context readback", "SMMU stream mapping readback"};
    for (unsigned i = 0; i < sizeof names / sizeof *names; ++i) if (strcmp(e, names[i]) == 0) return static_cast<int>(i) + 1;
    return 99;
}

uint32_t ioRd(void *ctx, uint32_t reg) {return rd32(reinterpret_cast<uintptr_t>(ctx), reg);}
void ioWr(void *ctx, uint32_t reg, uint32_t value) {wr32(reinterpret_cast<uintptr_t>(ctx), reg, value);}
// A whole frame is 5418 bytes in one transfer: 2.3 ms of clock at 19.2 MHz. Polled through, it kept the touch thread on a core for
// that long in every 8.3 ms frame (iPadOS capture 5cfa7b18a: 2.52 ms from the controller's interrupt to the end of the read; macOS:
// 0.385 s of CPU per second while frames stream). The thread sleeps through such a transfer instead. The engine raises its interrupt
// (spi4: GIC SPI 357, level, in the board devicetree) when a DMA direction is done; the handler masks the line at the GIC, since the
// status that holds it up is read and cleared by the thread, and wakes the thread, which unmasks it again before its next sleep.
// An interrupt can come before the last byte is clocked in (the transmit direction is done once its data has left memory), so
// within kSpiPollTailNs of the computed end the thread polls the rest out as before, and earlier than that it sleeps again, at most
// kSpiSleepsPerTransfer times a transfer. A sleep also ends at the computed end plus kSpiWaitMarginNs, so a lost interrupt costs
// that margin and nothing else. A transfer whose sleep the deadline ended, or that still had more than kSpiEarlyNs to poll after
// its last wake, did not gain from the interrupt: after kSpiMissLimit of those in a row the thread polls for good. Short transfers
// (the frame peek, page selects, host commands) are over before a sleep would pay and are always polled.
constexpr uint32_t kSpiEngineIntid = 32 + 357;
constexpr uint64_t kSpiWaitMarginNs = 300000, kSpiPollTailNs = 150000, kSpiEarlyNs = 500000;
constexpr unsigned kSpiSleepsPerTransfer = 3, kSpiMissLimit = 8;
struct SpiWait {
    bool armed;                 // the interrupt is attached and still trusted
    unsigned sleepsLeft;        // for the transfer running now (0: poll)
    bool slept, woken;          // it slept; the interrupt ended its last sleep
    uint64_t expectedEnd, deadline, pollTail, wokeAt;   // absolute time
    unsigned missed;            // transfers in a row that did not gain from the interrupt
};
SpiWait gSpiWait;
volatile uint32_t gSpiEngineEvents;

// One sleep of the thread that runs the transfer, until the engine interrupts or the transfer's deadline passes.
void engineSleep() {
    SpiWait &w = gSpiWait;
    const uint32_t seen = __atomic_load_n(&gSpiEngineEvents, __ATOMIC_ACQUIRE);
    assert_wait_deadline((event_t)&gSpiEngineEvents, THREAD_UNINT, w.deadline);
    armcpu_spi_mask(kSpiEngineIntid, false);   // a status the engine has raised by now interrupts at once
    wait_result_t result = THREAD_AWAKENED;
    if (__atomic_load_n(&gSpiEngineEvents, __ATOMIC_ACQUIRE) != seen) clear_wait(current_thread(), THREAD_AWAKENED);
    else result = thread_block(THREAD_CONTINUE_NULL);
    w.wokeAt = mach_absolute_time();
    w.slept = true;
    w.woken = result != THREAD_TIMED_OUT;
    if (w.woken) native_touch_spi_wait[4] = native_touch_spi_wait[4] + 1;
    else {
        armcpu_spi_mask(kSpiEngineIntid, true);
        w.sleepsLeft = 0;
        native_touch_spi_wait[5] = native_touch_spi_wait[5] + 1;
    }
}

// The wait between two reads of the engine's status registers. The SPI core asks for 1 us. IODelay blocks the thread for even that
// (assert_wait_deadline and thread_block, one timer interrupt and two context switches per read; int-182: the touch thread was the
// busiest non-idle kernel thread at 0.17 core, its samples all in geni_spi_transfer's polls), so a wait this short spins on the
// counter, unless the transfer is one the thread sleeps through (SpiWait).
void ioDelayUs(void *, unsigned us) {
    if (us > 50) {IODelay(us); return;}
    SpiWait &w = gSpiWait;
    if (w.sleepsLeft) {
        if (mach_absolute_time() + w.pollTail < w.expectedEnd) {--w.sleepsLeft; engineSleep(); return;}
        w.sleepsLeft = 0;
    }
    uint64_t frequency = 0, start = 0, now = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(start));
    const uint64_t ticks = (frequency ? frequency : 19200000) * us / 1000000 + 1;
    do {__asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));} while (now - start < ticks);
}

struct Session {
    Region gccLow, gccS4, gccHalt, gccVote, tlmmIrq, tlmmSpi, wrapper, se, smmu, pdc, apssSpiCfg;
    IOBufferMemoryDescriptor *dmaMem;
    uint64_t dmaPhys;
    uint32_t pdcVer = 0, pdcCfg = 0, spiCfgBefore = 0, spiCfgAfter = 0, gicReadback = 0;
    uint64_t gicRouter = 0;
    int smmuSlot, smmuBank, smmuErr;
    // First transfers as seen on the wire (tx = bytes the driver sent, rx = bytes the engine returned), and the identification
    // result per SPI mode tried.
    unsigned traceN;
    uint32_t traceLen[8];
    uint8_t traceTx[8][8], traceRx[8][10];
    unsigned modeTried, modeUsed;
    // Last six transfers (ring) and the firmware being downloaded, for failures after identification.
    unsigned ringN;
    uint32_t ringLen[6];
    uint8_t ringTx[6][8], ringRx[6][8];
    unsigned fwParts, fwCasc, fwIlm, fwDlm, fwSize;
    // Frame loop evidence.
    uint32_t reads, bad, irqHigh, irqSeen, irqIdle, peeks, fresh, lastType;
    uint8_t head[24], thp[24];
    int mn, mx;
    int loopRc = 99;                  // engine loopback self-test (99 = not run)
    uint8_t loopRx[16];
    uint32_t loopTxIn, loopRxIn;
    uint8_t loopRxLate[8];
    uint32_t reg[16];                  // engine registers read back after the loopback transfer (what the writes left behind)
    uint8_t modeId[4][6];
    int modeRc[4];
    struct geni_spi spi;
    uint8_t *tx = nullptr, *rx = nullptr, *frame = nullptr;
    int16_t *matrix = nullptr;       // 4.8 KB touch matrix (heap: kernel thread stacks are 16 KiB)
    struct nvt_chip chip;
    struct nvt_bus bus;
    struct nvt_touch_core *core = nullptr;
    uint32_t vals[40];
    int lastRc = 0;
    uint32_t lastLen = 0, xIrq = 0, xGeni = 0, xTx = 0, xRx = 0;
    uint64_t levelHz[TB_DFS_LEVELS];
    unsigned level = 0, div = 0;
    uint64_t actualHz = 0;
};

int busXfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len) {
    Session *s = static_cast<Session *>(ctx);
    SpiWait &w = gSpiWait;
    // Half a millisecond of clock or more: the thread sleeps through it.
    const bool sleeps = w.armed && s->actualHz && static_cast<uint64_t>(len) * 8 * 2000 >= s->actualHz;
    if (sleeps) {
        uint64_t clocked = 0, margin = 0;
        nanoseconds_to_absolutetime(static_cast<uint64_t>(len) * 8 * 1000000000ull / s->actualHz, &clocked);
        nanoseconds_to_absolutetime(kSpiWaitMarginNs, &margin);
        nanoseconds_to_absolutetime(kSpiPollTailNs, &w.pollTail);
        w.expectedEnd = mach_absolute_time() + clocked;
        w.deadline = w.expectedEnd + margin;
        w.slept = w.woken = false;
        w.sleepsLeft = kSpiSleepsPerTransfer;
    }
    int rc = geni_spi_transfer(&s->spi, tx, rx, len, 0);
    if (sleeps) {
        w.sleepsLeft = 0;
        if (w.slept) {
            native_touch_spi_wait[3] = native_touch_spi_wait[3] + 1;
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time() - w.wokeAt, &ns);
            const uint32_t polled = static_cast<uint32_t>(ns / 1000);
            native_touch_spi_wait[6] = native_touch_spi_wait[6] + polled;
            if (polled > native_touch_spi_wait[7]) native_touch_spi_wait[7] = polled;
            if (w.woken && ns <= kSpiEarlyNs) w.missed = 0;
            else if (++w.missed >= kSpiMissLimit) {
                w.armed = false;
                armcpu_spi_mask(kSpiEngineIntid, true);
                native_touch_spi_wait[0] = 3;
            }
        }
    }
    {
        unsigned i = s->ringN++ % 6;
        s->ringLen[i] = static_cast<uint32_t>(len);
        for (unsigned k = 0; k < 8; ++k) {
            s->ringTx[i][k] = (tx && k < len) ? tx[k] : 0;
            s->ringRx[i][k] = (rx && k < len && !rc) ? rx[k] : 0;
        }
    }
    if (!rc && s->traceN < 8) {
        unsigned i = s->traceN++;
        s->traceLen[i] = static_cast<uint32_t>(len);
        for (unsigned k = 0; k < 8 && k < len && tx; ++k) s->traceTx[i][k] = tx[k];
        for (unsigned k = 0; k < 10 && k < len && rx; ++k) s->traceRx[i][k] = rx[k];
    }
    if (rc) {   // keep the engine state of the first failure
        if (!s->lastRc) {
            s->lastRc = rc;
            s->lastLen = static_cast<uint32_t>(len);
            // Registers read by the driver just before it cancelled the command (reading them here would show the
            // post-recovery state).
            s->xIrq = s->spi.snap_irq;
            s->xGeni = s->spi.snap_status;
            s->xTx = s->spi.snap_txfs;
            s->xRx = s->spi.snap_rxfs;
        }
    }
    return rc;
}
void busDelay(void *, unsigned ms) {IOSleep(ms);}

void fail(unsigned step, int code) {
    if (!native_touch_error) {native_touch_step = step; native_touch_error = code ? code : -1;}
}

void rows(const Session &s);
void mark(const Session &s, unsigned step) {native_touch_step = step; rows(s);}

// snprintf returns the length it would have written, so a running offset must be clamped before the next append.
struct Out {
    char *p; size_t cap, n;
    void add(const char *fmt, unsigned a = 0, unsigned b = 0) {
        if (n + 1 >= cap) return;
        int w = snprintf(p + n, cap - n, fmt, a, b);
        if (w < 0) return;
        n = (n + static_cast<size_t>(w) >= cap) ? cap - 1 : n + static_cast<size_t>(w);
    }
    void hex(uint8_t v) {add("%02x", v);}
};

void traceRows(const Session &s) {
    const struct nvt_chip &c = s.chip;
    Out d = {native_touch_trace[4], sizeof native_touch_trace[4], 0};
    d.p[0] = 0;
    d.add("TCH dl try%u", c.dl_attempt);
    d.add(" stage%u", c.dl_stage);
    d.add(" rc%d", static_cast<unsigned>(c.dl_rc));
    d.add(" wait%02x", c.dl_wait_value);
    d.add(" polls%u rst", c.dl_polls);
    for (unsigned k = 0; k < 5; ++k) d.hex(c.dl_reset_state[k]);
    d.add(" fw parts%u", s.fwParts);
    d.add(" casc%u", s.fwCasc);
    d.add(" ilm%u", s.fwIlm);
    d.add(" dlm%u", s.fwDlm);
}

void rows(const Session &s) {
    traceRows(s);
    const uint32_t *v = s.vals;
    snprintf(native_touch_rows[0], sizeof native_touch_rows[0],
        "TCH s%u/%u st%u e%d vote%08x h%08x %08x %08x %08x %08x gp%08x dfs%08x",
        native_touch_stage_done, native_touch_stage_req, native_touch_step, native_touch_error,
        v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
    snprintf(native_touch_rows[1], sizeof native_touch_rows[1],
        "TCH p%08x %08x %08x %08x irq%08x wr%08x fw%08x if%08x hw%08x L%u/%u %uHz",
        v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17], s.level, s.div, (unsigned)s.actualHz);
    snprintf(native_touch_rows[2], sizeof native_touch_rows[2],
        "TCH id%02x%02x%02x%02x%02x%02x %.8s v%02x p%04x %ux%u fr%u ok%u c%u %d,%d hid%u",
        s.chip.id[0], s.chip.id[1], s.chip.id[2], s.chip.id[3], s.chip.id[4], s.chip.id[5],
        s.chip.map ? s.chip.map->name : "-", v[18], v[19], v[20], v[21], native_touch_frames, native_touch_valid,
        native_touch_contacts, native_touch_last_x, native_touch_last_y, native_touch_hid_reports);
    snprintf(native_touch_rows[3], sizeof native_touch_rows[3],
        "TCH xf rc%d n%u ev%08x gs%08x tx%08x rx%08x dma t%x r%x ti%x ri%x sm%d/%d/e%d pa%llx",
        s.lastRc, s.lastLen, s.xIrq, s.xGeni, s.xTx, s.xRx, s.spi.snap_dma_tx, s.spi.snap_dma_rx, s.spi.snap_dma_txin,
        s.spi.snap_dma_rxin, s.smmuSlot, s.smmuBank, s.smmuErr, (unsigned long long)s.dmaPhys);
}

struct Stroke {int id, x0, y0, x1, y1, frames; uint64_t t0;};
Stroke strokes[NVT_SLOTS];
unsigned strokeCount;
uint32_t touchMs() {
    return (uint32_t)boot_mach_ms(mach_absolute_time());
}
void trackStrokes(unsigned count, const int *ids, const int *xs, const int *ys) {
    const uint32_t now = touchMs();
    for (unsigned i = 0; i < count; ++i) {
        if (xs[i] < native_touch_extent[0]) native_touch_extent[0] = xs[i];
        if (xs[i] > native_touch_extent[1]) native_touch_extent[1] = xs[i];
        if (ys[i] < native_touch_extent[2]) native_touch_extent[2] = ys[i];
        if (ys[i] > native_touch_extent[3]) native_touch_extent[3] = ys[i];
        unsigned k = 0;
        while (k < strokeCount && strokes[k].id != ids[i]) ++k;
        if (k == strokeCount) {
            if (strokeCount == NVT_SLOTS) continue;
            strokes[strokeCount++] = {ids[i], xs[i], ys[i], xs[i], ys[i], 0, now};
        }
        strokes[k].x1 = xs[i]; strokes[k].y1 = ys[i]; ++strokes[k].frames;
    }
    for (unsigned k = 0; k < strokeCount;) {
        bool live = false;
        for (unsigned i = 0; i < count && !live; ++i) live = ids[i] == strokes[k].id;
        if (live) {++k; continue;}
        volatile int32_t *r = native_touch_strokes[native_touch_stroke_count & 15];
        r[0] = (int32_t)(uint32_t)strokes[k].t0; r[1] = (int32_t)(now - (uint32_t)strokes[k].t0);
        r[2] = strokes[k].x0; r[3] = strokes[k].y0; r[4] = strokes[k].x1; r[5] = strokes[k].y1; r[6] = strokes[k].frames;
        native_touch_stroke_count = native_touch_stroke_count + 1;
        strokes[k] = strokes[--strokeCount];
    }
}

// Whoever consumes the finger set (NativeHidInput) registers a function here; it is called from the thread that published, after the seqlock closes.
// Raw frame-to-frame movement of resting or slow contacts (NvtTouchCore jitter_*): frames, summed steps, largest step, in 0.1 px.
extern "C" {volatile uint32_t native_touch_jitter[3];}
// Fingers held through frames without their blob (NvtTouchCore holds_bridged), lifts by miss reason (none, far, weak, palm, taken),
// then frames of type 2 and type 4, then the smoothed steps of the jitter frames (summed, largest), merges, then the most maxima in a frame, frames that overflowed the
// peak table and frames that moved the reference.
extern "C" {volatile uint32_t native_touch_hold[14];}
// The controller leaves its doze mode at the first touch and then announces a frame for every scan for good, whatever the frame's type;
// the host puts it back (the same host command as after the firmware download) once no finger has been down for three seconds.
// [0] requests, [1] requests the firmware did not take, [2] wakes after the last request, [3] the type of the last frame announced.
extern "C" {volatile uint32_t native_touch_doze[4];}
// Where the touch thread's time goes: [0] wakes, [1] peeks, [2] peeks with no new frame, [3] invalid headers, [4] full reads,
// [5] frames processed, then microseconds in [6] peeks, [7] full reads, [8] processing and publishing.
extern "C" {volatile uint32_t native_touch_cost[9];}
static inline uint64_t touchTicks() {return mach_absolute_time();}
static inline void touchCostAdd(unsigned slot, uint64_t from) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
    native_touch_cost[slot] = native_touch_cost[slot] + (uint32_t)(ns / 1000);
}
static void (*gTouchSink)(void *);
static void *gTouchSinkContext;
extern "C" void native_touch_set_sink(void (*sink)(void *), void *context) {gTouchSinkContext = context; __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);}
static void notifyTouchSink(void *) {
    if (void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE)) sink(gTouchSinkContext);
}
static bool calibrateNt01(void *, uint16_t rawX, uint16_t rawY, int *x, int *y) {
    if (!x || !y || rawX >= 18000u || rawY >= 28800u) return false;
    *x = static_cast<int>(static_cast<uint32_t>(rawX) * 30479u / 17999u);
    *y = static_cast<int>(static_cast<uint32_t>(rawY) * 20319u / 28799u);
    return true;
}
// Set while the scripted input (swipe) holds a contact down: the panel's own empty frames, which it reports about 110 times a second
// with no finger on it, would lift that contact after every scripted frame (int-283: 1247 one-frame strokes, no swipe ever reached the UI).
volatile bool gScriptedDown;
static IOLock *gTouchMailboxLock;
static volatile uint32_t gPhysicalTouchSeen;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
// KeyboardProbe.cpp's lid word (TouchLid.h, declared above): while the cover is closed over the screen, all contacts lift once and
// later frames are dropped, so the cover lying on the glass does not flood WindowServer.
touch_lid_gate gTouchLidGate = TOUCH_LID_GATE_INIT;
#endif
void publish(unsigned count, const nvt_contact *c) {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    if (&native_keyboard_lid_closed) {
        const bool closed = touch_lid_closed_word(__atomic_load_n(&native_keyboard_lid_closed, __ATOMIC_ACQUIRE));
        switch (touch_lid_gate_step(&gTouchLidGate, closed)) {
        case TouchLidDrop: return;
        case TouchLidRelease: count = 0; break;
        case TouchLidPass: break;
        }
    }
#endif
    int ids[NVT_SLOTS], xs[NVT_SLOTS], ys[NVT_SLOTS];
    for (unsigned i = 0; i < count && i < NVT_SLOTS; ++i) {
        ids[i] = c[i].tracking_id; xs[i] = c[i].x; ys[i] = c[i].y < 0 ? c[i].y : (20319 - (c[i].y > 20319 ? 20319 : c[i].y));
    }
    if (gTouchMailboxLock) IOLockLock(gTouchMailboxLock);
    trackStrokes(count < NVT_SLOTS ? count : NVT_SLOTS, ids, xs, ys);
    native_touch_seq = native_touch_seq + 1;
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_count = count;
    for (unsigned i = 0; i < count && i < NVT_SLOTS; ++i) {
        native_touch_xs[i] = c[i].x;
        // Panel photograph (v94): X is correct and Y is mirrored, so publish Y from the other edge (axis maximum 20320).
        native_touch_ys[i] = c[i].y < 0 ? c[i].y : (20319 - (c[i].y > 20319 ? 20319 : c[i].y));
        native_touch_ids[i] = c[i].tracking_id;
    }
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = native_touch_seq + 1;
    if (gTouchMailboxLock) IOLockUnlock(gTouchMailboxLock);
    notifyTouchSink(nullptr);
}
static bool publishPhysical(const nt01touch::State &st, const nt01touch::Mailbox &boxNoSink,
                            unsigned *outCount, uint16_t *outRawX, uint16_t *outRawY, int *outCalX, int *outCalY) {
    int ids[nt01touch::maxFingers], xs[nt01touch::maxFingers], ys[nt01touch::maxFingers];
    unsigned cnt = 0;
    uint16_t rx = 0, ry = 0;
    for (unsigned i = 0; i < nt01touch::maxFingers && cnt < NVT_SLOTS; ++i) {
        if (!(st.mask & (1u << i))) continue;
        if (calibrateNt01(nullptr, st.slots[i].x, st.slots[i].y, &xs[cnt], &ys[cnt])) {
            if (cnt == 0) { rx = st.slots[i].x; ry = st.slots[i].y; }
            ids[cnt++] = static_cast<int>(i + 1);
        }
    }
    bool published = false;
    if (gTouchMailboxLock) IOLockLock(gTouchMailboxLock);
    published = nt01touch::publish(st, boxNoSink, calibrateNt01, nullptr);
    if (published) {
        native_touch_contacts = cnt;
        if (cnt > 0) {
            native_touch_last_x = xs[0];
            native_touch_last_y = ys[0];
        }
        trackStrokes(cnt, ids, xs, ys);
    }
    if (gTouchMailboxLock) IOLockUnlock(gTouchMailboxLock);
    if (published) notifyTouchSink(nullptr);
    if (outCount) *outCount = cnt;
    if (outRawX) *outRawX = rx;
    if (outRawY) *outRawY = ry;
    if (outCalX) *outCalX = cnt > 0 ? xs[0] : -1;
    if (outCalY) *outCalY = cnt > 0 ? ys[0] : -1;
    return published;
}

bool snapshot(Session &s) {
    mark(s, 1);
    if (!mapRegion(TB_GCC_BASE + 0x0000, 0x1000, s.gccLow) || !mapRegion(TB_GCC_BASE + 0x18000, 0x1000, s.gccS4) ||
        !mapRegion(TB_GCC_BASE + 0x23000, 0x1000, s.gccHalt) || !mapRegion(TB_GCC_BASE + 0x52000, 0x1000, s.gccVote) ||
        !mapRegion(TB_TLMM_BASE + tb_tlmm_ctl(TB_GPIO_IRQ), 0x1000, s.tlmmIrq) ||
        !mapRegion(TB_TLMM_BASE + tb_tlmm_ctl(TB_GPIO_SPI_MISO), 4 * TB_GPIO_STRIDE, s.tlmmSpi)) {
        fail(1, -12);
        return false;
    }
    uint32_t *v = s.vals;
    v[0] = rd32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfff);
    v[1] = rd32(s.gccHalt.va, TB_HALT_M_AHB & 0xfff);
    v[2] = rd32(s.gccHalt.va, TB_HALT_S_AHB & 0xfff);
    v[3] = rd32(s.gccHalt.va, TB_HALT_CORE & 0xfff);
    v[4] = rd32(s.gccHalt.va, TB_HALT_CORE_2X & 0xfff);
    v[5] = rd32(s.gccS4.va, TB_HALT_S4 & 0xfff);
    v[6] = rd32(s.gccLow.va, TB_GCC_GPLL0_MODE);
    v[7] = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_DFSR_CMD) & 0xfff);
    v[8] = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_CFG) & 0xfff);
    for (unsigned l = 0; l < TB_DFS_LEVELS; ++l) {
        uint32_t cfg = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_PERF_CFG(l)) & 0xfff);
        uint32_t m = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_PERF_M(l)) & 0xfff);
        uint32_t n = rd32(s.gccS4.va, (TB_S4_RCG + TB_RCG_PERF_N(l)) & 0xfff);
        s.levelHz[l] = tb_dfs_level_hz(cfg, m, n);
        if (l < 4) s.vals[24 + l] = cfg;
    }
    for (unsigned i = 0; i < 4; ++i) v[9 + i] = rd32(s.tlmmSpi.va, i * TB_GPIO_STRIDE);
    v[13] = rd32(s.tlmmIrq.va, 4);
    return true;
}

bool enable(Session &s) {
    mark(s, 2);
    // GPLL0 feeds the DFS levels; vote for it (a shared vote, not an exclusive enable) and wait for lock.
    wr32(s.gccVote.va, TB_GCC_GPLL0_ENABLE & 0xfff, rd32(s.gccVote.va, TB_GCC_GPLL0_ENABLE & 0xfff) | 1u);
    for (unsigned i = 0; i < 10000 && !(rd32(s.gccLow.va, TB_GCC_GPLL0_MODE) & (1u << 31)); ++i) IODelay(10);
    s.vals[6] = rd32(s.gccLow.va, TB_GCC_GPLL0_MODE);
    wr32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfff, rd32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfff) | TB_VOTE_ALL);
    // Branches with hardware clock gating (bit 1) show CLK_OFF while idle and wake on access, so only a branch
    // without that bit must have CLK_OFF clear.
    auto running = [](uint32_t cbcr) {return !(cbcr & TB_CBCR_CLK_OFF) || (cbcr & 2u);};
    bool ok = false;
    for (unsigned i = 0; i < 2000 && !ok; ++i) {
        ok = running(rd32(s.gccHalt.va, TB_HALT_M_AHB & 0xfff)) && running(rd32(s.gccHalt.va, TB_HALT_S_AHB & 0xfff)) &&
             !(rd32(s.gccHalt.va, TB_HALT_CORE & 0xfff) & TB_CBCR_CLK_OFF) &&
             !(rd32(s.gccHalt.va, TB_HALT_CORE_2X & 0xfff) & TB_CBCR_CLK_OFF) &&
             !(rd32(s.gccS4.va, TB_HALT_S4 & 0xfff) & TB_CBCR_CLK_OFF);
        if (!ok) IODelay(10);
    }
    s.vals[0] = rd32(s.gccVote.va, TB_GCC_VOTE_ENABLE & 0xfff);
    s.vals[1] = rd32(s.gccHalt.va, TB_HALT_M_AHB & 0xfff);
    s.vals[2] = rd32(s.gccHalt.va, TB_HALT_S_AHB & 0xfff);
    s.vals[3] = rd32(s.gccHalt.va, TB_HALT_CORE & 0xfff);
    s.vals[4] = rd32(s.gccHalt.va, TB_HALT_CORE_2X & 0xfff);
    s.vals[5] = rd32(s.gccS4.va, TB_HALT_S4 & 0xfff);
    if (!ok) {fail(2, -110); return false;}   // never touch the engine without running clocks
    const uint32_t cfg = tb_pin_cfg(TB_FUNC_QUP1_SE4, TB_DRIVE_6MA);
    for (unsigned i = 0; i < 4; ++i) wr32(s.tlmmSpi.va, i * TB_GPIO_STRIDE, cfg);
    for (unsigned i = 0; i < 4; ++i) s.vals[9 + i] = rd32(s.tlmmSpi.va, i * TB_GPIO_STRIDE);
    mark(s, 3);   // the next accesses touch the engine: if the page freezes here, the engine access hung
    if (!mapRegion(TB_QUP_WRAPPER_BASE, 0x2000, s.wrapper) || !mapRegion(TB_SE_BASE, TB_SE_SIZE, s.se)) {fail(3, -12); return false;}
    s.spi.se = (struct geni_io){reinterpret_cast<void *>(s.se.va), ioRd, ioWr, ioDelayUs};
    s.spi.wrapper = (struct geni_io){reinterpret_cast<void *>(s.wrapper.va), ioRd, ioWr, ioDelayUs};
    mark(s, 31);   // first engine register read
    int r = geni_spi_read_info(&s.spi);
    s.vals[14] = s.spi.info.qup_hw_version;
    s.vals[15] = s.spi.info.fw_revision;
    s.vals[16] = s.spi.info.if_disable;
    s.vals[17] = s.spi.info.hw_param0;
    if (r) {fail(3, r); return false;}
    return true;
}

bool prepareDma(Session &s) {
    mark(s, 41);
    s.dmaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
                                                               2 * kDmaBytes, 0xfffffff000ULL);
    if (!s.dmaMem || s.dmaMem->prepare() != kIOReturnSuccess) {fail(41, -12); return false;}
    mark(s, 42);
    addr64_t seg_len = 0;
    s.dmaPhys = s.dmaMem->getPhysicalSegment(0, &seg_len);
    uint8_t *virt = static_cast<uint8_t *>(s.dmaMem->getBytesNoCopy());
    if (!virt || !s.dmaPhys || seg_len < 2 * kDmaBytes) {fail(42, -14); return false;}
    // Cached allocation (kIOMapInhibitCache on RAM above 4 GiB panics in phystokv_range: the cache-attribute path truncates the
    // page number to 32 bits), so the engine's view is made coherent with explicit cache maintenance.
    memset(virt, 0, 2 * kDmaBytes);
    cacheRange(virt, 2 * kDmaBytes, 1);
    if (!mapRegion(TB_APPS_SMMU_BASE, TB_APPS_SMMU_SIZE, s.smmu)) {fail(43, -12); return false;}
    mark(s, 43);
    AppsSmmuLock smmuGuard;
    if (!smmuGuard.ready()) {fail(43, -12); return false;}
    struct smmu_io io = {reinterpret_cast<void *>(s.smmu.va), smmuRd, smmuWr};
    struct smmu_plan plan = smmu_plan_bypass(&io, TB_QUP_SMMU_SID, s.dmaPhys, 2 * kDmaBytes);
    s.smmuSlot = static_cast<int>(plan.slot); s.smmuBank = static_cast<int>(plan.bank);
    if (plan.error) {s.smmuErr = smmuErrorCode(plan.error); fail(43, -100 - s.smmuErr); return false;}
    const char *e = smmu_configure_bypass(&io, &plan, TB_QUP_SMMU_SID);
    if (e) {s.smmuErr = smmuErrorCode(e); fail(44, -100 - s.smmuErr); return false;}
    s.spi.use_dma = 1;
    s.spi.dma.ctx = nullptr;
    s.spi.dma.clean = dmaClean;
    s.spi.dma.clean_inval = dmaCleanInval;
    s.spi.dma.inval = dmaInval;
    s.spi.dma.tx_virt = virt;
    s.spi.dma.rx_virt = virt + kDmaBytes;
    s.spi.dma.tx_phys = s.dmaPhys;
    s.spi.dma.rx_phys = s.dmaPhys + kDmaBytes;
    s.spi.dma.size = kDmaBytes;
    return true;
}

bool openBus(Session &s, unsigned hz) {
    mark(s, 4);
    s.spi.poll_limit = 400000;
    s.spi.poll_only = 2;             // keep the top-level IRQ enable: the status registers must stay visible to the poll
    // v53-v55 hardware: FIFO_IF_DISABLE=1 and the register that controls it (0x2008) aborts on access, so FIFO transfers
    // cannot be used; the SE DMA engine is the host-visible path.
    if (s.spi.info.fifo_disabled && !prepareDma(s)) return false;
    int r = geni_spi_init(&s.spi);
    if (r) {fail(4, r); return false;}
    (void)hz;
    return true;
}

bool configureClock(Session &s, unsigned hz) {
    struct tb_clock_choice choice = {};
    if (tb_choose_clock(s.levelHz, TB_DFS_LEVELS, s.spi.oversampling, hz, &choice)) {fail(5, -22); return false;}
    s.level = choice.level;
    s.div = choice.div;
    s.actualHz = choice.actual_hz;
    // The divider arithmetic lives in the GENI library; the DFS level is selected through GENI_CLK_SEL.
    int r = geni_spi_set_clock(&s.spi, hz, static_cast<unsigned>(choice.sclk_hz), choice.level);
    if (r) {fail(5, r); return false;}
    r = geni_spi_setup(&s.spi, TB_SPI_MODE, 0);
    if (r) {fail(5, r); return false;}
    return true;
}
}  // namespace

// The touch interrupt (GPIO 25): registers per pin at TLMM + 0x1000 * pin, as pinctrl-msm.c / pinctrl-sm8550.c define them: +0x4 IN_OUT (bit 0 the
// level), +0x8 INTR_CFG (bit 0 enable, bit 1 polarity, bits 3:2 detection 0 level / 1 rising / 2 falling / 3 both, bit 4 raw status enable, bits 7:5
// target, 3 = the application processor), +0xc INTR_STATUS (bit 0; acknowledged by writing 0, the sm8550 groups set no intr_ack_high). All TLMM
// pin interrupts share the summary SPI 208 (sm8550.dtsi tlmm interrupts, level high), INTID 240.
extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" int armcpu_spi_share(uint32_t, void (*)(void *), void *) __attribute__((weak_import));
extern "C" {volatile uint32_t native_touch_irq_stats[4];}   // [0] 0 not armed, 1 armed, 2 attach failed, [1] interrupts, [2] spurious, [3] attach status
static volatile uint32_t gTouchIrqEvents, gTouchIrqBurst;
static volatile uint32_t *gTouchPin;
static void initPathTrace() {}
extern "C" const touch_trace_row *sheng_touch_trace_freeze(uint32_t *total) { if (total) *total = 0; return nullptr; }

static void touchIrq(void *) {
    native_touch_irq_stats[1] = native_touch_irq_stats[1] + 1;
    if (__atomic_add_fetch(&gTouchIrqBurst, 1u, __ATOMIC_RELAXED) > 4096u) {
        if (armcpu_spi_mask) armcpu_spi_mask(TB_TOUCH_INTID, true);
        native_touch_irq_stats[0] = 9;
        return;
    }
    __atomic_fetch_add(&gTouchIrqEvents, 1, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gTouchIrqEvents);
}
static bool armTouchIrq(Session &s) {
    gTouchPin = reinterpret_cast<volatile uint32_t *>(s.tlmmIrq.va);
    gTouchPin[0] = gTouchPin[0] & ~((1u << 9) | (15u << 2));   // GPIO mux=0, OE=0 while preserving board pull
    uint32_t intrCfg = gTouchPin[0x8 / 4] & ~1u;             // keep summary INTR_ENABLE off; route via PDC pin 86 -> GIC SPI 566
    if (intrCfg & TB_TLMM_INTR_WAKEUP_PRESENT) intrCfg |= TB_TLMM_INTR_WAKEUP_EN;
    gTouchPin[0x8 / 4] = intrCfg;
    gTouchPin[0xc / 4] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    if (nt01_tlmm_init() != 0) {native_touch_irq_stats[0] = 2; native_touch_irq_stats[3] = 0xfff0; return false;}
    struct nt01_pdc_attach_info pdcInfo = {};
    const int rc = nt01_pdc_configure_and_attach(TB_PDC_TOUCH_PIN, NT01_PDC_EDGE_RISING, touchIrq, nullptr, &pdcInfo);
    s.pdcVer = pdcInfo.pdc_ver;
    s.spiCfgBefore = pdcInfo.spi_cfg_before;
    s.spiCfgAfter = pdcInfo.spi_cfg_after;
    s.gicReadback = pdcInfo.gic_readback;
    s.gicRouter = pdcInfo.gic_router;
    s.pdcCfg = pdcInfo.pdc_cfg;
    native_touch_irq_stats[3] = (uint32_t)rc;
    if (rc) {native_touch_irq_stats[0] = 2; return false;}
    native_touch_irq_stats[0] = 1;
    return true;
}

// The serial engine's interrupt (SpiWait). Disabled by default on NT01 because 110B point frames take ~91 us at 9.6 MHz.
static void spiEngineIrq(void *) {
    armcpu_spi_mask(kSpiEngineIntid, true);
    native_touch_spi_wait[2] = native_touch_spi_wait[2] + 1;
    __atomic_fetch_add(&gSpiEngineEvents, 1, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gSpiEngineEvents);
}
static void armSpiEngineIrq(Session &s) {
    unsigned wanted = 0;
    PE_parse_boot_argn("touch-spi-irq", &wanted, sizeof wanted);
    if (!wanted || !s.spi.use_dma) return;
    if (!armcpu_spi_attach || !armcpu_spi_mask) {native_touch_spi_wait[0] = 2; native_touch_spi_wait[1] = 0xffff; return;}
    const int rc = armcpu_spi_attach(kSpiEngineIntid, false, spiEngineIrq, nullptr, nullptr, nullptr);
    native_touch_spi_wait[1] = static_cast<uint32_t>(rc);
    if (rc) {native_touch_spi_wait[0] = 2; return;}
    armcpu_spi_mask(kSpiEngineIntid, true);
    gSpiWait.armed = true;
    native_touch_spi_wait[0] = 1;
}

static void logTouchRows(const char *tag) {
    IOLog("NT01_TOUCH[%s]: %s | %s\n", tag, native_touch_rows[0], native_touch_rows[1]);
    IOLog("NT01_TOUCH[%s]: %s | %s | %s\n", tag, native_touch_rows[2], native_touch_rows[3], native_touch_trace[4]);
}

static void touchThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(),"touch");
    Session *s = static_cast<Session *>(IOMallocType(Session));
    if (!s) {fail(0, -12); return;}
    bzero(s, sizeof *s);
    unsigned stage = native_touch_stage_req, hz = TB_SPI_DEFAULT_HZ;
    PE_parse_boot_argn("touch-hz", &hz, sizeof hz);
    if (hz < 100000 || hz > TB_SPI_MAX_HZ) hz = TB_SPI_DEFAULT_HZ;
    do {
        if (!snapshot(*s)) break;
        native_touch_stage_done = 1;
        rows(*s);
        logTouchRows("s1");
        if (stage < 2) break;
        if (!enable(*s)) break;
        native_touch_stage_done = 2;
        rows(*s);
        logTouchRows("s2");
        if (stage < 3) break;
        if (!openBus(*s, hz) || !configureClock(*s, hz)) break;
        s->tx = static_cast<uint8_t *>(IOMalloc(NVT_TRANSFER_LEN + 8));
        s->rx = static_cast<uint8_t *>(IOMalloc(NVT_READ_MAX + 2));
        s->frame = static_cast<uint8_t *>(IOMalloc(NVT_POINT_FRAME_LEN + 16));
        if (!s->tx || !s->rx || !s->frame) {fail(6, -12); break;}
        s->bus = (struct nvt_bus){s, busXfer, busDelay};
        s->chip = {};
        s->chip.bus = &s->bus;
        s->chip.scratch = s->tx;
        s->chip.rxbuf = s->rx;
        s->chip.nt01_point_mode = 1;
        mark(*s, 7);
        {
            static const uint8_t pattern[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00};
            {volatile uint8_t *pre = s->spi.dma.rx_virt; for (unsigned k = 0; k < 64; ++k) pre[k] = 0x5a;}
            geni_spi_setup(&s->spi, GENI_SPI_LOOP, 0);
            s->loopRc = geni_spi_transfer(&s->spi, pattern, s->rx, sizeof pattern, 0);
            for (unsigned k = 0; k < 16; ++k) s->loopRx[k] = s->rx[k];
            s->loopTxIn = s->spi.last_tx_in;
            s->loopRxIn = s->spi.last_rx_in;
            IODelay(2000);
            {volatile uint8_t *late = s->spi.dma.rx_virt; for (unsigned k = 0; k < 8; ++k) s->loopRxLate[k] = late[k];}
            static const uint32_t regs[16] = {SE_DMA_TX_PTR_L, SE_DMA_TX_PTR_H, SE_DMA_TX_ATTR, SE_DMA_TX_LEN, SE_DMA_RX_PTR_L,
                SE_DMA_RX_PTR_H, SE_DMA_RX_ATTR, SE_DMA_RX_LEN, SE_GENI_DMA_MODE_EN, SE_SPI_LOOPBACK, SE_GSI_EVENT_EN, SE_IRQ_EN,
                SE_DMA_TX_IRQ_STAT, SE_DMA_RX_IRQ_STAT, SE_GENI_STATUS, SE_GENI_M_IRQ_STATUS};
            for (unsigned k = 0; k < 16; ++k) s->reg[k] = ioRd(s->spi.se.ctx, regs[k]);
            geni_spi_setup(&s->spi, 0, 0);
            rows(*s);
            IOLog("NT01_TOUCH[loop]: rc=%d rx=%02x%02x%02x%02x%02x%02x%02x%02x\n",
                  s->loopRc, s->loopRx[0], s->loopRx[1], s->loopRx[2], s->loopRx[3],
                  s->loopRx[4], s->loopRx[5], s->loopRx[6], s->loopRx[7]);
        }
        unsigned forced = 4;
        PE_parse_boot_argn("touch-mode", &forced, sizeof forced);
        static const unsigned order[4] = {0, 3, 1, 2};
        int r = NVT_ERR_CHIP;
        for (unsigned i = 0; i < 4 && r; ++i) {
            unsigned m = forced < 4 ? forced : order[i];
            geni_spi_setup(&s->spi, ((m & 1) ? GENI_SPI_CPHA : 0) | ((m & 2) ? GENI_SPI_CPOL : 0), 0);
            s->chip = {};
            s->chip.bus = &s->bus;
            s->chip.scratch = s->tx;
            s->chip.rxbuf = s->rx;
            s->chip.nt01_point_mode = 1;
            r = nvt_identify(&s->chip);
            s->modeId[i][0] = s->chip.id[0]; s->modeId[i][1] = s->chip.id[1]; s->modeId[i][2] = s->chip.id[2];
            s->modeId[i][3] = s->chip.id[3]; s->modeId[i][4] = s->chip.id[4]; s->modeId[i][5] = s->chip.id[5];
            s->modeRc[i] = r;
            s->modeTried = i + 1;
            s->modeUsed = m;
            rows(*s);
            if (forced < 4) break;
        }
        if (r) {fail(7, r); rows(*s); break;}
        native_touch_stage_done = 3;
        rows(*s);
        logTouchRows("s3");
        if (stage < 4) break;
        if (!&native_touch_firmware || !&native_touch_firmware_size || !native_touch_firmware_size) {fail(8, -2); break;}
        mark(*s, 8);
        struct nvt_fw fw;
        r = nvt_fw_parse(&fw, native_touch_firmware, native_touch_firmware_size);
        if (r) {fail(8, r); break;}
        s->fwParts = fw.count; s->fwCasc = static_cast<unsigned>(fw.cascade_2nd_header);
        s->fwIlm = fw.part[0].size; s->fwDlm = fw.part[1].size; s->fwSize = static_cast<unsigned>(native_touch_firmware_size);
        mark(*s, 9);
        s->chip.reset_retries = 60;
        r = nvt_download_firmware(&s->chip, &fw);
        if (r) {fail(9, r); rows(*s); break;}
        mark(*s, 10);
        struct nvt_fw_info info;
        r = nvt_start_point_scanning(&s->chip, &info);
        s->vals[18] = info.fw_ver;
        s->vals[19] = info.pid;
        s->vals[20] = info.x_num;
        s->vals[21] = info.y_num;
        IOLog("NT01_TOUCH_FWINFO: rc=%d ver=0x%02x pid=0x%04x xy=%ux%u abs=%ux%u def=%d map=%s irqCtl=0x%08x irqIo=0x%08x\n",
              r, info.fw_ver, info.pid, info.x_num, info.y_num, info.abs_x_max, info.abs_y_max, info.defaulted,
              s->chip.map ? s->chip.map->name : "-", rd32(s->tlmmIrq.va, 0), rd32(s->tlmmIrq.va, 4));
        if (r && r != NVT_ERR_FW) {fail(10, r); rows(*s); break;}
        native_touch_stage_done = 4;
        rows(*s);
        logTouchRows("s4");
        mark(*s, 11);
        unsigned tick = 0, esdCount = 0, loggedEvents = 0;
        unsigned pollOnly = 0;
        PE_parse_boot_argn("touch-poll", &pollOnly, sizeof pollOnly);
        initPathTrace();
        const bool irqArmed = !pollOnly && armTouchIrq(*s);
        armSpiEngineIrq(*s);
        IOLog("NT01_TOUCH_IRQ: armed=%d intid=%u pdcVer=0x%x pdcCfg=0x%x spiCfg=0x%x->0x%x gicRb=0x%x gicRtr=0x%llx irqCtl=0x%x irqCfg=0x%x irqSt=0x%x stats=%u/%u/%u/0x%x\n",
              irqArmed ? 1 : 0, TB_TOUCH_INTID, s->pdcVer, s->pdcCfg,
              s->spiCfgBefore, s->spiCfgAfter, s->gicReadback, (unsigned long long)s->gicRouter,
              rd32(s->tlmmIrq.va, 0), rd32(s->tlmmIrq.va, 8), rd32(s->tlmmIrq.va, 12),
              native_touch_irq_stats[0], native_touch_irq_stats[1],
              native_touch_irq_stats[2], native_touch_irq_stats[3]);
        const nt01touch::Mailbox boxNoSink = {
            &native_touch_seq, &native_touch_count, native_touch_ids, native_touch_xs, native_touch_ys,
            NVT_SLOTS, nullptr, nullptr
        };
        nt01touch::State ptState{};
        nt01touch::Changes ptChanges{};
        uint32_t seen = __atomic_load_n(&gTouchIrqEvents, __ATOMIC_ACQUIRE);
        bool initialDrain = (rd32(s->tlmmIrq.va, 4) & 1) != 0;
        for (;;) {
            if (irqArmed && !initialDrain) {
                assert_wait((event_t)&gTouchIrqEvents, THREAD_UNINT);
                if (__atomic_load_n(&gTouchIrqEvents, __ATOMIC_ACQUIRE) != seen) clear_wait(current_thread(), THREAD_AWAKENED);
                else thread_block(THREAD_CONTINUE_NULL);
            }
            initialDrain = false;
            native_touch_cost[0] = native_touch_cost[0] + 1;
            for (;;) {
                seen = __atomic_load_n(&gTouchIrqEvents, __ATOMIC_ACQUIRE);
                __atomic_store_n(&gTouchIrqBurst, 0u, __ATOMIC_RELAXED);
                native_touch_loop_step = 1;
                const bool high = (rd32(s->tlmmIrq.va, 4) & 1) != 0;
                s->irqHigh = high;
                if (high) ++s->irqSeen;
                native_touch_loop_step = 4;
                const uint64_t readAt = touchTicks();
                if (nvt_read_point_frame(&s->chip, s->frame)) {
                    fail(11, NVT_ERR_BUS);
                    (void)nvt_set_page(&s->chip, s->chip.map->event_buf);
                    break;
                }
                touchCostAdd(7, readAt);
                native_touch_cost[4] = native_touch_cost[4] + 1;
                native_touch_loop_step = 5;
                ++s->reads;
                for (unsigned q = 0; q < 24; ++q) s->head[q] = s->frame[q];
                const uint64_t processAt = touchTicks();
                const auto st = nt01touch::decode(s->frame, nt01touch::frameBytes, nt01touch::maxFingers, ptState, ptChanges);
                s->lastType = static_cast<unsigned>(st);
                if (st == nt01touch::Status::special) {
                    if (s->frame[1] == 0xfd || s->frame[1] == 0xfe) {
                        if (++esdCount > 10) {
                            esdCount = 0;
                            IOLog("NT01_TOUCH: FW ESD reset 0x%02x, re-downloading\n", s->frame[1]);
                            if (!nvt_download_firmware(&s->chip, &fw)) {
                                (void)nvt_set_page(&s->chip, s->chip.map->event_buf);
                                if (ptState.mask != 0) {
                                    ptState = {};
                                    ptChanges = {};
                                    publishPhysical(ptState, boxNoSink, nullptr, nullptr, nullptr, nullptr, nullptr);
                                }
                            }
                        }
                    }
                    break;
                }
                if (st != nt01touch::Status::ok) {
                    ++s->bad;
                    native_touch_cost[3] = native_touch_cost[3] + 1;
                    (void)nvt_set_page(&s->chip, s->chip.map->event_buf);
                    break;
                }
                esdCount = 0;
                native_touch_valid = native_touch_valid + 1;
                native_touch_frames = native_touch_frames + 1;
                if (ptState.mask != 0) __atomic_store_n(&gPhysicalTouchSeen, 1u, __ATOMIC_RELEASE);
                if ((ptState.mask != 0 || ptChanges.up != 0) && !gScriptedDown) {
                    unsigned cnt = 0;
                    uint16_t rawX = 0, rawY = 0;
                    int calX = -1, calY = -1;
                    if (publishPhysical(ptState, boxNoSink, &cnt, &rawX, &rawY, &calX, &calY)) {
                        if ((ptChanges.down || ptChanges.up) && loggedEvents < 64) {
                            ++loggedEvents;
                            IOLog("NT01_TOUCH_EV: mask=0x%03x dn=0x%x up=0x%x c=%u raw=%u,%u cal=%d,%d hid=%u irq=%u\n",
                                  ptState.mask, ptChanges.down, ptChanges.up, cnt,
                                  rawX, rawY, calX, calY, native_touch_hid_reports, native_touch_irq_stats[1]);
                        }
                    }
                }
                touchCostAdd(8, processAt);
                native_touch_cost[5] = native_touch_cost[5] + 1;
                if ((++tick & 31) == 0) rows(*s);
                if (!irqArmed || __atomic_load_n(&gTouchIrqEvents, __ATOMIC_ACQUIRE) == seen) break;
            }
            if (!irqArmed) IOSleep(pollOnly ? 5 : 10);
        }
    } while (0);
    rows(*s);
    if (native_touch_error) logTouchRows("err");
}

// Scripted input for unattended frame-rate measurement (boot argument swipe=<seconds after the touch probe starts>), sent through the
// same publish path as the panel: 24 swipes across the middle of the home screen (left to right first, so it pages 1 <-> 2 and ends where it
// began), then a tap on the first icon of page 2 (Clock), and after 12 s a swipe up from the bottom edge back home; the swap timeline records
// each animation; a last swipe returns to page 1 for the closing screenshot. [0] swipes done, [1] first swipe start ms, [2] last action end ms, [3] frames published, [4] app tap ms, [5] home swipe ms.
// Coordinates are published units (0.1 panel px, UI y = 20319 - raw y).
// Tracking ids stay in the panel's own range (1..8): backboardd drops a path whose index reaches its MAX_PATH_COUNT (int-242: ids 200..219
// were refused 5088 times, so the swipes never measured real touch handling).
extern "C" {volatile uint32_t native_swipe_stats[16];}
// legacy swipeThread trimmed for __PRELINK_TEXT headroom


extern "C" {
extern volatile uint32_t native_legacy_transfer_calls;
extern volatile uint32_t native_legacy_retirement_calls;
extern volatile uint32_t native_touch_edge_install[3] __attribute__((weak_import));
extern volatile uint32_t native_hid_input_events[8] __attribute__((weak_import));
extern volatile int native_hid_input_results[8] __attribute__((weak_import));
extern volatile uint32_t native_legacy_swapstat[16] __attribute__((weak_import));
extern volatile uint32_t native_legacy_vsync_count __attribute__((weak_import));
extern uint32_t nt01_gpu_smmu_fsr_read(void) __attribute__((weak_import));
}

extern "C" {
extern volatile uint64_t native_gop_gpu_completions __attribute__((weak_import));
extern volatile uint64_t (*native_legacy_ring)[2] __attribute__((weak_import));
extern volatile uint32_t native_legacy_ring_cap __attribute__((weak_import));
extern volatile uint32_t native_legacy_ring_count __attribute__((weak_import));
extern void nt01_cpufreq_log(const char *tag) __attribute__((weak_import));
extern volatile uint32_t nt01_hw_split_stats[4] __attribute__((weak_import));
extern volatile uint32_t nt01_bofree_drains __attribute__((weak_import));
extern volatile uint64_t nt01_hw_prof[12] __attribute__((weak_import));
extern volatile uint32_t nt01_hw_pace_stats[3] __attribute__((weak_import));
extern volatile uint64_t nt01_hw_split_gpu[6] __attribute__((weak_import));
extern volatile uint64_t nt01_hw_preempt_stats[6] __attribute__((weak_import));
extern volatile uint32_t native_legacy_direct[14] __attribute__((weak_import));
extern volatile uint32_t native_legacy_fence_exact[2] __attribute__((weak_import));
extern volatile uint64_t nt01_abi_prof[16] __attribute__((weak_import));
extern volatile uint64_t native_adreno_maint_walk[8] __attribute__((weak_import));
extern volatile uint32_t sheng_edge_cross_type_steals[2] __attribute__((weak_import));
extern volatile uint32_t sheng_edge_idle_beside_excess[2] __attribute__((weak_import));
extern volatile uint32_t sheng_edge_idle_beside_queued[2][8] __attribute__((weak_import));
}

#include "Nt01UsbTouch.inc"

static inline void delayUsExact(uint32_t us) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(us, kMicrosecondScale, &deadline);
    clock_delay_until(deadline);
}

static void strokeFast(int id, int x0, int uiY0, int x1, int uiY1, unsigned frames, uint32_t stepUs) {
    nvt_contact c = {};
    c.tracking_id = id; c.peak = 100; c.area = 10; c.weight = 100;
    gScriptedDown = true;
    uint64_t nextDeadline = mach_absolute_time();
    uint64_t stepAbs = 0;
    nanoseconds_to_absolutetime((uint64_t)stepUs * 1000ULL, &stepAbs);
    for (unsigned f = 0; f <= frames; ++f) {
        c.x = x0 + (x1 - x0) * (int)f / (int)frames;
        c.y = 20319 - (uiY0 + (uiY1 - uiY0) * (int)f / (int)frames);
        publish(1, &c);
        native_swipe_stats[3] = native_swipe_stats[3] + 1;
        nextDeadline += stepAbs;
        clock_delay_until(nextDeadline);
    }
    gScriptedDown = false;
    publish(0, &c);
    native_swipe_stats[2] = touchMs();
}

struct BenchSnap {
    uint64_t t, gop;
    uint32_t xfer, vt, vl, v8, bfd;
    uint64_t hw[12], abi[16], mw[5];
};

static inline uint64_t gopCountNow() {
    return &native_gop_gpu_completions ? native_gop_gpu_completions : 0ULL;
}

static inline uint32_t swapCountNow() {
    const uint32_t x = native_legacy_transfer_calls;
    const uint32_t r = native_legacy_retirement_calls;
    return r > x ? r : x;
}

static BenchSnap benchStart() {
    BenchSnap s{};
    if (&nt01_hw_split_stats) {
        s.vt = nt01_hw_split_stats[0];
        s.vl = nt01_hw_split_stats[1];
        s.v8 = nt01_hw_split_stats[2];
    }
    s.bfd = &nt01_bofree_drains ? nt01_bofree_drains : 0u;
    if (&nt01_hw_prof) for (unsigned i = 0; i < 12u; ++i) s.hw[i] = nt01_hw_prof[i];
    if (&nt01_abi_prof) for (unsigned i = 0; i < 16u; ++i) s.abi[i] = nt01_abi_prof[i];
    if (&native_adreno_maint_walk) for (unsigned i = 0; i < 5u; ++i) s.mw[i] = native_adreno_maint_walk[i];
    s.t = mach_absolute_time();
    s.gop = gopCountNow();
    s.xfer = swapCountNow();
    return s;
}

static void benchEnd(const char *phase, const BenchSnap &s) {
    const uint64_t t1Abs = mach_absolute_time();
    const uint64_t gop1 = gopCountNow();
    const uint32_t xfer1 = swapCountNow();
    const uint32_t vt = (&nt01_hw_split_stats ? nt01_hw_split_stats[0] : 0u) - s.vt;
    const uint32_t vl = (&nt01_hw_split_stats ? nt01_hw_split_stats[1] : 0u) - s.vl;
    const uint32_t v8 = (&nt01_hw_split_stats ? nt01_hw_split_stats[2] : 0u) - s.v8;
    const uint32_t vmax = &nt01_hw_split_stats ? nt01_hw_split_stats[3] : 0u;
    const uint32_t dbfd = (&nt01_bofree_drains ? nt01_bofree_drains : 0u) - s.bfd;

    constexpr unsigned kMaxSamples = 8192u;
    uint32_t *sDtUs = static_cast<uint32_t *>(IOMallocData(kMaxSamples * sizeof(uint32_t)));
    if (!sDtUs) return;
    uint64_t ns0 = 0, ns1 = 0, dNs = 0;
    absolutetime_to_nanoseconds(s.t, &ns0);
    absolutetime_to_nanoseconds(t1Abs, &ns1);
    absolutetime_to_nanoseconds(t1Abs - s.t, &dNs);
    const uint64_t startUs = ns0 / 1000ULL;
    const uint64_t endUs = ns1 / 1000ULL;
    const uint32_t wallMs = (uint32_t)(dNs / 1000000ULL);
    const uint32_t dxfer = xfer1 - s.xfer;
    const uint32_t dgop = (uint32_t)(gop1 - s.gop);
    const uint32_t fps10 = wallMs ? (dxfer * 10000u / wallMs) : 0u;

    unsigned ev7Count = 0, dtCount = 0, actCount = 0;
    uint64_t actUs = 0;
    unsigned b144 = 0, b120 = 0, b60 = 0, bSlow = 0;
    if (&native_legacy_ring && &native_legacy_ring_cap && &native_legacy_ring_count &&
        native_legacy_ring != nullptr && native_legacy_ring_cap > 0) {
        const uint32_t cap = native_legacy_ring_cap;
        const uint32_t endIdx = native_legacy_ring_count;
        const uint32_t scan = endIdx < cap ? endIdx : cap;
        const uint32_t startIdx = endIdx - scan;
        uint64_t prevUs = 0;
        for (uint32_t k = startIdx; k < endIdx; ++k) {
            const uint64_t tsUs = native_legacy_ring[k & (cap - 1u)][0];
            const uint64_t meta = native_legacy_ring[k & (cap - 1u)][1];
            const unsigned ev = (unsigned)(meta >> 56);
            if (ev != 7u && ev != 4u) continue;
            if (tsUs < startUs || tsUs > endUs) continue;
            ++ev7Count;
            if (prevUs != 0 && tsUs >= prevUs) {
                const uint32_t dt = (uint32_t)(tsUs - prevUs);
                if (dt <= 7800u) ++b144;
                else if (dt <= 10500u) ++b120;
                else if (dt <= 18000u) ++b60;
                else ++bSlow;
                if (dt <= 120000u) { ++actCount; actUs += dt; }
                if (dtCount < kMaxSamples) sDtUs[dtCount++] = dt;
            }
            prevUs = tsUs;
        }
    }
    for (unsigned gap = dtCount / 2u; gap > 0u; gap /= 2u) {
        for (unsigned i = gap; i < dtCount; ++i) {
            const uint32_t key = sDtUs[i];
            unsigned j = i;
            while (j >= gap && sDtUs[j - gap] > key) {
                sDtUs[j] = sDtUs[j - gap];
                j -= gap;
            }
            sDtUs[j] = key;
        }
    }
    const uint32_t minUs = dtCount ? sDtUs[0] : 0u;
    const uint32_t p50Us = dtCount ? sDtUs[dtCount / 2u] : 0u;
    const uint32_t p90Us = dtCount ? sDtUs[(dtCount * 90u) / 100u] : 0u;
    const uint32_t p95Us = dtCount ? sDtUs[(dtCount * 95u) / 100u] : 0u;
    const uint32_t p99Us = dtCount ? sDtUs[(dtCount * 99u) / 100u] : 0u;
    const uint32_t maxUs = dtCount ? sDtUs[dtCount - 1u] : 0u;
    const uint32_t p50Fps10 = p50Us ? (10000000u / p50Us) : 0u;
    const uint32_t afps10 = actUs ? (uint32_t)(((uint64_t)actCount * 10000000ULL) / actUs) : 0u;

    IOLog("NT01_FPS %s ms=%u x=%u g=%u fps=%u.%u afps=%u.%u e7=%u "
          "p50=%u(%u.%uHz) p90=%u p95=%u p99=%u min=%u max=%u "
          "h=[%u,%u,%u,%u] s=[%u,%u,%u,%u] b=%u\n",
          phase, wallMs, dxfer, dgop, fps10 / 10u, fps10 % 10u, afps10 / 10u, afps10 % 10u, ev7Count,
          p50Us, p50Fps10 / 10u, p50Fps10 % 10u, p90Us, p95Us, p99Us, minUs, maxUs,
          b144, b120, b60, bSlow, vt, vl, v8, vmax, dbfd);
    uint64_t dh[12] = {}, da[16] = {}, dm[5] = {};
    if (&nt01_hw_prof) for (unsigned i = 0; i < 12u; ++i) dh[i] = nt01_hw_prof[i] - s.hw[i];
    if (&nt01_abi_prof) for (unsigned i = 0; i < 16u; ++i) da[i] = nt01_abi_prof[i] - s.abi[i];
    if (&native_adreno_maint_walk) for (unsigned i = 0; i < 5u; ++i) dm[i] = native_adreno_maint_walk[i] - s.mw[i];
    const uint64_t rows[8][4] = {
        {dh[0], dh[1], dh[2], dh[3]},
        {dh[4], dh[5], dh[10], dh[11]},
        {dh[6], dh[7], dh[8], dh[9]},
        {dm[0], dm[1], dm[3], dm[4]},
        {da[0], da[1], da[2], da[15]},
        {da[3], da[4], da[5], da[9]},
        {da[6], da[7], da[10], da[13]},
        {da[8], da[11], da[12], da[14]},
    };
    for (unsigned r = 0; r < 8u; ++r) {
        IOLog("NP %s %u %llu %llu %llu %llu\n", phase, r, rows[r][0], rows[r][1], rows[r][2], rows[r][3]);
    }
    IOFreeData(sDtUs, kMaxSamples * sizeof(uint32_t));
}

static void contDrag(int id, bool horiz, int fixedCoord, int lo, int hi, int stepPx, unsigned steps, uint32_t stepUs) {
    nvt_contact c = {};
    c.tracking_id = id; c.peak = 100; c.area = 10; c.weight = 100;
    int pos = lo + (hi - lo) * 2 / 3;
    int dir = -1;
    auto pushPt = [&](int pVal) {
        if (horiz) { c.x = pVal; c.y = 20319 - fixedCoord; }
        else { c.x = fixedCoord; c.y = 20319 - pVal; }
        publish(1, &c);
    };
    gScriptedDown = true;
    uint64_t nextDeadline = mach_absolute_time();
    uint64_t stepAbs = 0;
    nanoseconds_to_absolutetime((uint64_t)stepUs * 1000ULL, &stepAbs);
    for (unsigned w = 0; w < 18; ++w) {
        pos -= stepPx;
        if (pos < lo) pos = lo;
        pushPt(pos);
        nextDeadline += stepAbs;
        clock_delay_until(nextDeadline);
    }
    for (unsigned s = 0; s < steps; ++s) {
        pos += dir * stepPx;
        if (pos <= lo) { pos = lo; dir = 1; }
        else if (pos >= hi) { pos = hi; dir = -1; }
        pushPt(pos);
        native_swipe_stats[3] = native_swipe_stats[3] + 1;
        nextDeadline += stepAbs;
        clock_delay_until(nextDeadline);
    }
    gScriptedDown = false;
    publish(0, &c);
}

static void nt01AutoSwipeThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "nt01-swipe");
    bool ready = false;
    for (unsigned elapsedMs = 0; elapsedMs < 150000; elapsedMs += 500) {
        if (swapCountNow() >= 135 && __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE) != nullptr) {
            ready = true;
            break;
        }
        IOSleep(500);
    }
    if (!ready) {
        IOLog("NT01_SWIPE: timeout xfer=%u ret=%u sink=%d\n",
              native_legacy_transfer_calls,
              native_legacy_retirement_calls,
              __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE) != nullptr ? 1 : 0);
        nt01LiveTouchAutoSwipeAborted();
        return;
    }
    IOSleep(2500);
    {
        unsigned runBenchChk = 0;
        PE_parse_boot_argn("nt01-fps-bench", &runBenchChk, sizeof runBenchChk);
        if (!runBenchChk && __atomic_load_n(&gPhysicalTouchSeen, __ATOMIC_ACQUIRE)) {
            IOLog("NT01_SWIPE: skipped (physical touch active)\n");
            nt01LiveTouchAutoSwipeAborted();
            return;
        }
    }
    IOLog("NT01_SWIPE: start xfer=%u inst=%u/%u/%u\n",
          swapCountNow(),
          &native_touch_edge_install ? native_touch_edge_install[0] : 0u,
          &native_touch_edge_install ? native_touch_edge_install[1] : 0u,
          &native_touch_edge_install ? native_touch_edge_install[2] : 0u);

    // Unlock Lock Screen -> Home Screen Page 1
    handleStandalonePhase("BOOT_UNLOCK", true);
    strokeFast(1, 15240, 20300, 15240, 5000, 42, 6900);
    IOLog("NT01_SWIPE: unlocked reports=%u edge=%u/%u/%u/%u ev6=%u res6=0x%x\n",
          native_touch_hid_reports,
          native_touch_edge_stats[0], native_touch_edge_stats[1],
          native_touch_edge_stats[2], native_touch_edge_stats[3],
          &native_hid_input_events ? native_hid_input_events[6] : 0u,
          &native_hid_input_results ? native_hid_input_results[6] : -1);
    IOSleep(1500);
    handleStandalonePhase("BOOT_UNLOCK", false);

    auto benchDeadlineAbs = [](uint32_t ms) -> uint64_t {
        uint64_t add = 0;
        nanoseconds_to_absolutetime((uint64_t)ms * 1000000ULL, &add);
        return mach_absolute_time() + add;
    };

    unsigned runBench = 0;
    PE_parse_boot_argn("nt01-fps-bench", &runBench, sizeof runBench);
    if (!runBench) {
        IOLog("NT01_TOUCH_ALIVE: irq=%u/%u/%u w=%u r=%u b=%u\n",
              native_touch_irq_stats[0], native_touch_irq_stats[1], native_touch_irq_stats[2],
              native_touch_cost[0], native_touch_cost[4], native_touch_cost[3]);
        IOLog("NT01_SWIPE: done reports=%u xfer=%u\n",
              native_touch_hid_reports, swapCountNow());
        nt01LiveTouchAutoSwipeFinished();
        return;
    }
    if (&nt01_cpufreq_log) nt01_cpufreq_log("pre");

    if (runBench == 1u) {
        // Targeted 35s Perf Suite A: Continuous 144Hz L/R Drag (35s) + Mixed Rapid UI Stress (35s)
        strokeFast(2, 25000, 10160, 5000, 10160, 28, 6944);
        IOSleep(1000);
        {
            const BenchSnap s = benchStart();
            contDrag(4, true, 10160, 6000, 24000, 180, 5040, 6944);
            benchEnd("DRAG_35S", s);
        }
        strokeFast(3, 6000, 10160, 24500, 10160, 28, 6944);
        IOSleep(600);
        {
            const BenchSnap s = benchStart();
            const uint64_t endAbs = benchDeadlineAbs(35000u);
            for (unsigned r = 0; mach_absolute_time() < endAbs; ++r) {
                for (unsigned c = 0; c < 4u && mach_absolute_time() < endAbs; ++c) {
                    int id = 1 + (int)(c & 3u);
                    if ((c & 1u) == 0u) strokeFast(id, 24500, 10160, 6000, 10160, 22, 6944);
                    else strokeFast(id, 6000, 10160, 24500, 10160, 22, 6944);
                    delayUsExact(50000);
                }
                if (mach_absolute_time() >= endAbs) break;
                strokeFast(7, 25807, 19537, 25807, 19537, 8, 8000);
                IOSleep(r == 0u ? 900u : 650u);
                strokeFast(5, 19811, 17000, 19811, 6500, 20, 6944);
                delayUsExact(30000);
                strokeFast(6, 19811, 6500, 19811, 17000, 20, 6944);
                delayUsExact(30000);
                strokeFast(2, 15240, 20300, 15240, 5000, 26, 6944);
                IOSleep(550);
                if (mach_absolute_time() >= endAbs) break;
                strokeFast(1, 27500, 20, 27500, 10000, 26, 6944);
                delayUsExact(220000);
                strokeFast(2, 15240, 20300, 15240, 7500, 22, 6944);
                delayUsExact(220000);
            }
            benchEnd("MIX_35S", s);
        }
    } else if (runBench == 2u) {
        // Targeted 35s Perf Suite B: Rapid L/R Paging (35s) + Blur Pull-Downs (35s)
        {
            const BenchSnap s = benchStart();
            const uint64_t endAbs = benchDeadlineAbs(35000u);
            for (unsigned c = 0; mach_absolute_time() < endAbs; ++c) {
                int id = 1 + (int)(c & 7u);
                if ((c & 1u) == 0u) strokeFast(id, 24500, 10160, 6000, 10160, 26, 6944);
                else strokeFast(id, 6000, 10160, 24500, 10160, 26, 6944);
                delayUsExact(65000);
            }
            benchEnd("LR_35S", s);
        }
        IOSleep(500);
        {
            const BenchSnap s = benchStart();
            const uint64_t endAbs = benchDeadlineAbs(35000u);
            for (unsigned c = 0; mach_absolute_time() < endAbs; ++c) {
                if ((c & 1u) == 0u) strokeFast(1, 27500, 20, 27500, 10000, 26, 6944);
                else strokeFast(3, 15240, 6500, 15240, 14500, 22, 6944);
                delayUsExact(220000);
                strokeFast(2, 15240, 20300, 15240, 7500, 22, 6944);
                delayUsExact(220000);
            }
            benchEnd("BLUR_35S", s);
        }
        IOSleep(400);
        {
            nvt_contact cc = {};
            cc.tracking_id = 1; cc.peak = 100; cc.area = 10; cc.weight = 100;
            gScriptedDown = true;
            uint64_t nextDl = mach_absolute_time(), stepAbs = 0;
            nanoseconds_to_absolutetime(6944ULL * 1000ULL, &stepAbs);
            for (unsigned f = 0; f <= 26u; ++f) {
                cc.x = 27500;
                cc.y = 20319 - (20 + (11500 - 20) * (int)f / 26);
                publish(1, &cc);
                nextDl += stepAbs;
                clock_delay_until(nextDl);
            }
            const BenchSnap s = benchStart();
            int pos = 11500, dir = 1;
            for (unsigned f = 0; f < 2880u; ++f) {
                pos += dir * 220;
                if (pos >= 16500) { pos = 16500; dir = -1; }
                else if (pos <= 4000) { pos = 4000; dir = 1; }
                cc.x = 27500;
                cc.y = 20319 - pos;
                publish(1, &cc);
                native_swipe_stats[3] = native_swipe_stats[3] + 1;
                nextDl += stepAbs;
                clock_delay_until(nextDl);
            }
            benchEnd("BLUR_CONT_20S", s);
            gScriptedDown = false;
            publish(0, &cc);
            IOSleep(250);
            strokeFast(2, 15240, 20300, 15240, 6500, 24, 6944);
        }
    } else if (runBench == 3u) {
        // Targeted 35s Perf Suite C: Settings Continuous Scroll (35s) + Settings Open/Exit Switching (35s)
        strokeFast(7, 25807, 19537, 25807, 19537, 8, 8000);
        IOSleep(8500);
        // Select General -> Dictionary (x=19811, uiY=10970) which has 70+ rows (>4 screens tall on 1800x2880 portrait)
        strokeFast(6, 19811, 10970, 19811, 10970, 8, 8000);
        IOSleep(1200);
        {
            const BenchSnap s = benchStart();
            // Continuous 144Hz vertical drag up/down on the scrollable Settings Dictionary pane (x=19811)
            contDrag(5, false, 19811, 5500, 17500, 220, 5040, 6944);
            benchEnd("SET_UD_35S", s);
        }
        strokeFast(2, 15240, 20300, 15240, 5000, 28, 6944);
        IOSleep(700);
        {
            const BenchSnap s = benchStart();
            const uint64_t endAbs = benchDeadlineAbs(35000u);
            while (mach_absolute_time() < endAbs) {
                strokeFast(7, 25807, 19537, 25807, 19537, 8, 8000);
                IOSleep(650);
                strokeFast(5, 19811, 17000, 19811, 6500, 22, 6944);
                delayUsExact(35000);
                strokeFast(6, 19811, 6500, 19811, 17000, 22, 6944);
                delayUsExact(35000);
                strokeFast(2, 15240, 20300, 15240, 5000, 28, 6944);
                IOSleep(600);
            }
            benchEnd("SET_SW_35S", s);
        }
    }

    if (&nt01_cpufreq_log) nt01_cpufreq_log("post");
    IOLog("NT01_SWIPE: done reports=%u xfer=%u\n",
          native_touch_hid_reports, swapCountNow());
    nt01LiveTouchAutoSwipeFinished();
}

extern "C" void native_touch_probe(void) {
    if (!gTouchMailboxLock) gTouchMailboxLock = IOLockAlloc();
    static uint32_t autoSwipeStarted = 0;
    unsigned autoSwipe = 1;
    PE_parse_boot_argn("nt01-auto-swipe", &autoSwipe, sizeof autoSwipe);
    if (autoSwipe != 0 && !autoSwipeStarted) {
        autoSwipeStarted = 1;
        thread_t sthread = nullptr;
        if (kernel_thread_start(nt01AutoSwipeThread, nullptr, &sthread) == KERN_SUCCESS)
            thread_deallocate(sthread);
        else
            nt01LiveTouchAutoSwipeAborted();
    }
    nt01LiveTouchStart();
    unsigned stage = 0;
    if (!PE_parse_boot_argn("touch", &stage, sizeof stage) || stage < 1 || native_touch_stage_req) return;
    if (stage > 4) stage = 4;
    native_touch_stage_req = stage;
    thread_t thread = nullptr;
    if (kernel_thread_start(touchThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else native_touch_error = -12;

}
