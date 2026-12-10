/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* NT01 (SM8650 / qvanise) dual-camera probe & CAMSS driver (Rear OV13B10 + Front OV20B40). */

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "AppsSmmuLock.h"
#include "Nt01CameraAbi.h"
#include "Nt01CameraTables.h"
#include "QcomRpmh.h"
#include "SmmuBypass.h"

extern "C" int nt01_cam_cmd_db_info(unsigned idx, uint32_t *address, uint16_t *levels, unsigned *levelCount);
extern "C" int nt01_cam_rpmh_xfer(uint32_t addr, bool write, uint32_t *val);
extern "C" bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);
extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_camera_service_static_init(void) __asm__("__GLOBAL__sub_I_Nt01CameraService.cpp");
extern "C" void nt01_camera_service_start(void);

// [0] stage (100=cam1 done), [1] mode, [2] err, [3] rear_id (expect 0x560d42), [4] front_id (expect 0x5620),
// [5] rear_ack_mask, [6] front_ack_mask, [7] rails_ok_mask, [8] gdsc_before_after, [9] pll2_mode,
// [10] mclk1_cbcr, [11] mclk4_cbcr, [12..15] phase2/3 frame & irq stats.
extern "C" {
volatile uint32_t native_camera_stats[16]{};
}

namespace {

constexpr uint64_t kGccBase = 0x00100000ULL, kGccSize = 0x30000ULL;
constexpr uint64_t kTlmmBase = 0x0f100000ULL, kTlmmSize = 0x100000ULL;
constexpr uint64_t kCamCcBase = 0x0ade0000ULL, kCamCcSize = 0x20000ULL;
constexpr uint64_t kCpasBase = 0x0ac13000ULL, kCpasSize = 0x1000ULL;
constexpr uint64_t kCsidLite0Base = 0x0accb000ULL, kCsidLite0Size = 0x2800ULL;
constexpr uint64_t kCsiphy1Base = 0x0ace6000ULL;
constexpr uint64_t kCsiphy3Base = 0x0acea000ULL;
constexpr uint64_t kCsiphySize = 0x2000ULL;
constexpr uint64_t kTpg13Base = 0x0acf6000ULL, kTpg13Size = 0x1000ULL;
constexpr uint64_t kAppsSmmuBase = 0x15000000ULL, kAppsSmmuSize = 0x000d0000ULL;
constexpr uint16_t kCamSmmuSids[2] = {0x800u, 0x820u};  // msm_cam_smmu_ife iommus=<0x51 0x800 0x20>

// GCC camera clocks (from gcc-pineapple.c)
constexpr uint32_t kGccCamAhbCbcr = 0x26004u;
constexpr uint32_t kGccCamHfAxiCbcr = 0x26010u;
constexpr uint32_t kGccCamSfAxiCbcr = 0x2601cu;
constexpr uint32_t kGccCamXoCbcr = 0x26028u;

// CAMCC Titan Top GDSC & PLL2 (Rivian EVO) & MCLK1/4 (from camcc-pineapple.ko)
constexpr uint32_t kCamTitanGdscr = 0x132bcu;
constexpr uint32_t kPll2Base = 0x2000u;
constexpr uint32_t kPllMode = 0x00u;
constexpr uint32_t kPllOpmode = 0x04u;
constexpr uint32_t kPllStatus = 0x0cu;
constexpr uint32_t kPllLVal = 0x10u;
constexpr uint32_t kPllUserCtl = 0x14u;
constexpr uint32_t kPllUserCtlU = 0x18u;
constexpr uint32_t kPllCfgCtl = 0x1cu;
constexpr uint32_t kPllCfgCtlU = 0x20u;
constexpr uint32_t kPllCfgCtlU1 = 0x24u;
constexpr uint32_t kPllTestCtl = 0x28u;
constexpr uint32_t kPllTestCtlU = 0x2cu;

constexpr uint32_t kMclk1CmdRcgr = 0x1501cu, kMclk1Cbcr = 0x15034u;
constexpr uint32_t kMclk4CmdRcgr = 0x15070u, kMclk4Cbcr = 0x15088u;

// CAMCC PLL0 (Lucid EVO 1200 MHz) & CAMSS RCG/CBCR offsets (from camcc-pineapple.ko)
constexpr uint32_t kPll0Base = 0x0000u;
constexpr uint32_t kLvoMode = 0x00u, kLvoOpmode = 0x04u, kLvoStatus = 0x0cu;
constexpr uint32_t kLvoLVal = 0x10u, kLvoAlpha = 0x14u, kLvoUserCtl = 0x18u, kLvoUserCtlU = 0x1cu;
constexpr uint32_t kLvoCfgCtl = 0x20u, kLvoCfgCtlU = 0x24u, kLvoCfgCtlU1 = 0x28u;
constexpr uint32_t kLvoTestCtlU = 0x30u, kLvoCalInit = 0x34u;

constexpr uint32_t kRcgSlowAhb = 0x10034u, kRcgFastAhb = 0x10018u, kRcgCphyRx = 0x1104cu;
constexpr uint32_t kRcgIfeLite = 0x13000u, kRcgIfeLiteCsid = 0x13028u;
constexpr uint32_t kRcgCsid = 0x13238u, kRcgCamnocAxiRt = 0x1325cu;
constexpr uint32_t kCamXoCbcr = 0x132ecu;
constexpr uint32_t kRcgIcp = 0x131a4u;
constexpr uint32_t kIcpCbcr = 0x131bcu;
constexpr uint32_t kIcpAhbCbcr = 0x131c8u;

// CSIPHY1 (Front OV20B40) & CSIPHY3 (Rear OV13B10) CAMCC clocks (from camcc-pineapple.ko)
constexpr uint32_t kRcgCsi1PhyTimer = 0x15104u, kCsi1PhyTimerCbcr = 0x1511cu, kCsiphy1Cbcr = 0x15120u;
constexpr uint32_t kRcgCsi3PhyTimer = 0x15144u, kCsi3PhyTimerCbcr = 0x1515cu, kCsiphy3Cbcr = 0x15160u;

__attribute__((section("__DATA_CONST,__const")))
constexpr Nt01CsiphyReg kCsiphyCommonRegs[4] = {
    {0x1084u, 0x00u, 0u},
    {0x108cu, 0x00u, 1u},
    {0x101cu, 0x7au, 0u},
    {0x1018u, 0x01u, 0u},
};

__attribute__((section("__DATA_CONST,__const")))
constexpr Nt01CsiphyReg kCsiphyIrqRegs[11] = {
    {0x102cu, 0xffu, 0u},
    {0x1030u, 0xffu, 0u},
    {0x1034u, 0xfbu, 0u},
    {0x1038u, 0xffu, 0u},
    {0x103cu, 0x7fu, 0u},
    {0x1040u, 0xffu, 0u},
    {0x1044u, 0xffu, 0u},
    {0x1048u, 0xefu, 0u},
    {0x104cu, 0xffu, 0u},
    {0x1050u, 0xffu, 0u},
    {0x1054u, 0xffu, 100u},
};

struct RcgCfg { uint32_t off, cfg; };
__attribute__((section("__DATA_CONST,__const")))
constexpr RcgCfg kCamssRcgs[] = {
    {kRcgSlowAhb, 0x20eu},     // 80 MHz
    {kRcgFastAhb, 0x203u},     // 300 MHz
    {kRcgCphyRx, 0x104u},      // 480 MHz
    {kRcgIfeLite, 0x104u},     // 480 MHz
    {kRcgIfeLiteCsid, 0x104u}, // 480 MHz
    {kRcgCsid, 0x104u},        // 480 MHz
    {kRcgCamnocAxiRt, 0x301u}, // 400 MHz
};

__attribute__((section("__DATA_CONST,__const")))
constexpr uint32_t kCamssCbcrs[] = {
    0x132d0u,  // cam_cc_core_ahb_clk (required for CPAS/CAMSS AHB fabric)
    0x13220u,  // cpas_ahb
    0x1322cu,  // cpas_fast_ahb
    0x13290u,  // camnoc_dcd_xo
    0x13294u,  // camnoc_xo
    0x132b8u,  // qdss_debug_xo
    0x13314u,  // drv_xo
    0x13318u,  // drv_ahb
    0x13274u,  // camnoc_axi_rt
    0x13284u,  // camnoc_axi_nrt
    0x13250u,  // csid
    0x15100u,  // csid_csiphy_rx
    0x13050u,  // ife_lite_ahb
    0x13024u,  // cpas_ife_lite
    0x13018u,  // ife_lite
    0x13040u,  // ife_lite_csid
    0x1304cu,  // ife_lite_cphy_rx
};
constexpr unsigned kCamssCbcrCount = sizeof(kCamssCbcrs) / sizeof(kCamssCbcrs[0]);

constexpr uint32_t kTlmmPullNone = 0u, kTlmmPullUp = 3u;
constexpr uint32_t kTlmmOe = 1u << 9;
constexpr uint32_t kTlmmEgpioPresent = 1u << 11;
constexpr uint32_t kTlmmEgpioEnable = 1u << 12;
constexpr uint32_t kTlmmDrive2Ma = 0u, kTlmmDrive4Ma = 1u << 6;
constexpr uint32_t kTlmmFunc(uint32_t f) { return (f & 0xfu) << 2; }
constexpr uint32_t kTlmmCtl(unsigned gpio) { return gpio * 0x1000u; }
constexpr uint32_t kTlmmIo(unsigned gpio) { return kTlmmCtl(gpio) + 4u; }

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
};

bool mapWindow(Window &w, uint64_t phys, uint64_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

void unmapWindow(Window &w) {
    if (w.map) w.map->release();
    w = {};
}

inline uint32_t rd32(const Window &w, uint32_t off) {
    const uint32_t v = w.va[off / 4u];
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

inline void wr32(const Window &w, uint32_t off, uint32_t v) {
    w.va[off / 4u] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

void spinUs(uint32_t us) {
    static uint64_t freq = 0;
    if (!freq) {
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        if (!freq) freq = 19200000ULL;
    }
    uint64_t start = 0, now = 0;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(start));
    const uint64_t ticks = (freq * us) / 1000000ULL + 1ULL;
    do {
        __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));
    } while (now - start < ticks);
}

bool waitMask(const Window &w, uint32_t off, uint32_t mask, uint32_t want, uint32_t timeoutUs) {
    for (uint32_t waited = 0; waited <= timeoutUs; waited += 10) {
        if ((rd32(w, off) & mask) == want) return true;
        spinUs(10);
    }
    return false;
}

// ---- RPMh VRM & ARC regulator state with guaranteed non-inherited rollback ----
enum CamRailIdx : unsigned {
    RailLdom5 = 0,  // 1800 mV (cam_vio)
    RailLdom1 = 1,  // 1250 mV (rear cam_vdig)
    RailLdom2 = 2,  // 1056 mV (front cam_vdig)
    RailLdom6 = 3,  // 2800 mV (rear cam_vaf)
    RailBobb1 = 4,  // 3700 mV (cam_v_custom1)
    RailLdoi2 = 5,  //  880 mV (csiphy 0.9V)
    RailLdoi3 = 6,  // 1200 mV (csiphy 1.2V)
    RailMmcx  = 7,  // ARC level for cam_cc_titan_top_gdsc
    RailCount = 8,
};

struct RailState {
    uint32_t addr = 0;
    uint32_t oldMv = 0, oldEn = 0, oldMode = 0;
    uint16_t levels[QCOM_RPMH_MAX_LEVELS]{};
    unsigned levelCount = 0;
    bool enabledByUs = false;
    bool mmcxVotedByUs = false;
};

constexpr uint32_t vrmPayload(uint32_t r) { return r & ~(1u << 31); }

struct CamHw {
    Window gcc, tlmm, camcc;
    Window cpas, csidLite0, csiphy, tpg13, smmu;
    RailState rails[RailCount]{};
    bool gccEn = false, mmcxEn = false, gdscEn = false, pll2En = false, pll0En = false;
    bool camssClksEn = false, cpasQchUp = false;
    uint32_t camssCbcrSaved[kCamssCbcrCount]{};
    uint32_t csiphyTimerSaved = 0, csiphyCbcrSaved = 0;
    bool csiphyOnFlag = false;
    uint8_t activePhyIdx = 0;
    struct smmu_plan smmuPlans[2]{};
    bool smmuMapped[2]{};
    uint32_t mclkSavedCfg[2]{}, mclkSavedCbcr[2]{};
    uint32_t mclkSavedPin[2]{};
    bool mclkActive[2]{};
    uint32_t mode = 0;
};

uint32_t gCamStarted = 0;
uint32_t gCamMode = 0;
CamHw *gCamPtr = nullptr;
#define gCam (*gCamPtr)

inline void tlmmWriteCtl(uint8_t gpio, uint32_t cfg) {
    // EGPIO-capable pins (bit 11 present, e.g. gpio7) require bit 12 (EGPIO_ENABLE) for APPS TLMM ownership.
    if (rd32(gCam.tlmm, kTlmmCtl(gpio)) & kTlmmEgpioPresent) cfg |= kTlmmEgpioEnable;
    wr32(gCam.tlmm, kTlmmCtl(gpio), cfg);
}

bool initCmdDb() {
    for (unsigned i = 0; i < RailCount; ++i) {
        if (nt01_cam_cmd_db_info(i, &gCam.rails[i].addr, gCam.rails[i].levels, &gCam.rails[i].levelCount))
            return false;
    }
    return true;
}

