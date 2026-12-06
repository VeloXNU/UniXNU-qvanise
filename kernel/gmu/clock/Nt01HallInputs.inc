// Qvanise exposes these two AH1898 inputs outside the SSC, on AP TLMM.
// Only sample already configured GPIO inputs. The boot configuration owns
// their mux, pad bias, direction and sensor rail.

namespace Nt01HallInputs {
static const char hallLog[] __attribute__((section("__DATA_CONST,__const"))) =
    "NT01_HALL %u %d\n";
static const char coverLog[] __attribute__((section("__DATA_CONST,__const"))) =
    "NT01_COVER closed=%d gpio65=%d gpio68=%d\n";
static int coverClosed=-1;
extern "C" int nt01_cover_closed() { return __atomic_load_n(&coverClosed,__ATOMIC_ACQUIRE); }
struct Input {
    uint32_t gpio;
    const char *name;
    vm_offset_t page;
    IOService *service;
    int previous;
};
static Input inputs[] = {
    {65, "NT01Hall1", 0, nullptr, -1},
    {68, "NT01Hall2", 0, nullptr, -1}
};

static void sample(void *, wait_result_t)
{
    int candidate=-1,published=-1;
    unsigned consecutive=0;
    for (;;) {
        for (auto &input : inputs) {
            if (!input.service) continue;
            auto *reg = reinterpret_cast<volatile uint32_t *>(input.page);
            // TLMM GPIO function is zero and bit 9 enables the output driver.
            const bool valid = (reg[0] & ((15u << 2) | (1u << 9))) == 0;
            const int level = valid ? int(reg[1] & 1u) : -1;
            if (input.previous == level) continue;
            input.previous = level;
            input.service->setProperty("Valid", valid);
            if (valid) input.service->setProperty("Raw", static_cast<unsigned long long>(level), 32);
            else input.service->removeProperty("Raw");
            IOLog(hallLog, input.gpio, level);
        }
        // The stock dual-Hall policy holds the last state when the lines
        // disagree. Qualify initial power-up and require two later samples.
        int level=inputs[0].previous;
        if (level<0 || level!=inputs[1].previous) {candidate=-1;consecutive=0;}
        else {
            if (level!=candidate) {candidate=level;consecutive=0;}
            if (consecutive<10) ++consecutive;
            if (candidate!=published && consecutive>=(published<0?10u:2u)) {
                published=candidate;
                __atomic_store_n(&coverClosed,published==0,__ATOMIC_RELEASE);
                inputs[0].service->setProperty("CoverClosed",published==0);
                IOLog(coverLog,published==0,level,level);
            }
        }
        IOSleep(100);
    }
}

static void start(IOService *provider)
{
    if (!nt01SensorOption("hall-input")) return;
    unsigned attached = 0;
    for (auto &input : inputs) {
        input.page = ml_io_map_unmappable(0xf100000u + input.gpio * 0x1000u, 0x1000u, 0x7u);
        if (!input.page) continue;
        input.service = new IOService;
        if (!input.service || !input.service->init() || !input.service->attach(provider)) {
            OSSafeReleaseNULL(input.service);
            ml_io_unmap(input.page, 0x1000u);
            input.page = 0;
            continue;
        }
        input.service->setName(input.name);
        input.service->setProperty("GPIO", static_cast<unsigned long long>(input.gpio), 32);
        input.service->setProperty("Valid", false);
        input.service->registerService();
        ++attached;
    }
    if (attached) {
        thread_t worker = nullptr;
        if (kernel_thread_start(sample, nullptr, &worker) == KERN_SUCCESS)
            thread_deallocate(worker);
    }
}
}
