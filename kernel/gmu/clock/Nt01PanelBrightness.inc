// Qvanise BF068/HX8394D, VC0. The board DT selects DCS and inverted DBV
// byte order. The stock video-panel path sends a DCS long write (0x51).
namespace Nt01PanelBrightness {
static constexpr uint32_t kLevelMax = 2047;
static constexpr uint32_t kDbvMax = 4095;
static constexpr uint32_t kDbvMinOn = 25;

static uint32_t dbvForLevel(uint32_t level)
{
    if (!level) return 0;
    if (level >= kLevelMax) return kDbvMax;
    const uint32_t dbv = (level * kDbvMax + kLevelMax / 2) / kLevelMax;
    return dbv < kDbvMinOn ? kDbvMinOn : dbv;
}

struct TransferDiag {
    uint32_t lineBefore = 0;
    uint32_t lineAfter = 0;
    uint32_t waitUs = 0;
    uint32_t xferUs = 0;
    bool usedVblank = false;
    bool usedLp = false;
};

static void logConfig(volatile uint32_t *reg, bool useLp)
{
    if (!reg) return;
    static const char cfgFmt[] __attribute__((section("__DATA_CONST,__const"))) =
        "NT01_BL_DSI_CFG ctrl=0x%x vid=0x%x r20=0x%x r24=0x%x r28=0x%x r2c=0x%x cmd=0x%x sched=0x%x lp=%u\n";
    IOLog(cfgFmt, reg[0x04/4], reg[0x10/4], reg[0x20/4], reg[0x24/4],
          reg[0x28/4], reg[0x2c/4], reg[0x3c/4], reg[0x100/4], unsigned(useLp));
}

// The command FIFO accepts the Qualcomm four-byte DMA header followed by
// the DCS payload, padded to a word. This path inherits the running video
// scanout. Leave its PLL, PHY, regulator and timing configuration alone.
static IOReturn setLevel(volatile uint32_t *reg, volatile uint32_t *intf, uint32_t level,
                         bool useLp, TransferDiag *diag = nullptr)
{
    enum : unsigned { Control = 0x04/4, Status = 0x08/4,
        ActiveV = 0x24/4, TotalHV = 0x28/4, TotalAlt = 0x2c/4,
        Command = 0x3c/4, Length = 0x4c/4, Trigger = 0x90/4,
        Interrupt = 0x110/4, TestControl = 0x15c/4,
        Fifo = 0x17c/4, FifoReset = 0x1ec/4 };
    enum : unsigned { IntfLineCount = 0xb0/4 };
    const uint32_t control = reg[Control];
    if (diag) diag->usedLp = useLp;
    if ((control & 3u) != 3u || reg[TestControl] || (reg[Status] & 2u))
        return kIOReturnNotReady;
    const uint32_t command = reg[Command], length = reg[Length];
    auto ticksToUs = [](uint64_t ticks) -> uint32_t {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(ticks, &ns);
        return static_cast<uint32_t>(ns / 1000ULL);
    };
    uint32_t armStart = 3060u;
    uint32_t armEnd = 3102u;
    const uint32_t pairs[2][2] = {
        {reg[ActiveV], reg[TotalHV]},
        {reg[TotalHV], reg[TotalAlt]}
    };
    for (unsigned idx = 0; idx < 2; ++idx) {
        const uint32_t a = pairs[idx][0], t = pairs[idx][1];
        const uint32_t activeStart = a & 0xffffu;
        const uint32_t activeEnd = (a >> 16) & 0xffffu;
        const uint32_t vTotal = (t >> 16) & 0xffffu;
        if (activeEnd > activeStart && (activeEnd - activeStart) >= 2000u &&
            (activeEnd - activeStart) <= 3200u && vTotal > activeEnd && vTotal <= 4096u) {
            armEnd = (vTotal > 20u) ? (vTotal - 20u) : activeEnd;
            armStart = (armEnd > 40u) ? (armEnd - 40u) : 0u;
            break;
        }
    }
    bool inVblank = false;
    uint32_t waitUs = 0;
    if (intf && armStart < armEnd) {
        const uint64_t waitStart = mach_absolute_time();
        while (true) {
            const uint32_t line = intf[IntfLineCount] & 0xffffu;
            if (line >= armStart && line <= armEnd) {
                inVblank = true;
                break;
            }
            const uint32_t elapsedUs = ticksToUs(mach_absolute_time() - waitStart);
            if (elapsedUs >= 20000u) {
                waitUs = elapsedUs;
                break;
            }
            if (line < armStart) {
                const uint32_t rem = armStart - line;
                if (rem > 600u) IOSleep(1);
                else if (rem > 60u) IODelay(80);
                else IODelay(10);
            } else {
                IODelay(80);
            }
        }
        waitUs = ticksToUs(mach_absolute_time() - waitStart);
    }
    const uint32_t dbv = dbvForLevel(level);
    // Bit 0 is DMA-done (W1C). Avoid acknowledging other pending events.
    const uint32_t statusBits = 0x51115501u;
    const uint32_t cmdFlags = useLp ? 0x14000000u : 0x10000000u;
    const bool needCmdBit = (control & 4u) == 0u;
    const uint32_t lineBefore = intf ? (intf[IntfLineCount] & 0xffffu) : 0u;
    const uint64_t xferStart = mach_absolute_time();
    reg[Interrupt] = (reg[Interrupt] & ~statusBits) | 1u;
    if (needCmdBit) reg[Control] = control | 4u;
    reg[TestControl] = 0x30006;
    reg[Fifo] = 0xc0390003; // last, long, VC0, three payload bytes
    reg[Fifo] = 0x51u | ((dbv >> 8) << 8) | ((dbv & 255u) << 16);
    reg[Command] = (command & ~0xd4000000u) | cmdFlags;
    reg[Length] = 8;
    __asm__ volatile("dsb sy" ::: "memory");
    reg[Trigger] = 1;
    bool complete = false;
    for (unsigned i = 0; i < 400; ++i) {
        if (reg[Interrupt] & 1u) { complete = true; break; }
        IODelay(5);
    }
    if (!complete) {
        for (unsigned i = 0; i < 40; ++i) {
            IOSleep(1);
            if (reg[Interrupt] & 1u) { complete = true; break; }
        }
    }
    reg[TestControl] = 0;
    reg[FifoReset] = 1;
    IODelay(1);
    reg[FifoReset] = 0;
    reg[Length] = length;
    reg[Command] = command;
    if (needCmdBit) reg[Control] = control;
    __asm__ volatile("dsb sy" ::: "memory");
    if (diag) {
        diag->usedVblank = inVblank;
        diag->waitUs = waitUs;
        diag->lineBefore = lineBefore;
        diag->lineAfter = intf ? (intf[IntfLineCount] & 0xffffu) : 0u;
        diag->xferUs = ticksToUs(mach_absolute_time() - xferStart);
    }
    return complete ? kIOReturnSuccess : kIOReturnTimeout;
}
}