bool vrmRailOn(unsigned idx, uint32_t mv) {
    RailState &r = gCam.rails[idx];
    if (!r.addr) return false;
    if (r.enabledByUs) return true;
    kprintf("NT01_CAM rail[%u] read addr=%05x mv=%u\n", idx, r.addr, mv);
    IOSleep(20);
    uint32_t rdMv = 0, rdEn = 0, rdMode = 0;
    const int rc0 = nt01_cam_rpmh_xfer(r.addr + 0u, false, &rdMv);
    const int rc1 = rc0 ? rc0 : nt01_cam_rpmh_xfer(r.addr + 4u, false, &rdEn);
    const int rc2 = rc1 ? rc1 : nt01_cam_rpmh_xfer(r.addr + 8u, false, &rdMode);
    if (rc2) {
        kprintf("NT01_CAM rail[%u] read err=%d (%d/%d/%d)\n", idx, rc2, rc0, rc1, rc2);
        IOSleep(20);
        return false;
    }
    r.oldMv = vrmPayload(rdMv);
    r.oldEn = vrmPayload(rdEn);
    r.oldMode = vrmPayload(rdMode);
    kprintf("NT01_CAM rail[%u] cur mv=%u en=%u mode=%u\n", idx, r.oldMv, r.oldEn, r.oldMode);
    IOSleep(20);
    if (r.oldEn == 1u && r.oldMv >= mv) {
        native_camera_stats[7] |= (1u << idx);
        return true;
    }
    uint32_t wMv = mv, wMode = 7u, wEn = 1u;
    if (nt01_cam_rpmh_xfer(r.addr + 0u, true, &wMv) ||
        nt01_cam_rpmh_xfer(r.addr + 8u, true, &wMode) ||
        nt01_cam_rpmh_xfer(r.addr + 4u, true, &wEn)) {
        kprintf("NT01_CAM rail[%u] write fail\n", idx);
        IOSleep(20);
        return false;
    }
    uint32_t chkMv = 0, chkEn = 0;
    if (nt01_cam_rpmh_xfer(r.addr + 0u, false, &chkMv) ||
        nt01_cam_rpmh_xfer(r.addr + 4u, false, &chkEn) ||
        vrmPayload(chkEn) != 1u || vrmPayload(chkMv) < mv) {
        kprintf("NT01_CAM rail[%u] readback mismatch mv=%u en=%u want=%u\n",
                idx, vrmPayload(chkMv), vrmPayload(chkEn), mv);
        IOSleep(20);
        return false;
    }
    r.enabledByUs = true;
    native_camera_stats[7] |= (1u << idx);
    kprintf("NT01_CAM rail[%u] enabled mv=%u\n", idx, vrmPayload(chkMv));
    IOSleep(20);
    return true;
}

void vrmRailOff(unsigned idx) {
    RailState &r = gCam.rails[idx];
    if (!r.enabledByUs || !r.addr) return;
    uint32_t en = r.oldEn;
    (void)nt01_cam_rpmh_xfer(r.addr + 4u, true, &en);
    if (r.oldMv) {
        uint32_t mv = r.oldMv;
        (void)nt01_cam_rpmh_xfer(r.addr + 0u, true, &mv);
    }
    if (r.oldMode) {
        uint32_t md = r.oldMode;
        (void)nt01_cam_rpmh_xfer(r.addr + 8u, true, &md);
    }
    r.enabledByUs = false;
}

// ---- GCC + CAMCC + Titan Top GDSC + Rivian EVO PLL2 + MCLK1/4 ----
// Note: mmcx.lvl is already held ON at Turbo (0x180) by UEFI/Display/DPU; never lower or drop it.
bool camSubsysOn() {
    wr32(gCam.gcc, kGccCamXoCbcr, rd32(gCam.gcc, kGccCamXoCbcr) | 1u);
    if (!waitMask(gCam.gcc, kGccCamXoCbcr, 1u << 31, 0u, 1000u)) {
        kprintf("NT01_CAM gcc_camera_xo_clk stuck (%08x)\n", rd32(gCam.gcc, kGccCamXoCbcr));
        return false;
    }
    // GCC HWCG-managed clocks: gate on enable bit
    wr32(gCam.gcc, kGccCamAhbCbcr, rd32(gCam.gcc, kGccCamAhbCbcr) | 1u);
    wr32(gCam.gcc, kGccCamHfAxiCbcr, rd32(gCam.gcc, kGccCamHfAxiCbcr) | 1u);
    wr32(gCam.gcc, kGccCamSfAxiCbcr, rd32(gCam.gcc, kGccCamSfAxiCbcr) | 1u);
    gCam.gccEn = true;
    kprintf("NT01_CAM step=3 gcc ahb=%x xo=%x hf=%x sf=%x\n",
            rd32(gCam.gcc, kGccCamAhbCbcr), rd32(gCam.gcc, kGccCamXoCbcr),
            rd32(gCam.gcc, kGccCamHfAxiCbcr), rd32(gCam.gcc, kGccCamSfAxiCbcr));
    IOSleep(20);

    const uint32_t before = rd32(gCam.camcc, kCamTitanGdscr);
    if ((before & 1u) || !(before & (1u << 31))) {
        wr32(gCam.camcc, kCamTitanGdscr, before & ~1u);
        if (!waitMask(gCam.camcc, kCamTitanGdscr, 1u << 31, 1u << 31, 50000u)) {
            kprintf("NT01_CAM titan_top_gdsc failed (%08x -> %08x)\n", before, rd32(gCam.camcc, kCamTitanGdscr));
            return false;
        }
        gCam.gdscEn = true;
    }
    const uint32_t after = rd32(gCam.camcc, kCamTitanGdscr);
    native_camera_stats[8] = ((before & 0xffffu) << 16) | (after >> 16);
    kprintf("NT01_CAM step=4 gdsc before=%08x after=%08x\n", before, after);
    IOSleep(20);
    // Match cam_cc_pineapple_probe: enable cam_cc_xo_clk unconditionally and never clear it on teardown.
    wr32(gCam.camcc, kCamXoCbcr, rd32(gCam.camcc, kCamXoCbcr) | 1u);
    (void)waitMask(gCam.camcc, kCamXoCbcr, 1u << 31, 0u, 1000u);
    return true;
}

bool pll2On() {
    kprintf("NT01_CAM pll2On enter\n");
    IOSleep(20);
    const uint32_t mode = rd32(gCam.camcc, kPll2Base + kPllMode);
    kprintf("NT01_CAM pll2 initial mode=%08x\n", mode);
    IOSleep(20);
    if (mode & (1u | (1u << 31))) {
        native_camera_stats[9] = mode;
        return true;
    }
    // Rivian EVO 960 MHz config & sequence verbatim from camcc-pineapple.ko / clk-qcom.ko:
    // regs[OPMODE]=0x04, [STATUS]=0x0c, [L]=0x10, [USER_CTL]=0x14, [USER_CTL_U]=0x18, [CFG_CTL*]=0x1c..0x24
    wr32(gCam.camcc, kPll2Base + kPllOpmode, 0u);
    wr32(gCam.camcc, kPll2Base + kPllMode, mode & ~7u);
    wr32(gCam.camcc, kPll2Base + kPllCfgCtl, 0x10000030u);
    wr32(gCam.camcc, kPll2Base + kPllCfgCtlU, 0x80890263u);
    wr32(gCam.camcc, kPll2Base + kPllCfgCtlU1, 0x217u);
    wr32(gCam.camcc, kPll2Base + kPllLVal, 0x32u);
    wr32(gCam.camcc, kPll2Base + kPllUserCtl, 0x1u);
    wr32(gCam.camcc, kPll2Base + kPllUserCtlU, 0x0u);
    wr32(gCam.camcc, kPll2Base + kPllTestCtl, 0x0u);
    wr32(gCam.camcc, kPll2Base + kPllTestCtlU, 0x0u);

    wr32(gCam.camcc, kPll2Base + kPllOpmode, 0u);
    wr32(gCam.camcc, kPll2Base + kPllMode, (rd32(gCam.camcc, kPll2Base + kPllMode) & ~1u) | 6u);
    spinUs(5);
    wr32(gCam.camcc, kPll2Base + kPllOpmode, 1u);
    if (!waitMask(gCam.camcc, kPll2Base + kPllMode, 1u << 31, 1u << 31, 2000u)) {
        native_camera_stats[9] = rd32(gCam.camcc, kPll2Base + kPllMode);
        kprintf("NT01_CAM pll2 lock failed (%08x op=%08x st=%08x)\n",
                native_camera_stats[9], rd32(gCam.camcc, kPll2Base + kPllOpmode),
                rd32(gCam.camcc, kPll2Base + kPllStatus));
        IOSleep(20);
        return false;
    }
    wr32(gCam.camcc, kPll2Base + kPllUserCtl, rd32(gCam.camcc, kPll2Base + kPllUserCtl) | 0x7u);
    wr32(gCam.camcc, kPll2Base + kPllMode, rd32(gCam.camcc, kPll2Base + kPllMode) | 1u);
    gCam.pll2En = true;
    native_camera_stats[9] = rd32(gCam.camcc, kPll2Base + kPllMode);
    kprintf("NT01_CAM step=5 pll2 mode=%08x\n", native_camera_stats[9]);
    IOSleep(20);
    return true;
}

void pll2Off() {
    if (!gCam.pll2En) return;
    wr32(gCam.camcc, kPll2Base + kPllMode, rd32(gCam.camcc, kPll2Base + kPllMode) & ~1u);
    wr32(gCam.camcc, kPll2Base + kPllMode, rd32(gCam.camcc, kPll2Base + kPllMode) & ~6u);
    wr32(gCam.camcc, kPll2Base + kPllOpmode, 0u);
    gCam.pll2En = false;
}

void camSubsysOff() {
    pll2Off();
    if (gCam.gdscEn) {
        wr32(gCam.camcc, kCamTitanGdscr, rd32(gCam.camcc, kCamTitanGdscr) | 1u);
        (void)waitMask(gCam.camcc, kCamTitanGdscr, 1u << 31, 0u, 1000u);
        gCam.gdscEn = false;
    }
}

// ---- CAMCC PLL0 (Lucid EVO 1200 MHz) + CAMSS RCG/CBCR + CPAS QChannel ----
bool pll0On() {
    const uint32_t mode = rd32(gCam.camcc, kPll0Base + kLvoMode);
    if (mode & (1u | (1u << 31))) return true;
    wr32(gCam.camcc, kPll0Base + kLvoOpmode, 0u);
    wr32(gCam.camcc, kPll0Base + kLvoMode, mode & ~7u);
    wr32(gCam.camcc, kPll0Base + kLvoCfgCtl, 0x82aa299cu);
    wr32(gCam.camcc, kPll0Base + kLvoCfgCtlU, 0x8400u);
    wr32(gCam.camcc, kPll0Base + kLvoCfgCtlU1, 0x5u);
    wr32(gCam.camcc, kPll0Base + kLvoLVal, 0x4444003eu);
    wr32(gCam.camcc, kPll0Base + kLvoAlpha, 0x8000u);
    wr32(gCam.camcc, kPll0Base + kLvoUserCtl, 0x20485699u);
    wr32(gCam.camcc, kPll0Base + kLvoUserCtlU, 0x182261u);
    wr32(gCam.camcc, kPll0Base + kLvoTestCtlU, 0x3u);
    wr32(gCam.camcc, kPll0Base + kLvoCalInit, 0x9000u);

    wr32(gCam.camcc, kPll0Base + kLvoMode, (rd32(gCam.camcc, kPll0Base + kLvoMode) & ~1u) | 6u);
    spinUs(5);
    wr32(gCam.camcc, kPll0Base + kLvoOpmode, 1u);
    if (!waitMask(gCam.camcc, kPll0Base + kLvoMode, 1u << 31, 1u << 31, 2000u)) {
        kprintf("NT01_CAM pll0 lock failed (%08x op=%08x st=%08x)\n",
                rd32(gCam.camcc, kPll0Base + kLvoMode),
                rd32(gCam.camcc, kPll0Base + kLvoOpmode),
                rd32(gCam.camcc, kPll0Base + kLvoStatus));
        return false;
    }
    wr32(gCam.camcc, kPll0Base + kLvoUserCtl, rd32(gCam.camcc, kPll0Base + kLvoUserCtl) | 0x7u);
    wr32(gCam.camcc, kPll0Base + kLvoMode, rd32(gCam.camcc, kPll0Base + kLvoMode) | 1u);
    gCam.pll0En = true;
    kprintf("NT01_CAM pll0 mode=%08x\n", rd32(gCam.camcc, kPll0Base + kLvoMode));
    IOSleep(20);
    return true;
}

void pll0Off() {
    if (!gCam.pll0En) return;
    wr32(gCam.camcc, kPll0Base + kLvoMode, rd32(gCam.camcc, kPll0Base + kLvoMode) & ~1u);
    wr32(gCam.camcc, kPll0Base + kLvoMode, rd32(gCam.camcc, kPll0Base + kLvoMode) & ~6u);
    wr32(gCam.camcc, kPll0Base + kLvoOpmode, 0u);
    gCam.pll0En = false;
}

bool setCamRcg(uint32_t cmdOff, uint32_t cfgVal) {
    wr32(gCam.camcc, cmdOff + 4u, cfgVal);
    wr32(gCam.camcc, cmdOff, rd32(gCam.camcc, cmdOff) | 1u);
    return waitMask(gCam.camcc, cmdOff, 1u, 0u, 1000u);
}

bool enableCbcr(uint32_t off, uint32_t &saved) {
    saved = rd32(gCam.camcc, off);
    wr32(gCam.camcc, off, saved | 1u);
    const uint32_t rd = rd32(gCam.camcc, off);
    if (rd & 2u) return true;  // HW_CTL-managed CBCR keeps CLK_OFF set until hw request
    return waitMask(gCam.camcc, off, 1u << 31, 0u, 1000u);
}

bool camssClocksOn() {
    if (!pll0On()) return false;
    for (const auto &r : kCamssRcgs) {
        if (!setCamRcg(r.off, r.cfg)) {
            kprintf("NT01_CAM rcg %05x timeout\n", r.off);
            IOSleep(20);
            return false;
        }
    }
    gCam.camssClksEn = true;
    for (unsigned i = 0; i < kCamssCbcrCount; ++i) {
        if (!enableCbcr(kCamssCbcrs[i], gCam.camssCbcrSaved[i])) {
            kprintf("NT01_CAM cbcr %05x timeout (%08x)\n",
                    kCamssCbcrs[i], rd32(gCam.camcc, kCamssCbcrs[i]));
            IOSleep(20);
            return false;
        }
    }
    kprintf("NT01_CAM clks_ok xo=%08x core_ahb=%08x\n",
            rd32(gCam.camcc, 0x132ecu), rd32(gCam.camcc, 0x132d0u));
    IOSleep(20);
    return true;
}

