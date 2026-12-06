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

// The command FIFO accepts the Qualcomm four-byte DMA header followed by
// the DCS payload, padded to a word. This path inherits the running video
// scanout. Leave its PLL, PHY, regulator and timing configuration alone.
static IOReturn setLevel(volatile uint32_t *reg, uint32_t level)
{
    enum : unsigned { Control = 0x04/4, Status = 0x08/4, Command = 0x3c/4,
        Length = 0x4c/4, Trigger = 0x90/4, Interrupt = 0x110/4,
        TestControl = 0x15c/4, Fifo = 0x17c/4, FifoReset = 0x1ec/4 };
    const uint32_t control = reg[Control];
    if ((control & 3u) != 3u || reg[TestControl] || (reg[Status] & 2u))
        return kIOReturnNotReady;
    const uint32_t command = reg[Command], length = reg[Length];
    const uint32_t dbv = dbvForLevel(level);
    // Bit 0 is DMA-done (W1C). Avoid acknowledging other pending events.
    const uint32_t statusBits = 0x51115501u;
    reg[Interrupt] = (reg[Interrupt] & ~statusBits) | 1u;
    reg[Control] = control | 4u;
    reg[TestControl] = 0x30006;
    reg[Fifo] = 0xc0390003; // last, long, VC0, three payload bytes
    reg[Fifo] = 0x51u | ((dbv >> 8) << 8) | ((dbv & 255u) << 16);
    reg[Command] = (command & ~0xd4000000u) | 0x14000000u;
    reg[Length] = 8;
    __asm__ volatile("dsb sy" ::: "memory");
    reg[Trigger] = 1;
    bool complete = false;
    for (unsigned i = 0; i < 50; ++i) {
        IOSleep(1);
        if (reg[Interrupt] & 1u) { complete = true; break; }
    }
    reg[TestControl] = 0;
    reg[FifoReset] = 1;
    IODelay(1);
    reg[FifoReset] = 0;
    reg[Length] = length;
    reg[Command] = command;
    reg[Control] = control;
    __asm__ volatile("dsb sy" ::: "memory");
    return complete ? kIOReturnSuccess : kIOReturnTimeout;
}
}