void camssClocksOff() {
    if (gCam.camssClksEn) {
        for (int i = static_cast<int>(kCamssCbcrCount) - 1; i >= 0; --i) {
            if (!(gCam.camssCbcrSaved[i] & 1u)) {
                wr32(gCam.camcc, kCamssCbcrs[i], gCam.camssCbcrSaved[i] & ~1u);
            }
        }
        gCam.camssClksEn = false;
    }
    for (const auto &r : kCamssRcgs) {
        (void)setCamRcg(r.off, 0u);
    }
    pll0Off();
}

bool cpasQchannelHandshake(bool powerOn) {
    // SM8650 (cam880_cpas100_errata_wa_list + 0x40 == 1): enable cam_cc_icp_clk around QChannel handshake.
    uint32_t icpAhbSaved = 0, icpSaved = 0;
    const bool icpRcgOk = setCamRcg(kRcgIcp, 0x301u);
    const bool icpAhbOk = icpRcgOk && enableCbcr(kIcpAhbCbcr, icpAhbSaved);
    const bool icpOk = icpAhbOk && enableCbcr(kIcpCbcr, icpSaved);
    const uint32_t icpSt = rd32(gCam.camcc, kIcpCbcr);

    bool ok = icpOk;
    if (ok) {
        if (powerOn) {
            if ((rd32(gCam.cpas, 0x60u) & 1u) != 1u) {
                wr32(gCam.cpas, 0x5cu, 1u);
                ok = waitMask(gCam.cpas, 0x60u, 1u, 1u, 15000u);
            }
            if (ok) gCam.cpasQchUp = true;
        } else {
            wr32(gCam.cpas, 0x5cu, 0u);
            ok = waitMask(gCam.cpas, 0x60u, 3u, 0u, 15000u);
            gCam.cpasQchUp = false;
        }
    }

    const uint32_t st = rd32(gCam.cpas, 0x60u);
    const uint32_t hw = rd32(gCam.cpas, 0x0u);
    const uint32_t hf = rd32(gCam.gcc, kGccCamHfAxiCbcr);
    const uint32_t sf = rd32(gCam.gcc, kGccCamSfAxiCbcr);

    if (!(icpSaved & 1u)) {
        wr32(gCam.camcc, kIcpCbcr, icpSaved & ~1u);
    }
    if (!(icpAhbSaved & 1u)) {
        wr32(gCam.camcc, kIcpAhbCbcr, icpAhbSaved & ~1u);
    }
    (void)setCamRcg(kRcgIcp, 0u);

    kprintf("NT01_CAM cpas qch(%u) ok=%u st=%08x hw=%08x icp=%08x hf=%08x sf=%08x\n",
            powerOn ? 1u : 0u, ok ? 1u : 0u, st, hw, icpSt, hf, sf);
    IOSleep(20);
    return ok;
}

// ---- APPS SMMU 0x800/0x820 Bypass + D-Cache Helpers ----
uint32_t smmuRd(void *ctx, unsigned off) { return rd32(*static_cast<const Window *>(ctx), off); }
void smmuWr(void *ctx, unsigned off, uint32_t val) { wr32(*static_cast<const Window *>(ctx), off, val); }

bool camSmmuAttach(uint64_t dmaPa, uint64_t dmaBytes) {
    const struct smmu_io io = {&gCam.smmu, smmuRd, smmuWr};
    AppsSmmuLock lock;
    if (!lock.ready()) {
        kprintf("NT01_CAM smmu lock fail\n");
        return false;
    }
    bool ok = true;
    for (unsigned i = 0; i < 2; ++i) {
        gCam.smmuPlans[i] = smmu_plan_bypass(&io, kCamSmmuSids[i], dmaPa, dmaBytes);
        const char *err = gCam.smmuPlans[i].error
            ? gCam.smmuPlans[i].error
            : smmu_configure_bypass(&io, &gCam.smmuPlans[i], kCamSmmuSids[i]);
        if (err) {
            kprintf("NT01_CAM smmu sid=%03x fail: %s\n", kCamSmmuSids[i], err);
            ok = false;
            break;
        }
        gCam.smmuMapped[i] = true;
    }
    if (!ok) return false;
    kprintf("NT01_CAM smmu bypass slots=%u/%u reuse=%u/%u bank=%u\n",
            gCam.smmuPlans[0].slot, gCam.smmuPlans[1].slot,
            gCam.smmuPlans[0].reuse, gCam.smmuPlans[1].reuse, gCam.smmuPlans[0].bank);
    return true;
}

void camSmmuDetach() {
    if (!gCam.smmu.va) return;
    AppsSmmuLock lock;
    if (!lock.ready()) return;
    for (unsigned i = 0; i < 2; ++i) {
        if (gCam.smmuMapped[i] && !gCam.smmuPlans[i].reuse) {
            wr32(gCam.smmu, 0x800u + 4u * gCam.smmuPlans[i].slot, 0u);
            wr32(gCam.smmu, 0xc00u + 4u * gCam.smmuPlans[i].slot, 0u);
        }
        gCam.smmuMapped[i] = false;
    }
}

void dcacheCleanInv(uintptr_t va, size_t bytes) {
    __asm__ volatile("dsb sy" ::: "memory");
    for (size_t off = 0; off < bytes; off += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(va + off) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

bool mclkOn(uint8_t sensorIdx, uint8_t mclkIndex, uint8_t gpioMclk) {
    if (sensorIdx >= 2) return false;
    if (!pll2On()) return false;
    const uint32_t rcgr = mclkIndex == 1 ? kMclk1CmdRcgr : kMclk4CmdRcgr;
    const uint32_t cbcr = mclkIndex == 1 ? kMclk1Cbcr : kMclk4Cbcr;
    gCam.mclkSavedCfg[sensorIdx] = rd32(gCam.camcc, rcgr + 4u);
    gCam.mclkSavedCbcr[sensorIdx] = rd32(gCam.camcc, cbcr);
    gCam.mclkSavedPin[sensorIdx] = rd32(gCam.tlmm, kTlmmCtl(gpioMclk));

    // ftbl_cam_cc_mclk0_clk_src 24.0 MHz: src_enum=6 -> hw_cfg_sel=3 (cam_cc_parent_map_1: pll2 @ 960MHz),
    // pre_div=19 (/10), m=1, n=4 (mode=2 dual-edge)
    wr32(gCam.camcc, rcgr + 8u, 1u);                 // M = 1
    wr32(gCam.camcc, rcgr + 12u, (~3u) & 0xffu);     // N = ~(n - m) = ~3
    wr32(gCam.camcc, rcgr + 16u, (~4u) & 0xffu);     // D = ~n = ~4
    wr32(gCam.camcc, rcgr + 4u, (3u << 8) | (2u << 12) | 19u);
    wr32(gCam.camcc, rcgr, rd32(gCam.camcc, rcgr) | 1u);
    if (!waitMask(gCam.camcc, rcgr, 1u, 0u, 1000u)) {
        kprintf("NT01_CAM mclk%u RCG update failed (%08x)\n", mclkIndex, rd32(gCam.camcc, rcgr));
        IOSleep(20);
        return false;
    }
    wr32(gCam.camcc, cbcr, gCam.mclkSavedCbcr[sensorIdx] | 1u);
    if (!waitMask(gCam.camcc, cbcr, 1u << 31, 0u, 1000u)) {
        kprintf("NT01_CAM mclk%u CBCR failed (%08x)\n", mclkIndex, rd32(gCam.camcc, cbcr));
        IOSleep(20);
        return false;
    }
    tlmmWriteCtl(gpioMclk, kTlmmPullNone | kTlmmFunc(1u) | kTlmmDrive4Ma);
    gCam.mclkActive[sensorIdx] = true;
    const uint32_t branchVal = rd32(gCam.camcc, cbcr);
    native_camera_stats[sensorIdx == 0 ? 10 : 11] = branchVal;
    kprintf("NT01_CAM mclk%u (gpio%u) ON cfg=%08x cbcr=%08x tlmm=%08x\n",
            mclkIndex, gpioMclk, rd32(gCam.camcc, rcgr + 4u), branchVal, rd32(gCam.tlmm, kTlmmCtl(gpioMclk)));
    IOSleep(20);
    return true;
}

void mclkOff(uint8_t sensorIdx, uint8_t mclkIndex, uint8_t gpioMclk) {
    if (sensorIdx >= 2 || !gCam.mclkActive[sensorIdx]) return;
    const uint32_t rcgr = mclkIndex == 1 ? kMclk1CmdRcgr : kMclk4CmdRcgr;
    const uint32_t cbcr = mclkIndex == 1 ? kMclk1Cbcr : kMclk4Cbcr;
    wr32(gCam.tlmm, kTlmmCtl(gpioMclk), gCam.mclkSavedPin[sensorIdx]);
    wr32(gCam.camcc, cbcr, gCam.mclkSavedCbcr[sensorIdx] & ~1u);
    (void)waitMask(gCam.camcc, cbcr, 1u << 31, 1u << 31, 500u);
    wr32(gCam.camcc, rcgr + 4u, gCam.mclkSavedCfg[sensorIdx]);
    wr32(gCam.camcc, rcgr, rd32(gCam.camcc, rcgr) | 1u);
    (void)waitMask(gCam.camcc, rcgr, 1u, 0u, 500u);
    gCam.mclkActive[sensorIdx] = false;
}

// ---- Bit-banged CCI I2C ----
struct CciBus {
    uint8_t sda, scl;
    uint32_t savedCfg[2], savedIo[2];
};

inline void cciLine(uint8_t pin, bool high) {
    wr32(gCam.tlmm, kTlmmIo(pin), 0u);
    tlmmWriteCtl(pin, kTlmmPullUp | kTlmmDrive2Ma | (high ? 0u : kTlmmOe));
}

inline bool cciLevel(uint8_t pin) { return (rd32(gCam.tlmm, kTlmmIo(pin)) & 1u) != 0; }
inline void cciHalfBit() { spinUs(5); }

void cciStart(const CciBus &b) {
    cciLine(b.sda, true);
    cciLine(b.scl, true);
    cciHalfBit();
    cciLine(b.sda, false);
    cciHalfBit();
    cciLine(b.scl, false);
    cciHalfBit();
}

void cciStop(const CciBus &b) {
    cciLine(b.sda, false);
    cciHalfBit();
    cciLine(b.scl, true);
    cciHalfBit();
    cciLine(b.sda, true);
    cciHalfBit();
}

bool cciBit(const CciBus &b, bool out) {
    cciLine(b.sda, out);
    cciHalfBit();
    cciLine(b.scl, true);
    for (unsigned stretch = 0; !cciLevel(b.scl) && stretch < 100u; ++stretch) cciHalfBit();
    cciHalfBit();
    const bool in = cciLevel(b.sda);
    cciLine(b.scl, false);
    return in;
}

bool cciWriteByte(const CciBus &b, uint8_t byte) {
    for (int bit = 7; bit >= 0; --bit) cciBit(b, ((byte >> bit) & 1u) != 0);
    return !cciBit(b, true);
}

uint8_t cciReadByte(const CciBus &b, bool more) {
    uint8_t v = 0;
    for (int bit = 7; bit >= 0; --bit) v = static_cast<uint8_t>((static_cast<unsigned>(v) << 1) | (cciBit(b, true) ? 1u : 0u));
    cciBit(b, !more);
    return v;
}

bool cciTake(CciBus &b, uint8_t sda, uint8_t scl) {
    b.sda = sda;
    b.scl = scl;
    b.savedCfg[0] = rd32(gCam.tlmm, kTlmmCtl(sda));
    b.savedCfg[1] = rd32(gCam.tlmm, kTlmmCtl(scl));
    b.savedIo[0] = rd32(gCam.tlmm, kTlmmIo(sda));
    b.savedIo[1] = rd32(gCam.tlmm, kTlmmIo(scl));
    cciLine(sda, true);
    cciLine(scl, true);
    cciHalfBit();
    if (!cciLevel(sda)) {
        for (unsigned clk = 0; clk < 9u; ++clk) {
            cciLine(scl, false);
            cciHalfBit();
            cciLine(scl, true);
            cciHalfBit();
            if (cciLevel(sda)) break;
        }
        cciStop(b);
    }
    return cciLevel(sda) && cciLevel(scl);
}

void cciGiveBack(const CciBus &b) {
    wr32(gCam.tlmm, kTlmmIo(b.sda), b.savedIo[0] & 2u);
    wr32(gCam.tlmm, kTlmmIo(b.scl), b.savedIo[1] & 2u);
    wr32(gCam.tlmm, kTlmmCtl(b.sda), b.savedCfg[0]);
    wr32(gCam.tlmm, kTlmmCtl(b.scl), b.savedCfg[1]);
}

bool cciReadRegs16(const CciBus &b, uint8_t slave8, uint16_t reg, uint8_t *buf, unsigned count, uint32_t &ackMask) {
    ackMask = 0;
    cciStart(b);
    bool ok = true;
    if (!cciWriteByte(b, slave8 & ~1u)) { ok = false; goto done; }
    ackMask |= 1u;
    if (!cciWriteByte(b, static_cast<uint8_t>(reg >> 8))) { ok = false; goto done; }
    ackMask |= 2u;
    if (!cciWriteByte(b, static_cast<uint8_t>(reg & 0xffu))) { ok = false; goto done; }
    ackMask |= 4u;
    cciStart(b);
    if (!cciWriteByte(b, slave8 | 1u)) { ok = false; goto done; }
    ackMask |= 8u;
    for (unsigned i = 0; i < count; ++i) buf[i] = cciReadByte(b, i + 1 < count);
done:
    cciStop(b);
    return ok;
}

bool cciWriteReg16(const CciBus &b, uint8_t slave8, uint16_t reg, uint8_t val) {
    for (unsigned attempt = 0; attempt < 2u; ++attempt) {
        cciStart(b);
        const bool ok = cciWriteByte(b, slave8 & ~1u) &&
                        cciWriteByte(b, static_cast<uint8_t>(reg >> 8)) &&
                        cciWriteByte(b, static_cast<uint8_t>(reg & 0xffu)) &&
                        cciWriteByte(b, val);
        cciStop(b);
        if (ok) return true;
        spinUs(100);
    }
    return false;
}

bool cciWriteTable(const CciBus &b, uint8_t slave8, const Nt01CamReg *regs, uint32_t count, uint32_t *failIdx) {
    for (uint32_t i = 0; i < count; ++i) {
        if (!cciWriteReg16(b, slave8, regs[i].addr, regs[i].value)) {
            if (failIdx) *failIdx = i;
            return false;
        }
        if (regs[i].delay_ms) IOSleep(regs[i].delay_ms);
        else if (regs[i].addr == 0x0103u && (regs[i].value & 1u)) IOSleep(5);
    }
    return true;
}

// ---- Sensor power control & Phase 1 hardware probe ----
struct PinSave {
    uint32_t rstCfg, rstIo, vanaCfg, vanaIo;
};

void gpioOut(uint8_t gpio, bool high) {
    wr32(gCam.tlmm, kTlmmIo(gpio), high ? 2u : 0u);
    tlmmWriteCtl(gpio, kTlmmPullNone | kTlmmDrive2Ma | kTlmmOe);
    wr32(gCam.tlmm, kTlmmIo(gpio), high ? 2u : 0u);
}

bool applyPowerSteps(const Nt01CamSensorSpec &s, const Nt01CamPowerStep *steps, uint32_t count, bool up) {
    for (uint32_t i = 0; i < count; ++i) {
        const auto &st = steps[i];
        bool ok = true;
        switch (st.seq_type) {
        case 0:  // MCLK
            if (st.value) ok = mclkOn(static_cast<uint8_t>(s.sensor_index), s.mclk_index, s.gpio_mclk);
            else mclkOff(static_cast<uint8_t>(s.sensor_index), s.mclk_index, s.gpio_mclk);
            break;
        case 2:  // VDIG
            {
                const unsigned rail = s.sensor_index == 0 ? RailLdom1 : RailLdom2;
                const uint32_t mv = s.sensor_index == 0 ? 1250u : 1056u;
                if (st.value) ok = vrmRailOn(rail, mv);
                else vrmRailOff(rail);
            }
            break;
        case 3:  // VIO
            if (st.value) ok = vrmRailOn(RailLdom5, 1800u);
            else vrmRailOff(RailLdom5);
            break;
        case 4:  // VAF (actuator on Rear only)
            if (s.sensor_index == 0) {
                if (st.value) ok = vrmRailOn(RailLdom6, 2800u);
                else vrmRailOff(RailLdom6);
            }
            break;
        case 8:  // RESET
            gpioOut(s.gpio_reset, st.value != 0);
            break;
        case 10:  // CUSTOM1: bobb1 + CAM_VANA GPIO
            if (st.value) {
                ok = vrmRailOn(RailBobb1, 3700u);
                if (ok) gpioOut(s.gpio_vana, true);
            } else {
                gpioOut(s.gpio_vana, false);
                vrmRailOff(RailBobb1);
            }
            break;
        default:
            break;
        }
        if (!ok && up) return false;
        if (st.delay_ms) IOSleep(st.delay_ms);
    }
    return true;
}

bool probeSensor(const Nt01CamSensorSpec &s) {
    PinSave ps{
        rd32(gCam.tlmm, kTlmmCtl(s.gpio_reset)),
        rd32(gCam.tlmm, kTlmmIo(s.gpio_reset)),
        rd32(gCam.tlmm, kTlmmCtl(s.gpio_vana)),
        rd32(gCam.tlmm, kTlmmIo(s.gpio_vana)),
    };
    kprintf("NT01_CAM probe[%u] saved rst=%08x/%08x vana=%08x/%08x\n",
            s.sensor_index, ps.rstCfg, ps.rstIo, ps.vanaCfg, ps.vanaIo);
    IOSleep(20);

    bool ok = applyPowerSteps(s, s.power_up, s.power_up_count, true);
    uint32_t chipId = 0, ack = 0;
    if (ok) {
        CciBus bus{};
        const bool idle = cciTake(bus, s.gpio_sda, s.gpio_scl);
        uint8_t idBuf[4]{};
        const unsigned nBytes = s.sensor_index == 0 ? 3u : 2u;  // Rear OV13B10: 56 0d 43; Front OV20B40: 56 20
        if (idle && cciReadRegs16(bus, s.slave_8bit, s.id_addr, idBuf, nBytes, ack)) {
            for (unsigned i = 0; i < nBytes; ++i) chipId = (chipId << 8) | idBuf[i];
            kprintf("NT01_CAM step=%u sensor%u (%s) id=%06x ack=%x\n",
                    s.sensor_index == 0 ? 6u : 7u, s.sensor_index, s.name, chipId, ack);
        } else {
            ok = false;
            kprintf("NT01_CAM step=%u sensor%u (%s) fail idle=%u ack=%x rst=%08x/%08x vana=%08x/%08x\n",
                    s.sensor_index == 0 ? 6u : 7u, s.sensor_index, s.name, idle ? 1u : 0u, ack,
                    rd32(gCam.tlmm, kTlmmCtl(s.gpio_reset)), rd32(gCam.tlmm, kTlmmIo(s.gpio_reset)),
                    rd32(gCam.tlmm, kTlmmCtl(s.gpio_vana)), rd32(gCam.tlmm, kTlmmIo(s.gpio_vana)));
        }
        IOSleep(20);
        cciGiveBack(bus);
    }

    (void)applyPowerSteps(s, s.power_down, s.power_down_count, false);
    wr32(gCam.tlmm, kTlmmIo(s.gpio_reset), ps.rstIo & 2u);
    wr32(gCam.tlmm, kTlmmCtl(s.gpio_reset), ps.rstCfg);
    wr32(gCam.tlmm, kTlmmIo(s.gpio_vana), ps.vanaIo & 2u);
    wr32(gCam.tlmm, kTlmmCtl(s.gpio_vana), ps.vanaCfg);

    native_camera_stats[s.sensor_index == 0 ? 3 : 4] = chipId;
    native_camera_stats[s.sensor_index == 0 ? 5 : 6] = ack;
    const bool idOk = s.sensor_index == 0 ? ((chipId >> 8) == 0x560du) : (chipId == 0x5620u);
    return ok && idOk;
}

// ---- Shared CAMSS Capture Helpers + Phase 2A (cam=2) + Phase 2B (cam=3) ----
void csiphyRegs(uint8_t phyIdx, uint64_t &mmioBase, uint32_t &rcgOff, uint32_t &timerCbcr, uint32_t &phyCbcr) {
    if (phyIdx == 1u) {
        mmioBase = kCsiphy1Base;
        rcgOff = kRcgCsi1PhyTimer;
        timerCbcr = kCsi1PhyTimerCbcr;
        phyCbcr = kCsiphy1Cbcr;
    } else {
        mmioBase = kCsiphy3Base;
        rcgOff = kRcgCsi3PhyTimer;
        timerCbcr = kCsi3PhyTimerCbcr;
        phyCbcr = kCsiphy3Cbcr;
    }
}

void csiphyOff() {
    if (!gCam.csiphyOnFlag) {
        unmapWindow(gCam.csiphy);
        vrmRailOff(RailLdoi3);
        vrmRailOff(RailLdoi2);
        return;
    }
    uint64_t mmioBase = 0;
    uint32_t rcgOff = 0, timerCbcr = 0, phyCbcr = 0;
    csiphyRegs(gCam.activePhyIdx, mmioBase, rcgOff, timerCbcr, phyCbcr);
    (void)mmioBase;

    if (gCam.csiphy.va) {
        wr32(gCam.csiphy, 0x1014u, 0x00u);
        wr32(gCam.csiphy, 0x1000u, 0x01u);
        spinUs(10);
        unmapWindow(gCam.csiphy);
    }
    if (!(gCam.csiphyCbcrSaved & 1u)) wr32(gCam.camcc, phyCbcr, gCam.csiphyCbcrSaved & ~1u);
    if (!(gCam.csiphyTimerSaved & 1u)) wr32(gCam.camcc, timerCbcr, gCam.csiphyTimerSaved & ~1u);
    (void)setCamRcg(rcgOff, 0u);  // Park to XO before camssClocksOff() stops pll0
    vrmRailOff(RailLdoi3);
    vrmRailOff(RailLdoi2);
    gCam.csiphyOnFlag = false;
    gCam.activePhyIdx = 0;
}

bool csiphyOn(uint8_t phyIdx, uint8_t settleCnt, bool enableSkewCal) {
    if (phyIdx != 1u && phyIdx != 3u) return false;
    if (!vrmRailOn(RailLdoi2, 880u) || !vrmRailOn(RailLdoi3, 1200u)) {
        csiphyOff();
        return false;
    }
    uint64_t mmioBase = 0;
    uint32_t rcgOff = 0, timerCbcr = 0, phyCbcr = 0;
    csiphyRegs(phyIdx, mmioBase, rcgOff, timerCbcr, phyCbcr);

    gCam.activePhyIdx = phyIdx;
    if (!setCamRcg(rcgOff, 0x105u) ||
        !enableCbcr(timerCbcr, gCam.csiphyTimerSaved) ||
        !enableCbcr(phyCbcr, gCam.csiphyCbcrSaved)) {
        kprintf("NT01_CAM csiphy%u clk fail\n", phyIdx);
        csiphyOff();
        return false;
    }
    gCam.csiphyOnFlag = true;
    if (!mapWindow(gCam.csiphy, mmioBase, kCsiphySize)) {
        kprintf("NT01_CAM csiphy%u map fail\n", phyIdx);
        csiphyOff();
        return false;
    }

    // Exact SM8650 CSIPHY v2.2.0 init sequence from camera.ko cam_csiphy_core_cfg:
    wr32(gCam.csiphy, 0x1000u, 0x01u);  // reset enter
    spinUs(10);
    wr32(gCam.csiphy, 0x1014u, 0xd5u);  // 4-lane D-PHY lane enable (0x81|0x84|0x90|0xc0)
    for (unsigned i = 0; i < 4u; ++i) {
        wr32(gCam.csiphy, kCsiphyCommonRegs[i].reg_addr, kCsiphyCommonRegs[i].reg_data);
        if (kCsiphyCommonRegs[i].delay_us) spinUs(kCsiphyCommonRegs[i].delay_us + 5u);
    }
    for (uint32_t i = 0; i < gNt01Csiphy2PhV220Count; ++i) {
        const auto &r = gNt01Csiphy2PhV220[i];
        uint8_t val = r.reg_data;
        if (i >= 87u) {
            val = enableSkewCal ? r.reg_data : 0x00u;  // param_type=64 skew-cal
        } else if (r.reg_addr == 0x0e08u || r.reg_addr == 0x0008u ||
                   r.reg_addr == 0x0408u || r.reg_addr == 0x0808u ||
                   r.reg_addr == 0x0c08u) {
            val = settleCnt;
        }
        wr32(gCam.csiphy, r.reg_addr, val);
        if (r.delay_us) spinUs(r.delay_us + 5u);
    }
    for (unsigned i = 0; i < 11u; ++i) {
        wr32(gCam.csiphy, kCsiphyIrqRegs[i].reg_addr, kCsiphyIrqRegs[i].reg_data);
        if (kCsiphyIrqRegs[i].delay_us) spinUs(kCsiphyIrqRegs[i].delay_us + 5u);
    }
    wr32(gCam.csiphy, 0x1000u, 0x02u);  // reset exit (non-AON D-PHY)
    spinUs(10);
    return true;
}

bool camssStartRdi0Dma(uint64_t dmaPa, uint32_t stride, uint32_t height, uint32_t frameBytes, uint32_t rxCfg0,
                       uint32_t frameIncrOverride = 0xffffffffu) {
    // 1. CSID-lite0/VFE-lite0 shared global reset FIRST so it does not wipe VFE-lite0 WM0 config
    wr32(gCam.csidLite0, 0x084u, 0xffffffffu);  // TOP_IRQ_CLEAR
    wr32(gCam.csidLite0, 0x014u, 1u);           // IRQ_CMD
    wr32(gCam.csidLite0, 0x080u, 0xffffffffu);  // TOP_IRQ_MASK
    wr32(gCam.csidLite0, 0x00cu, 0x11u);        // RST_CFG (complete | immediate)
    wr32(gCam.csidLite0, 0x010u, 0x2u);         // RST_CMD (2 = global reset)
    const bool csidRstOk = waitMask(gCam.csidLite0, 0x07cu, 1u, 1u, 5000u);
    wr32(gCam.csidLite0, 0x084u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0a4u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0f4u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x014u, 1u);
    wr32(gCam.csidLite0, 0x080u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0a0u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0f0u, 0xffffffffu);

    // 2. VFE-lite0 (+0x1000 inside 0x0accb000): IRQ unmask/clear ({MASK,CLEAR,STATUS}), WM0 RDI0 40-bit DMA
    wr32(gCam.csidLite0, 0x102cu, 0xffffffffu);  // TOP_IRQ_CLEAR
    wr32(gCam.csidLite0, 0x1034u, 1u);           // TOP_IRQ_CMD (clear)
    wr32(gCam.csidLite0, 0x1024u, 0xffffffffu);  // TOP_IRQ_MASK
    wr32(gCam.csidLite0, 0x1220u, 0xffffffffu);  // BUS_IRQ_CLEAR_0
    wr32(gCam.csidLite0, 0x1224u, 0xffffffffu);  // BUS_IRQ_CLEAR_1
    wr32(gCam.csidLite0, 0x1230u, 1u);           // BUS_IRQ_CLEAR_CMD
    wr32(gCam.csidLite0, 0x1218u, 0xffffffffu);  // BUS_IRQ_MASK_0
    wr32(gCam.csidLite0, 0x121cu, 0xffffffffu);  // BUS_IRQ_MASK_1

    wr32(gCam.csidLite0, 0x1394u, 0xfu);
    wr32(gCam.csidLite0, 0x1488u, 0xb00u);
    wr32(gCam.csidLite0, 0x1404u, static_cast<uint32_t>(dmaPa >> 8));
    wr32(gCam.csidLite0, 0x1470u, static_cast<uint32_t>(dmaPa & 0xffu));
    wr32(gCam.csidLite0, 0x1408u, frameIncrOverride == 0xffffffffu ? frameBytes : frameIncrOverride);
    wr32(gCam.csidLite0, 0x140cu, (height << 16) | (stride >> 4));
    wr32(gCam.csidLite0, 0x1410u, 0u);
    wr32(gCam.csidLite0, 0x1414u, stride);
    wr32(gCam.csidLite0, 0x1418u, 0u);
    wr32(gCam.csidLite0, 0x1460u, 1u);
    wr32(gCam.csidLite0, 0x1464u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1400u, 1u);
    wr32(gCam.csidLite0, 0x103cu, 0x4u);  // RDI0 REG_UPDATE_CMD

    // 3. CSID-lite0 CSI2 RX mux & RDI0 RAW10 pass-through
    wr32(gCam.csidLite0, 0x200u, rxCfg0);
    wr32(gCam.csidLite0, 0x204u, 0x41u);
    wr32(gCam.csidLite0, 0x500u, (1u << 31) | (0x2bu << 16) | (0xfu << 12) | (1u << 6));
    wr32(gCam.csidLite0, 0x504u, 0x1u);
    wr32(gCam.csidLite0, 0x508u, 0x1u);
    wr32(gCam.csidLite0, 0x018u, 0x00100010u);  // RUP_AUP for RDI0
    return csidRstOk;
}

void camssStopRdi0Dma() {
    wr32(gCam.csidLite0, 0x508u, 0u);
    wr32(gCam.csidLite0, 0x504u, 0u);
    wr32(gCam.csidLite0, 0x500u, 0u);
    wr32(gCam.csidLite0, 0x1400u, 0u);
    wr32(gCam.csidLite0, 0x103cu, 0x4u);
    IOSleep(10);
    // Reset shared CSID-lite0/VFE-lite0 block cleanly before CPAS QChannel down
    wr32(gCam.csidLite0, 0x00cu, 0x11u);
    wr32(gCam.csidLite0, 0x010u, 0x2u);
    (void)waitMask(gCam.csidLite0, 0x07cu, 1u, 1u, 5000u);
    wr32(gCam.csidLite0, 0x084u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0a4u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0f4u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x014u, 1u);
    wr32(gCam.csidLite0, 0x102cu, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1034u, 1u);
    wr32(gCam.csidLite0, 0x1220u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1224u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1230u, 1u);
}

bool runTpgCaptureTest() {
    if (!mapWindow(gCam.cpas, kCpasBase, kCpasSize) ||
        !mapWindow(gCam.csidLite0, kCsidLite0Base, kCsidLite0Size) ||
        !mapWindow(gCam.tpg13, kTpg13Base, kTpg13Size) ||
        !mapWindow(gCam.smmu, kAppsSmmuBase, kAppsSmmuSize)) {
        kprintf("NT01_CAM tpg map failed\n");
        return false;
    }

    constexpr uint32_t kWidth = 1600u;
    constexpr uint32_t kHeight = 1200u;
    constexpr uint32_t kStride = (kWidth * 10u) / 8u;  // 2000 bytes/line (RAW10 packed)
    constexpr uint32_t kFrameBytes = kStride * kHeight;
    constexpr size_t kBufBytes = (static_cast<size_t>(kFrameBytes) + 4095u) & ~size_t(4095u);

    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        kBufBytes,
        0x0000000ffffff000ULL);
    if (!mem) {
        kprintf("NT01_CAM dma alloc failed (%lu bytes)\n", static_cast<unsigned long>(kBufBytes));
        return false;
    }
    mem->prepare();
    IOByteCount segLen = 0;
    const uint64_t dmaPa = mem->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    auto *buf = static_cast<uint8_t *>(mem->getBytesNoCopy());
    if (!dmaPa || segLen < kBufBytes || !buf) {
        kprintf("NT01_CAM dma phys invalid pa=%llx seg=%llu\n", dmaPa, static_cast<unsigned long long>(segLen));
        mem->complete();
        mem->release();
        return false;
    }

    memset(buf, 0x5a, kBufBytes);
    dcacheCleanInv(reinterpret_cast<uintptr_t>(buf), kBufBytes);

    bool ok = camSmmuAttach(dmaPa, kBufBytes) && camssClocksOn() && cpasQchannelHandshake(true);
    if (!ok) goto stop;

    {
        kprintf("NT01_CAM hwver csid=%08x vfe=%08x tpg=%08x\n",
                rd32(gCam.csidLite0, 0x0u), rd32(gCam.csidLite0, 0x1000u), rd32(gCam.tpg13, 0x0u));
        IOSleep(20);
        const bool csidRstOk = camssStartRdi0Dma(
            dmaPa, kStride, kHeight, kFrameBytes, (1u << 28) | (1u << 27) | (0x3210u << 4) | 3u);

        // 4. TPG13 (0x0acf6000): reset, clear reset IRQ, configure 1600x1200 RAW10 color-bar continuous, start
        wr32(gCam.tpg13, 0x064u, 0u);
        wr32(gCam.tpg13, 0x1e4u, 0u);
        wr32(gCam.tpg13, 0x1e8u, 1u);
        wr32(gCam.tpg13, 0x1f0u, 1u);
        wr32(gCam.tpg13, 0x1f4u, 1u);
        spinUs(1000);
        wr32(gCam.tpg13, 0x1e8u, 0x3u);
        wr32(gCam.tpg13, 0x1f0u, 1u);
        wr32(gCam.tpg13, 0x07cu, (kWidth << 16) | kHeight);
        wr32(gCam.tpg13, 0x080u, 0x2bu);
        wr32(gCam.tpg13, 0x084u, 0x20000008u);
        wr32(gCam.tpg13, 0x0b0u, 0x55005500u);
        wr32(gCam.tpg13, 0x0b4u, 0x55005500u);
        wr32(gCam.tpg13, 0x0b8u, 0xaa55aa55u);
        wr32(gCam.tpg13, 0x0bcu, 0xaa55aa55u);
        wr32(gCam.tpg13, 0x078u, (1u << 16) | (4u << 8));
        wr32(gCam.tpg13, 0x06cu, 0x12345678u);
        wr32(gCam.tpg13, 0x070u, 0x100u);
        wr32(gCam.tpg13, 0x074u, 0x100u);
        wr32(gCam.tpg13, 0x0acu, 0xffffffffu);
        wr32(gCam.tpg13, 0x068u, 0u);
        wr32(gCam.tpg13, 0x1e4u, 0x3u);
        wr32(gCam.tpg13, 0x064u, 0x30u);
        wr32(gCam.tpg13, 0x1f4u, 0x10u);

        for (unsigned ms = 0; ms < 200; ms += 10) {
            IOSleep(10);
            if ((rd32(gCam.csidLite0, 0x1228u) | rd32(gCam.csidLite0, 0x122cu)) != 0) break;
        }
        dcacheCleanInv(reinterpret_cast<uintptr_t>(buf), kBufBytes);

        const uint32_t smmuGfsr = rd32(gCam.smmu, 0x48u);
        const uint32_t csidTop = rd32(gCam.csidLite0, 0x07cu);
        const uint32_t csidRx = rd32(gCam.csidLite0, 0x09cu);
        const uint32_t csidRdi0 = rd32(gCam.csidLite0, 0x0ecu);
        const uint32_t vfeTop = rd32(gCam.csidLite0, 0x101cu);
        const uint32_t vfeBus = rd32(gCam.csidLite0, 0x1228u);
        const uint32_t vfeBus1 = rd32(gCam.csidLite0, 0x122cu);
        const uint32_t wmAddr = rd32(gCam.csidLite0, 0x1404u);
        const uint32_t tpgIrq = rd32(gCam.tpg13, 0x1e0u);
        const uint32_t rxPkt = rd32(gCam.csidLite0, 0x250u);
        const uint32_t rdiErr = rd32(gCam.csidLite0, 0x580u);

        uint32_t nonSent = 0, xsum = 0;
        uint8_t mn = 0xffu, mx = 0u;
        for (size_t i = 0; i < kFrameBytes; ++i) {
            const uint8_t v = buf[i];
            if (v != 0x5au) ++nonSent;
            if (v < mn) mn = v;
            if (v > mx) mx = v;
            xsum ^= static_cast<uint32_t>(v) << ((i & 3u) * 8u);
        }
        native_camera_stats[12] = nonSent;
        native_camera_stats[13] = xsum;
        native_camera_stats[14] = vfeBus | vfeBus1;
        native_camera_stats[15] = smmuGfsr;

        IOLog("NT01_CAM tpg cap pa=%llx rst=%u csid=%08x/%08x/%08x rxpkt=%08x err=%08x vfe=%08x/%08x/%08x wm=%08x tpg=%08x gfsr=%08x chg=%u min=%02x max=%02x sum=%08x p0=%02x%02x%02x%02x%02x%02x%02x%02x\n",
              dmaPa, csidRstOk ? 1u : 0u, csidTop, csidRx, csidRdi0, rxPkt, rdiErr,
              vfeTop, vfeBus, vfeBus1, wmAddr, tpgIrq, smmuGfsr, nonSent, mn, mx, xsum,
              buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7]);
        kprintf("NT01_CAM tpg cap pa=%llx rst=%u csid=%08x/%08x/%08x rxpkt=%08x err=%08x vfe=%08x/%08x/%08x wm=%08x tpg=%08x gfsr=%08x chg=%u min=%02x max=%02x sum=%08x\n",
                dmaPa, csidRstOk ? 1u : 0u, csidTop, csidRx, csidRdi0, rxPkt, rdiErr,
                vfeTop, vfeBus, vfeBus1, wmAddr, tpgIrq, smmuGfsr, nonSent, mn, mx, xsum);

        wr32(gCam.tpg13, 0x064u, 0u);
        wr32(gCam.tpg13, 0x1f4u, 1u);
        camssStopRdi0Dma();

        ok = (smmuGfsr == 0u) && (nonSent > kStride * 100u) && (mn != mx);
    }

stop:
    if (gCam.cpasQchUp) (void)cpasQchannelHandshake(false);
    camssClocksOff();
    camSmmuDetach();
    mem->complete();
    mem->release();
    unmapWindow(gCam.smmu);
    unmapWindow(gCam.tpg13);
    unmapWindow(gCam.csidLite0);
    unmapWindow(gCam.cpas);
    return ok;
}

bool runLiveSensorCaptureTest(const Nt01CamSensorSpec &s, unsigned modeIdx,
                              uint8_t settleOverride = 0u, bool enableSkewCal = false) {
    if (modeIdx >= s.mode_count) return false;
    const auto &m = s.modes[modeIdx];
    const uint8_t settle = settleOverride ? settleOverride : static_cast<uint8_t>(m.settle);
    const uint32_t packedLine = (m.width * 10u) / 8u;
    const uint32_t stride = (packedLine + 15u) & ~15u;
    const uint32_t frameBytes = stride * m.height;
    const size_t bufBytes = (static_cast<size_t>(frameBytes) + 4095u) & ~size_t(4095u);

    if (!mapWindow(gCam.cpas, kCpasBase, kCpasSize) ||
        !mapWindow(gCam.csidLite0, kCsidLite0Base, kCsidLite0Size) ||
        !mapWindow(gCam.smmu, kAppsSmmuBase, kAppsSmmuSize)) {
        kprintf("NT01_CAM live[%u] map failed\n", s.sensor_index);
        unmapWindow(gCam.smmu);
        unmapWindow(gCam.csidLite0);
        unmapWindow(gCam.cpas);
        return false;
    }

    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        bufBytes,
        0x0000000ffffff000ULL);
    if (!mem) {
        kprintf("NT01_CAM live[%u] dma alloc failed (%lu bytes)\n",
                s.sensor_index, static_cast<unsigned long>(bufBytes));
        unmapWindow(gCam.smmu);
        unmapWindow(gCam.csidLite0);
        unmapWindow(gCam.cpas);
        return false;
    }
    mem->prepare();
    IOByteCount segLen = 0;
    const uint64_t dmaPa = mem->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    auto *buf = static_cast<uint8_t *>(mem->getBytesNoCopy());
    if (!dmaPa || segLen < bufBytes || !buf) {
        kprintf("NT01_CAM live[%u] dma invalid pa=%llx seg=%llu\n",
                s.sensor_index, dmaPa, static_cast<unsigned long long>(segLen));
        mem->complete();
        mem->release();
        unmapWindow(gCam.smmu);
        unmapWindow(gCam.csidLite0);
        unmapWindow(gCam.cpas);
        return false;
    }

    memset(buf, 0x5a, bufBytes);
    dcacheCleanInv(reinterpret_cast<uintptr_t>(buf), bufBytes);

    bool ok = false;
    bool camssStarted = false;
    bool sensorPowered = false;
    bool cciActive = false;
    bool csidRstOk = false;
    bool cciOk = false;
    uint8_t stByte = 0;
    CciBus bus{};
    const PinSave ps{
        rd32(gCam.tlmm, kTlmmCtl(s.gpio_reset)),
        rd32(gCam.tlmm, kTlmmIo(s.gpio_reset)),
        rd32(gCam.tlmm, kTlmmCtl(s.gpio_vana)),
        rd32(gCam.tlmm, kTlmmIo(s.gpio_vana)),
    };

    // Power up sensor and load init+mode tables first so MIPI lanes settle in clean LP-11 SW standby.
    sensorPowered = applyPowerSteps(s, s.power_up, s.power_up_count, true);
    if (!sensorPowered) {
        kprintf("NT01_CAM live[%u] power_up failed\n", s.sensor_index);
        goto stop;
    }

    cciActive = cciTake(bus, s.gpio_sda, s.gpio_scl);
    if (!cciActive) {
        kprintf("NT01_CAM live[%u] cci bus not idle\n", s.sensor_index);
        goto stop;
    }

    {
        uint32_t failIdx = 0;
        if (!cciWriteTable(bus, s.slave_8bit, s.init_regs, s.init_count, &failIdx)) {
            kprintf("NT01_CAM live[%u] cci init fail idx=%u reg=%04x\n",
                    s.sensor_index, failIdx, s.init_regs[failIdx].addr);
            goto stop;
        }
        if (!cciWriteTable(bus, s.slave_8bit, m.regs, m.reg_count, &failIdx)) {
            kprintf("NT01_CAM live[%u] cci mode fail idx=%u reg=%04x\n",
                    s.sensor_index, failIdx, m.regs[failIdx].addr);
            goto stop;
        }
        if (m.frame_length_lines > 0u) {
            if (!cciWriteReg16(bus, s.slave_8bit, 0x380eu, static_cast<uint8_t>((m.frame_length_lines >> 8) & 0xffu)) ||
                !cciWriteReg16(bus, s.slave_8bit, 0x380fu, static_cast<uint8_t>(m.frame_length_lines & 0xffu))) {
                kprintf("NT01_CAM live[%u] cci vts=%u fail\n", s.sensor_index, m.frame_length_lines);
                goto stop;
            }
        }
    }

    if (!camSmmuAttach(dmaPa, bufBytes) || !camssClocksOn() || !cpasQchannelHandshake(true))
        goto stop;

    if (!csiphyOn(s.csiphy_index, settle, enableSkewCal))
        goto stop;

    {
        const uint32_t rxCfg0 = ((static_cast<uint32_t>(s.csiphy_index) + 1u) << 20) | (0x3210u << 4) | 3u;
        csidRstOk = camssStartRdi0Dma(dmaPa, stride, m.height, frameBytes, rxCfg0);
        camssStarted = true;
    }

    {
        uint32_t failIdx = 0;
        if (!cciWriteTable(bus, s.slave_8bit, s.stream_on_regs, s.stream_on_count, &failIdx)) {
            kprintf("NT01_CAM live[%u] cci stream_on fail idx=%u reg=%04x\n",
                    s.sensor_index, failIdx, s.stream_on_regs[failIdx].addr);
            goto stop;
        }
        uint32_t stAck = 0;
        (void)cciReadRegs16(bus, s.slave_8bit, 0x0100u, &stByte, 1u, stAck);
        cciOk = true;
    }

    for (unsigned ms = 0; ms < 400; ms += 10) {
        IOSleep(10);
        const uint32_t csidRdi0Now = rd32(gCam.csidLite0, 0x0ecu);
        if (ms >= 150u && (csidRdi0Now & (1u << 3)) != 0u) break;
    }
    dcacheCleanInv(reinterpret_cast<uintptr_t>(buf), bufBytes);

    {
        const uint32_t smmuGfsr = rd32(gCam.smmu, 0x48u);
        const uint32_t csidTop = rd32(gCam.csidLite0, 0x07cu);
        const uint32_t csidRx = rd32(gCam.csidLite0, 0x09cu);
        const uint32_t csidRdi0 = rd32(gCam.csidLite0, 0x0ecu);
        const uint32_t rxPkt = rd32(gCam.csidLite0, 0x250u);
        const uint32_t rdiErr = rd32(gCam.csidLite0, 0x580u);
        const uint32_t fm0 = rd32(gCam.csidLite0, 0x584u);
        const uint32_t fm1 = rd32(gCam.csidLite0, 0x588u);
        const uint32_t vfeTop = rd32(gCam.csidLite0, 0x101cu);
        const uint32_t vfeBus = rd32(gCam.csidLite0, 0x1228u);
        const uint32_t vfeBus1 = rd32(gCam.csidLite0, 0x122cu);
        const uint32_t wmAddr = rd32(gCam.csidLite0, 0x1404u);
        const uint32_t phy0 = gCam.csiphy.va ? rd32(gCam.csiphy, 0x10b0u) : 0u;
        const uint32_t phy1 = gCam.csiphy.va ? rd32(gCam.csiphy, 0x10b4u) : 0u;
        const uint32_t phy2 = gCam.csiphy.va ? rd32(gCam.csiphy, 0x0340u) : 0u;

        uint32_t nonSent = 0;
        uint8_t mn = 0xffu, mx = 0u;
        uint64_t sum = 0, diffSum = 0;
        for (size_t i = 0; i < frameBytes; ++i) {
            const uint8_t v = buf[i];
            if (v != 0x5au) ++nonSent;
            if (v < mn) mn = v;
            if (v > mx) mx = v;
            sum += v;
            if (i > 0u) {
                const uint8_t p = buf[i - 1u];
                diffSum += (v >= p) ? static_cast<uint64_t>(v - p) : static_cast<uint64_t>(p - v);
            }
        }
        int firstMissRow = -1, lastHitRow = -1;
        for (uint32_t y = 0; y < m.height; ++y) {
            const uint8_t *row = buf + static_cast<size_t>(y) * stride;
            uint32_t hit = 0;
            for (uint32_t x = 0; x < packedLine; ++x) {
                if (row[x] != 0x5au) ++hit;
            }
            if (hit >= packedLine / 2u) {
                lastHitRow = static_cast<int>(y);
            } else if (firstMissRow < 0) {
                firstMissRow = static_cast<int>(y);
            }
        }
        const uint32_t mean = frameBytes ? static_cast<uint32_t>(sum / frameBytes) : 0u;
        const size_t mid = static_cast<size_t>(m.height / 2u) * stride;

        IOLog("NT01_CAM live[%u] %s %ux%u settle=%u skew=%u rst=%u cci=%u st=%02x csid=%08x/%08x/%08x rxpkt=%08x err=%08x fm=%08x/%08x vfe=%08x/%08x/%08x wm=%08x phy=%02x/%02x/%02x gfsr=%08x chg=%u/%u rows=%d..%d min=%02x max=%02x mean=%u diff=%llu mid=%02x%02x%02x%02x%02x%02x%02x%02x\n",
              s.sensor_index, s.name, m.width, m.height, settle, enableSkewCal ? 1u : 0u,
              csidRstOk ? 1u : 0u, cciOk ? 1u : 0u,
              stByte, csidTop, csidRx, csidRdi0, rxPkt, rdiErr, fm0, fm1, vfeTop, vfeBus, vfeBus1, wmAddr,
              phy0 & 0xffu, phy1 & 0xffu, phy2 & 0xffu, smmuGfsr, nonSent, frameBytes,
              firstMissRow, lastHitRow,
              mn, mx, mean, static_cast<unsigned long long>(diffSum),
              buf[mid + 0u], buf[mid + 1u], buf[mid + 2u], buf[mid + 3u],
              buf[mid + 4u], buf[mid + 5u], buf[mid + 6u], buf[mid + 7u]);
        kprintf("NT01_CAM live[%u] %s %ux%u settle=%u skew=%u rst=%u cci=%u st=%02x csid=%08x/%08x/%08x rxpkt=%08x err=%08x fm=%08x/%08x vfe=%08x/%08x/%08x wm=%08x phy=%02x/%02x/%02x gfsr=%08x chg=%u/%u rows=%d..%d min=%02x max=%02x mean=%u diff=%llu\n",
                s.sensor_index, s.name, m.width, m.height, settle, enableSkewCal ? 1u : 0u,
                csidRstOk ? 1u : 0u, cciOk ? 1u : 0u,
                stByte, csidTop, csidRx, csidRdi0, rxPkt, rdiErr, fm0, fm1, vfeTop, vfeBus, vfeBus1, wmAddr,
                phy0 & 0xffu, phy1 & 0xffu, phy2 & 0xffu, smmuGfsr, nonSent, frameBytes,
                firstMissRow, lastHitRow,
                mn, mx, mean, static_cast<unsigned long long>(diffSum));

        native_camera_stats[12] = nonSent;
        native_camera_stats[13] = rxPkt;
        native_camera_stats[14] = vfeBus | vfeBus1;
        native_camera_stats[15] = smmuGfsr | rdiErr;

        ok = (smmuGfsr == 0u) && (rdiErr == 0u) &&
             (nonSent > (frameBytes * 9u) / 10u) && (mn != mx) && (diffSum > 0u);
    }

stop:
    if (cciActive) {
        if (cciOk) {
            uint32_t dummy = 0;
            (void)cciWriteTable(bus, s.slave_8bit, s.stream_off_regs, s.stream_off_count, &dummy);
            IOSleep(35);
        }
        cciGiveBack(bus);
        cciActive = false;
    }
    (void)sensorPowered;
    (void)applyPowerSteps(s, s.power_down, s.power_down_count, false);
    wr32(gCam.tlmm, kTlmmIo(s.gpio_reset), ps.rstIo & 2u);
    wr32(gCam.tlmm, kTlmmCtl(s.gpio_reset), ps.rstCfg);
    wr32(gCam.tlmm, kTlmmIo(s.gpio_vana), ps.vanaIo & 2u);
    wr32(gCam.tlmm, kTlmmCtl(s.gpio_vana), ps.vanaCfg);
    csiphyOff();
    if (camssStarted) camssStopRdi0Dma();
    if (gCam.cpasQchUp) (void)cpasQchannelHandshake(false);
    camssClocksOff();
    camSmmuDetach();
    mem->complete();
    mem->release();
    unmapWindow(gCam.smmu);
    unmapWindow(gCam.csidLite0);
    unmapWindow(gCam.cpas);
    return ok;
}

enum SlotState : uint8_t {
    SlotFree = 0,
    SlotWriting = 1,
    SlotReady = 2,
    SlotReading = 3,
};

struct CamStreamCtx {
    IOLock *lock = nullptr;
    IOBufferMemoryDescriptor *slotMem[kNt01CamRingSlots]{};
    uint64_t slotPa[kNt01CamRingSlots]{};
    uint8_t *slotVa[kNt01CamRingSlots]{};
    SlotState slotState[kNt01CamRingSlots]{};
    uint64_t slotSeq[kNt01CamRingSlots]{};
    uint64_t slotTs[kNt01CamRingSlots]{};
    uint32_t slotExp[kNt01CamRingSlots]{};
    uint32_t slotGain[kNt01CamRingSlots]{};
    uint32_t slotVts[kNt01CamRingSlots]{};

    bool workerReady = false;
    bool streaming = false;
    bool wantStart = false;
    bool wantStop = false;
    bool ucOpen = false;
    uint32_t wantSensor = 0;
    uint32_t wantMode = 1;
    uint32_t activeSensor = 0;
    uint32_t activeMode = 1;
    uint32_t frameBytes = 0;
    uint32_t stride = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t minVts = 0;
    uint32_t lineNs = 0;
    uint32_t curExp = 0;
    uint32_t curGain = 0;
    uint32_t curVts = 0;
    uint32_t nextExp = 0;
    uint32_t nextGain = 0;
    uint32_t nextVts = 0;
    uint64_t nextFromSeq = 0;
    uint32_t askExp = 0;
    uint32_t askGain = 0;
    uint32_t askVts = 0;
    bool askPending = false;
    uint32_t activeReaders = 0;
    uint32_t errors = 0;
    uint64_t framesDone = 0;
    uint64_t framesGiven = 0;
    uint64_t lastAcquireMs = 0;
    uint32_t waitToken = 0;
    uint32_t startToken = 0;
};

CamStreamCtx *gStream = nullptr;

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

bool writeSensorExposure(const CciBus &bus, const Nt01CamSensorSpec &s, const Nt01CamMode &m,
                         uint32_t &expLines, uint32_t &gain, uint32_t &vts) {
    constexpr uint32_t kExpMargin = 40u;
    const uint32_t minVts = m.frame_length_lines ? m.frame_length_lines : (m.height + 64u);
    if (gain < 0x100u) gain = 0x100u;
    if (gain > 0x0f80u) gain = 0x0f80u;
    if (expLines < 8u) expLines = 8u;
    if (expLines > 0xffe0u - kExpMargin) expLines = 0xffe0u - kExpMargin;
    if (vts == 0u) vts = (expLines + kExpMargin > minVts) ? (expLines + kExpMargin) : minVts;
    if (vts < minVts) vts = minVts;
    if (vts > 0xffe0u) vts = 0xffe0u;
    if (expLines > vts - kExpMargin) expLines = vts - kExpMargin;

    bool ok = cciWriteTable(bus, s.slave_8bit, s.grp_on_regs, s.grp_on_count, nullptr);
    ok = ok && cciWriteReg16(bus, s.slave_8bit, 0x380eu, static_cast<uint8_t>((vts >> 8) & 0xffu));
    ok = ok && cciWriteReg16(bus, s.slave_8bit, 0x380fu, static_cast<uint8_t>(vts & 0xffu));
    if (s.sensor_index == 1u) {
        ok = ok && cciWriteReg16(bus, s.slave_8bit, 0x3500u, static_cast<uint8_t>((expLines >> 16) & 0xfu));
    }
    ok = ok && cciWriteReg16(bus, s.slave_8bit, 0x3501u, static_cast<uint8_t>((expLines >> 8) & 0xffu));
    ok = ok && cciWriteReg16(bus, s.slave_8bit, 0x3502u, static_cast<uint8_t>(expLines & 0xffu));
    ok = ok && cciWriteReg16(bus, s.slave_8bit, 0x3508u, static_cast<uint8_t>((gain >> 8) & 0x1fu));
    ok = ok && cciWriteReg16(bus, s.slave_8bit, 0x3509u, static_cast<uint8_t>(gain & 0xffu));
    ok = ok && cciWriteTable(bus, s.slave_8bit, s.grp_off_regs, s.grp_off_count, nullptr);
    return ok;
}

void runContinuousSession(CamStreamCtx &ctx, uint32_t sensorIdx, uint32_t modeIdx) {
    if (sensorIdx >= 2u || modeIdx >= gNt01CamSensors[sensorIdx].mode_count) {
        IOLockLock(ctx.lock);
        ++ctx.errors;
        ctx.wantStart = false;
        IOLockWakeup(ctx.lock, &ctx.startToken, false);
        IOLockUnlock(ctx.lock);
        return;
    }
    const auto &s = gNt01CamSensors[sensorIdx];
    const auto &m = s.modes[modeIdx];
    const uint8_t settle = static_cast<uint8_t>(m.settle);
    const uint32_t packedLine = (m.width * 10u) / 8u;
    const uint32_t stride = (packedLine + 15u) & ~15u;
    const uint32_t frameBytes = stride * m.height;
    if (frameBytes > kNt01CamSlotBytes) {
        IOLockLock(ctx.lock);
        ++ctx.errors;
        ctx.wantStart = false;
        IOLockWakeup(ctx.lock, &ctx.startToken, false);
        IOLockUnlock(ctx.lock);
        return;
    }
    const uint32_t lineNs = (m.fps_milli && m.frame_length_lines)
        ? static_cast<uint32_t>((1000000000ULL * 1000ULL) / (static_cast<uint64_t>(m.fps_milli) * m.frame_length_lines))
        : 10000u;

    uint64_t maxPaEnd = 0;
    for (uint32_t i = 0; i < kNt01CamRingSlots; ++i) {
        const uint64_t end = ctx.slotPa[i] + kNt01CamSlotBytes;
        if (end > maxPaEnd) maxPaEnd = end;
    }

    bool subsysUp = false, mappedWindows = false, sensorPowered = false;
    bool cciActive = false, cciStreaming = false, camssStarted = false;
    uint32_t initExp = (sensorIdx == 0u) ? 800u : 512u;
    uint32_t initGain = 0x0400u;
    uint32_t initVts = m.frame_length_lines;
    CciBus bus{};
    PinSave ps{};

    subsysUp = camSubsysOn();
    if (!subsysUp) goto cleanup;

    if (!mapWindow(gCam.cpas, kCpasBase, kCpasSize) ||
        !mapWindow(gCam.csidLite0, kCsidLite0Base, kCsidLite0Size) ||
        !mapWindow(gCam.smmu, kAppsSmmuBase, kAppsSmmuSize)) {
        goto cleanup;
    }
    mappedWindows = true;

    ps = PinSave{
        rd32(gCam.tlmm, kTlmmCtl(s.gpio_reset)),
        rd32(gCam.tlmm, kTlmmIo(s.gpio_reset)),
        rd32(gCam.tlmm, kTlmmCtl(s.gpio_vana)),
        rd32(gCam.tlmm, kTlmmIo(s.gpio_vana)),
    };

    sensorPowered = applyPowerSteps(s, s.power_up, s.power_up_count, true);
    if (!sensorPowered) goto cleanup;

    cciActive = cciTake(bus, s.gpio_sda, s.gpio_scl);
    if (!cciActive) goto cleanup;

    if (!cciWriteTable(bus, s.slave_8bit, s.init_regs, s.init_count, nullptr) ||
        !cciWriteTable(bus, s.slave_8bit, m.regs, m.reg_count, nullptr)) {
        goto cleanup;
    }
    if (m.frame_length_lines > 0u) {
        if (!cciWriteReg16(bus, s.slave_8bit, 0x380eu, static_cast<uint8_t>((m.frame_length_lines >> 8) & 0xffu)) ||
            !cciWriteReg16(bus, s.slave_8bit, 0x380fu, static_cast<uint8_t>(m.frame_length_lines & 0xffu))) {
            goto cleanup;
        }
    }

    if (!camSmmuAttach(ctx.slotPa[0], kNt01CamSlotBytes) || !camssClocksOn() || !cpasQchannelHandshake(true))
        goto cleanup;

    if (!csiphyOn(s.csiphy_index, settle, false))
        goto cleanup;

    {
        const uint32_t rxCfg0 = ((static_cast<uint32_t>(s.csiphy_index) + 1u) << 20) | (0x3210u << 4) | 3u;
        // frameIncrOverride = 0u ensures WM0 rewrites current slot rather than stepping past buffer on a late update.
        (void)camssStartRdi0Dma(ctx.slotPa[0], stride, m.height, frameBytes, rxCfg0, 0u);
        camssStarted = true;
    }

    (void)writeSensorExposure(bus, s, m, initExp, initGain, initVts);

    IOLockLock(ctx.lock);
    for (uint32_t i = 0; i < kNt01CamRingSlots; ++i) {
        ctx.slotState[i] = SlotFree;
        ctx.slotSeq[i] = 0;
        ctx.slotTs[i] = 0;
    }
    ctx.activeSensor = sensorIdx;
    ctx.activeMode = modeIdx;
    ctx.width = m.width;
    ctx.height = m.height;
    ctx.stride = stride;
    ctx.frameBytes = frameBytes;
    ctx.minVts = m.frame_length_lines;
    ctx.lineNs = lineNs;
    ctx.curExp = ctx.nextExp = initExp;
    ctx.curGain = ctx.nextGain = initGain;
    ctx.curVts = ctx.nextVts = initVts;
    ctx.nextFromSeq = 0;
    ctx.askPending = false;
    ctx.framesDone = 0;
    ctx.framesGiven = 0;
    ctx.lastAcquireMs = nowMs();
    ctx.streaming = true;
    ctx.wantStart = false;
    ctx.wantStop = false;
    IOLockWakeup(ctx.lock, &ctx.startToken, false);
    IOLockUnlock(ctx.lock);

    if (!cciWriteTable(bus, s.slave_8bit, s.stream_on_regs, s.stream_on_count, nullptr)) {
        goto cleanup;
    }
    cciStreaming = true;
    IOLog("NT01_CAM stream start sensor=%u (%s) mode=%u %ux%u stride=%u minVts=%u lineNs=%u\n",
          sensorIdx, s.name, modeIdx, m.width, m.height, stride, m.frame_length_lines, lineNs);

    {
        int writing = -1;
        int pendingSlot = 0;
        uint64_t lastFrameMs = nowMs();
        uint64_t lastDoneSeen = 0;

        while (true) {
            IOSleep(2);
            const uint64_t now = nowMs();
            const uint32_t rdiIrq = rd32(gCam.csidLite0, 0x0ecu);
            const uint32_t handled = rdiIrq & ((1u << 3) | (1u << 4));
            if (handled) {
                wr32(gCam.csidLite0, 0x0f4u, handled);
                wr32(gCam.csidLite0, 0x014u, 1u);
            }

            const bool eof = (rdiIrq & (1u << 3)) != 0u;
            const bool sof = (rdiIrq & (1u << 4)) != 0u;
            bool doAe = false;
            uint32_t aeExp = 0, aeGain = 0, aeVts = 0;
            bool shouldStop = false;

            IOLockLock(ctx.lock);
            if (eof && writing >= 0) {
                lastFrameMs = now;
                ++ctx.framesDone;
                lastDoneSeen = ctx.framesDone;
                if (ctx.nextFromSeq && ctx.framesDone >= ctx.nextFromSeq) {
                    ctx.curExp = ctx.nextExp;
                    ctx.curGain = ctx.nextGain;
                    ctx.curVts = ctx.nextVts;
                    ctx.nextFromSeq = 0;
                }
                ctx.slotState[writing] = SlotReady;
                ctx.slotSeq[writing] = ctx.framesDone;
                ctx.slotTs[writing] = mach_absolute_time();
                ctx.slotExp[writing] = ctx.curExp;
                ctx.slotGain[writing] = ctx.curGain;
                ctx.slotVts[writing] = ctx.curVts;
                IOLockWakeup(ctx.lock, &ctx.waitToken, false);
                if (ctx.askPending) {
                    doAe = true;
                    aeExp = ctx.askExp;
                    aeGain = ctx.askGain;
                    aeVts = ctx.askVts;
                    ctx.askPending = false;
                }
            }
            if (sof) {
                if (pendingSlot >= 0) {
                    writing = pendingSlot;
                    pendingSlot = -1;
                }
                if (writing >= 0) {
                    ctx.slotState[writing] = SlotWriting;
                }
                int pick = -1;
                for (uint32_t off = 1; off <= kNt01CamRingSlots; ++off) {
                    const int c = (writing + static_cast<int>(off)) % static_cast<int>(kNt01CamRingSlots);
                    if (c == writing || ctx.slotState[c] == SlotReading) continue;
                    if (ctx.slotState[c] == SlotFree) {
                        pick = c;
                        break;
                    }
                    if (pick < 0 || ctx.slotSeq[c] < ctx.slotSeq[pick]) pick = c;
                }
                if (pick >= 0) {
                    pendingSlot = pick;
                    const uint64_t pa = ctx.slotPa[pick];
                    wr32(gCam.csidLite0, 0x1404u, static_cast<uint32_t>(pa >> 8));
                    wr32(gCam.csidLite0, 0x1470u, static_cast<uint32_t>(pa & 0xffu));
                    wr32(gCam.csidLite0, 0x103cu, 0x4u);
                    wr32(gCam.csidLite0, 0x018u, 0x00100010u);
                }
            }
            if (ctx.wantStop || (ctx.wantStart && (ctx.wantSensor != sensorIdx || ctx.wantMode != modeIdx)) ||
                (now - ctx.lastAcquireMs > 5000ULL) || (now - lastFrameMs > 2500ULL)) {
                shouldStop = true;
            }
            IOLockUnlock(ctx.lock);

            if (shouldStop) {
                if (now - lastFrameMs > 2500ULL) {
                    IOLog("NT01_CAM stream timeout sensor=%u rdi=%08x rx=%08x err=%08x\n",
                          sensorIdx, rdiIrq, rd32(gCam.csidLite0, 0x09cu), rd32(gCam.csidLite0, 0x580u));
                }
                break;
            }

            if (doAe) {
                if (writeSensorExposure(bus, s, m, aeExp, aeGain, aeVts)) {
                    IOLockLock(ctx.lock);
                    ctx.nextExp = aeExp;
                    ctx.nextGain = aeGain;
                    ctx.nextVts = aeVts;
                    ctx.nextFromSeq = lastDoneSeen + 2u;
                    IOLockUnlock(ctx.lock);
                }
            }

            if (eof && (lastDoneSeen % 60u) == 0u) {
                const uint32_t gfsr = rd32(gCam.smmu, 0x48u);
                if (gfsr != 0u) {
                    IOLog("NT01_CAM stream smmu gfsr=%08x\n", gfsr);
                    break;
                }
            }
        }
    }

cleanup:
    IOLockLock(ctx.lock);
    const bool wasStreaming = ctx.streaming;
    if (!wasStreaming) ++ctx.errors;
    ctx.streaming = false;
    for (uint32_t i = 0; i < kNt01CamRingSlots; ++i) {
        if (ctx.slotState[i] != SlotReading) ctx.slotState[i] = SlotFree;
    }
    IOLockWakeup(ctx.lock, &ctx.waitToken, false);
    IOLockWakeup(ctx.lock, &ctx.startToken, false);
    IOLockUnlock(ctx.lock);

    if (cciActive) {
        if (cciStreaming) {
            (void)cciWriteTable(bus, s.slave_8bit, s.stream_off_regs, s.stream_off_count, nullptr);
            IOSleep(35);
        }
        cciGiveBack(bus);
    }
    if (mappedWindows) {
        (void)applyPowerSteps(s, s.power_down, s.power_down_count, false);
        wr32(gCam.tlmm, kTlmmIo(s.gpio_reset), ps.rstIo & 2u);
        wr32(gCam.tlmm, kTlmmCtl(s.gpio_reset), ps.rstCfg);
        wr32(gCam.tlmm, kTlmmIo(s.gpio_vana), ps.vanaIo & 2u);
        wr32(gCam.tlmm, kTlmmCtl(s.gpio_vana), ps.vanaCfg);
        csiphyOff();
        if (camssStarted) camssStopRdi0Dma();
        if (gCam.cpasQchUp) (void)cpasQchannelHandshake(false);
        camssClocksOff();
        camSmmuDetach();
        unmapWindow(gCam.smmu);
        unmapWindow(gCam.csidLite0);
        unmapWindow(gCam.cpas);
    }
    if (subsysUp) camSubsysOff();
    IOLog("NT01_CAM stream stop sensor=%u done=%llu given=%llu\n",
          sensorIdx, ctx.framesDone, ctx.framesGiven);
}

void runCameraService(CamHw &hw) {
    (void)hw;
    CamStreamCtx ctx{};
    ctx.lock = IOLockAlloc();
    if (!ctx.lock) return;

    for (uint32_t i = 0; i < kNt01CamRingSlots; ++i) {
        ctx.slotMem[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            kNt01CamSlotBytes,
            0x0000000ffffff000ULL);
        if (!ctx.slotMem[i]) {
            IOLog("NT01_CAM ring slot[%u] alloc failed\n", i);
            goto fail_free;
        }
        ctx.slotMem[i]->prepare();
        IOByteCount segLen = 0;
        ctx.slotPa[i] = ctx.slotMem[i]->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        ctx.slotVa[i] = static_cast<uint8_t *>(ctx.slotMem[i]->getBytesNoCopy());
        if (!ctx.slotPa[i] || segLen < kNt01CamSlotBytes || !ctx.slotVa[i]) {
            IOLog("NT01_CAM ring slot[%u] invalid pa=%llx seg=%llu\n", i, ctx.slotPa[i],
                  static_cast<unsigned long long>(segLen));
            goto fail_free;
        }
        memset(ctx.slotVa[i], 0x00, kNt01CamSlotBytes);
        dcacheCleanInv(reinterpret_cast<uintptr_t>(ctx.slotVa[i]), kNt01CamSlotBytes);
    }

    ctx.workerReady = true;
    gStream = &ctx;
    {
        void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!modHandle) {
            IOLog("NT01_CAM preModLoad failed\n");
            goto fail_free;
        }
        native_camera_service_static_init();
        if (OSMetaClass::postModLoad(modHandle)) {
            IOLog("NT01_CAM postModLoad failed\n");
            goto fail_free;
        }
    }
    nt01_camera_service_start();
    native_camera_stats[0] = 100;
    IOLog("NT01_CAM service ready mode=5 rear=1(id=%06x) front=1(id=%04x)\n",
          native_camera_stats[3], native_camera_stats[4]);
    kprintf("NT01_CAM service ready mode=5 rear=1(id=%06x) front=1(id=%04x)\n",
            native_camera_stats[3], native_camera_stats[4]);

    while (true) {
        IOLockLock(ctx.lock);
        while (!ctx.wantStart) {
            IOLockSleep(ctx.lock, &ctx.startToken, THREAD_UNINT);
        }
        const uint32_t sensorIdx = ctx.wantSensor;
        const uint32_t modeIdx = ctx.wantMode;
        IOLockUnlock(ctx.lock);
        runContinuousSession(ctx, sensorIdx, modeIdx);
    }

fail_free:
    for (uint32_t i = 0; i < kNt01CamRingSlots; ++i) {
        if (ctx.slotMem[i]) {
            ctx.slotMem[i]->complete();
            ctx.slotMem[i]->release();
            ctx.slotMem[i] = nullptr;
        }
    }
    IOLockFree(ctx.lock);
}

void cameraWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "nt01-camera");
    CamHw hw{};
    hw.mode = gCamMode;
    gCamPtr = &hw;
    native_camera_stats[0] = 1;
    native_camera_stats[1] = gCam.mode;
    // Wait until GMU cold init + initial GPU frame retire settle so mmcx and ACTIVE0 are ready.
    uint32_t gpuSub = 0, gpuRet = 0;
    for (unsigned attempt = 0; attempt < 300; ++attempt) {
        if (native_adreno_fences(&gpuSub, &gpuRet) && gpuRet != 0) break;
        IOSleep(100);
    }
    IOSleep(1500);  // Extra margin for Wi-Fi / Display boot RPMh votes to settle.
    kprintf("NT01_CAM step=0 gpu_fences=%u/%u\n", gpuSub, gpuRet);
    IOSleep(20);

    bool dbOk = false;
    if (!mapWindow(gCam.gcc, kGccBase, kGccSize) ||
        !mapWindow(gCam.tlmm, kTlmmBase, kTlmmSize) ||
        !mapWindow(gCam.camcc, kCamCcBase, kCamCcSize)) {
        native_camera_stats[2] = static_cast<uint32_t>(-12);
        goto out;
    }
    native_camera_stats[0] = 2;
    kprintf("NT01_CAM step=1 map_ok\n");
    IOSleep(20);

    for (unsigned attempt = 0; attempt < 300 && !(dbOk = initCmdDb()); ++attempt) IOSleep(50);
    if (!dbOk) {
        native_camera_stats[2] = static_cast<uint32_t>(-2);
        kprintf("NT01_CAM initCmdDb timeout\n");
        goto out;
    }
    native_camera_stats[0] = 3;
    kprintf("NT01_CAM step=2 cmddb ldom5=%x ldom1=%x ldom2=%x ldom6=%x bobb1=%x ldoi2=%x ldoi3=%x\n",
            gCam.rails[RailLdom5].addr, gCam.rails[RailLdom1].addr, gCam.rails[RailLdom2].addr,
            gCam.rails[RailLdom6].addr, gCam.rails[RailBobb1].addr,
            gCam.rails[RailLdoi2].addr, gCam.rails[RailLdoi3].addr);
    IOSleep(20);

    if (!camSubsysOn()) {
        native_camera_stats[2] = static_cast<uint32_t>(-5);
        goto out;
    }
    native_camera_stats[0] = 4;

    {
        const bool rearOk = probeSensor(gNt01CamSensors[0]);
        const bool frontOk = probeSensor(gNt01CamSensors[1]);
        const bool tpgOk = (gCam.mode == 2u) ? runTpgCaptureTest() : true;
        const bool liveRearOk = (gCam.mode == 3u || gCam.mode == 4u) ? runLiveSensorCaptureTest(gNt01CamSensors[0], 1u, 0u, false) : true;
        const bool liveFrontOk = (gCam.mode == 3u || gCam.mode == 4u) ? runLiveSensorCaptureTest(gNt01CamSensors[1], 1u, 0u, false) : true;
        camSubsysOff();
        IOLog("NT01_CAM probe done mode=%u rear=%u(id=%06x) front=%u(id=%04x) tpg=%u live_rear=%u live_front=%u rails=%02x gdsc=%08x pll2=%08x\n",
              gCam.mode, rearOk ? 1u : 0u, native_camera_stats[3],
              frontOk ? 1u : 0u, native_camera_stats[4], tpgOk ? 1u : 0u,
              liveRearOk ? 1u : 0u, liveFrontOk ? 1u : 0u,
              native_camera_stats[7], native_camera_stats[8], native_camera_stats[9]);
        kprintf("NT01_CAM probe done mode=%u rear=%u(id=%06x) front=%u(id=%04x) tpg=%u live_rear=%u live_front=%u rails=%02x gdsc=%08x pll2=%08x\n",
                gCam.mode, rearOk ? 1u : 0u, native_camera_stats[3],
                frontOk ? 1u : 0u, native_camera_stats[4], tpgOk ? 1u : 0u,
                liveRearOk ? 1u : 0u, liveFrontOk ? 1u : 0u,
                native_camera_stats[7], native_camera_stats[8], native_camera_stats[9]);
        if (rearOk && frontOk && tpgOk && liveRearOk && liveFrontOk) {
            native_camera_stats[0] = 100;
            if (gCam.mode >= 5u) runCameraService(hw);
        } else {
            native_camera_stats[0] = 90;
            native_camera_stats[2] = static_cast<uint32_t>(
                !rearOk ? -200 : (!frontOk ? -201 : (!tpgOk ? -203 : (!liveRearOk ? -204 : -205))));
        }
    }

out:
    camSubsysOff();
    unmapWindow(gCam.camcc);
    unmapWindow(gCam.tlmm);
    unmapWindow(gCam.gcc);
    gCamPtr = nullptr;
    thread_terminate(current_thread());
}

#undef gCam

}  // namespace

extern "C" void nt01_cam_uc_open(void) {
    if (!gStream) return;
    IOLockLock(gStream->lock);
    gStream->ucOpen = true;
    IOLockUnlock(gStream->lock);
}

extern "C" void nt01_cam_uc_close(void) {
    if (!gStream) return;
    IOLockLock(gStream->lock);
    gStream->ucOpen = false;
    gStream->wantStart = false;
    gStream->wantStop = true;
    IOLockWakeup(gStream->lock, &gStream->startToken, false);
    IOLockWakeup(gStream->lock, &gStream->waitToken, false);
    IOLockUnlock(gStream->lock);
}

extern "C" IOBufferMemoryDescriptor *nt01_cam_uc_memory(uint32_t type) {
    if (!gStream || type >= kNt01CamRingSlots || !gStream->slotMem[type]) return nullptr;
    gStream->slotMem[type]->retain();
    return gStream->slotMem[type];
}

extern "C" int nt01_cam_uc_start(uint32_t sensorIdx, uint32_t modeIdx, uint64_t out[8]) {
    if (!gStream || sensorIdx >= 2u || modeIdx >= gNt01CamSensors[sensorIdx].mode_count) return -1;
    IOLockLock(gStream->lock);
    const uint32_t prevErr = gStream->errors;
    gStream->wantSensor = sensorIdx;
    gStream->wantMode = modeIdx;
    gStream->wantStart = true;
    gStream->wantStop = gStream->streaming && (gStream->activeSensor != sensorIdx || gStream->activeMode != modeIdx);
    gStream->lastAcquireMs = nowMs();
    IOLockWakeup(gStream->lock, &gStream->startToken, false);
    uint64_t deadline = 0;
    clock_interval_to_deadline(5000u, kMillisecondScale, &deadline);
    while (!(gStream->streaming && gStream->activeSensor == sensorIdx && !gStream->wantStart)) {
        if (gStream->errors != prevErr) break;
        if (IOLockSleepDeadline(gStream->lock, &gStream->startToken, deadline, THREAD_INTERRUPTIBLE) != THREAD_AWAKENED)
            break;
    }
    const bool ok = gStream->streaming && gStream->activeSensor == sensorIdx && !gStream->wantStart;
    if (ok) {
        out[0] = gStream->width;
        out[1] = gStream->height;
        out[2] = gStream->stride;
        out[3] = 0u;  // BGGR
        out[4] = gStream->minVts;
        out[5] = gStream->lineNs;
        out[6] = 256u;
        out[7] = 3968u;
    }
    IOLockUnlock(gStream->lock);
    return ok ? 0 : -1;
}

extern "C" int nt01_cam_uc_stop(void) {
    if (!gStream) return -1;
    IOLockLock(gStream->lock);
    gStream->wantStart = false;
    gStream->wantStop = true;
    IOLockWakeup(gStream->lock, &gStream->startToken, false);
    IOLockWakeup(gStream->lock, &gStream->waitToken, false);
    uint64_t deadline = 0;
    clock_interval_to_deadline(3000u, kMillisecondScale, &deadline);
    while (gStream->streaming) {
        if (IOLockSleepDeadline(gStream->lock, &gStream->startToken, deadline, THREAD_INTERRUPTIBLE) != THREAD_AWAKENED)
            break;
    }
    IOLockUnlock(gStream->lock);
    return 0;
}

extern "C" int nt01_cam_uc_acquire(uint32_t timeoutMs, uint64_t out[8]) {
    if (!gStream) return -1;
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutMs ? timeoutMs : 1u, kMillisecondScale, &deadline);
    IOLockLock(gStream->lock);
    gStream->lastAcquireMs = nowMs();
    int best = -1;
    while (true) {
        if (!gStream->streaming) {
            IOLockUnlock(gStream->lock);
            return -1;
        }
        best = -1;
        for (uint32_t i = 0; i < kNt01CamRingSlots; ++i) {
            if (gStream->slotState[i] == SlotReady && gStream->slotSeq[i] > gStream->framesGiven) {
                if (best < 0 || gStream->slotSeq[i] > gStream->slotSeq[best]) best = static_cast<int>(i);
            }
        }
        if (best >= 0) break;
        const int r = IOLockSleepDeadline(gStream->lock, &gStream->waitToken, deadline, THREAD_INTERRUPTIBLE);
        if (r != THREAD_AWAKENED) {
            IOLockUnlock(gStream->lock);
            return 1;
        }
    }
    gStream->slotState[best] = SlotReading;
    ++gStream->activeReaders;
    gStream->framesGiven = gStream->slotSeq[best];
    gStream->lastAcquireMs = nowMs();
    out[0] = static_cast<uint64_t>(best);
    out[1] = gStream->slotSeq[best];
    out[2] = gStream->slotTs[best];
    out[3] = gStream->slotExp[best];
    out[4] = gStream->slotGain[best];
    out[5] = gStream->slotVts[best];
    out[6] = gStream->activeSensor;
    out[7] = gStream->frameBytes;
    uint8_t *const va = gStream->slotVa[best];
    const size_t bytes = gStream->frameBytes;
    IOLockUnlock(gStream->lock);

    dcacheCleanInv(reinterpret_cast<uintptr_t>(va), bytes);
    return 0;
}

extern "C" int nt01_cam_uc_release(uint32_t slotIdx) {
    if (!gStream || slotIdx >= kNt01CamRingSlots) return -1;
    IOLockLock(gStream->lock);
    if (gStream->slotState[slotIdx] == SlotReading) {
        gStream->slotState[slotIdx] = SlotFree;
        if (gStream->activeReaders > 0u) --gStream->activeReaders;
    }
    gStream->lastAcquireMs = nowMs();
    IOLockUnlock(gStream->lock);
    return 0;
}

extern "C" int nt01_cam_uc_set_exposure(uint32_t expLines, uint32_t gain, uint32_t frameLines) {
    if (!gStream) return -1;
    IOLockLock(gStream->lock);
    gStream->askExp = expLines;
    gStream->askGain = gain;
    gStream->askVts = frameLines;
    gStream->askPending = true;
    IOLockUnlock(gStream->lock);
    return 0;
}

extern "C" void nt01_cam_uc_get_status(uint64_t out[6]) {
    if (!gStream) {
        for (unsigned i = 0; i < 6; ++i) out[i] = 0;
        return;
    }
    IOLockLock(gStream->lock);
    out[0] = 2u;
    out[1] = gStream->activeSensor;
    out[2] = gStream->streaming ? 1u : 0u;
    out[3] = gStream->framesDone;
    out[4] = gStream->framesGiven;
    out[5] = gStream->errors;
    IOLockUnlock(gStream->lock);
}

extern "C" void nt01_cam_uc_log(const char *msg) {
    if (!msg) return;
    IOLog("NT01_CAM_U: %s\n", msg);
    kprintf("NT01_CAM_U: %s\n", msg);
}

extern "C" void nt01_camera_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("cam", &mode, sizeof(mode)) || !mode) return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gCamStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    gCamMode = mode;
    thread_t th = nullptr;
    if (kernel_thread_start(cameraWorker, nullptr, &th) == KERN_SUCCESS)
        thread_deallocate(th);
    else
        native_camera_stats[2] = static_cast<uint32_t>(-11);
}
