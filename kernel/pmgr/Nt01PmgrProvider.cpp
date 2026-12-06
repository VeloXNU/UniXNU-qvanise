#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include "QcomScm.h"

struct processor;
extern "C" int cpu_number(void);
extern "C" struct processor *cpu_to_processor(int cpu) __attribute__((weak_import));
extern "C" struct processor *thread_bind(struct processor *processor) __attribute__((weak_import));
extern "C" void suspend_cluster_powerdown(void) __attribute__((weak_import));
extern "C" void resume_cluster_powerdown(void) __attribute__((weak_import));

class Nt01PmgrProvider : public IOService {
    OSDeclareDefaultStructors(Nt01PmgrProvider)
public:
    IOService *probe(IOService *node, SInt32 *score) override;
    bool start(IOService *node) override;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait,
                                  void *a, void *b, void *c, void *d) override;
private:
    void publishPmgrNub();
    static bool s_nubPublished;
};
OSDefineMetaClassAndStructors(Nt01PmgrProvider, IOService)
bool Nt01PmgrProvider::s_nubPublished = false;

IOService *Nt01PmgrProvider::probe(IOService *node, SInt32 *score)
{
    if (!OSDynamicCast(IOPlatformDevice, node) || strcmp(node->getName(), "nt01-pmgr"))
        return nullptr;
    auto compatible = OSDynamicCast(OSData, node->getProperty("compatible"));
    constexpr char expected[] = "nubia,qvanise-pmgr";
    if (!compatible || compatible->getLength() != sizeof(expected) ||
        memcmp(compatible->getBytesNoCopy(), expected, sizeof(expected)))
        return nullptr;
    IOLog("Nt01PmgrProvider: matched nt01-pmgr\n");
    return IOService::probe(node, score);
}

bool Nt01PmgrProvider::start(IOService *node)
{
    if (getProvider() != node || !IOService::start(node))
        return false;
    IOLog("Nt01PmgrProvider: started on %s\n", node->getName());
    publishPmgrNub();
    registerService();
    return true;
}

/*
 * Publish a genuine ApplePMGRNub so AMFI's waitForMatchingServiceWithToken
 * returns a real service object instead of timing out into "AMFI: No PMGR?".
 *
 * AMFI contract (audit-amfi-pmgr-contract.py, unchanged binary):
 *   - matches by IOProviderClass == "ApplePMGRNub";
 *   - calls imported ApplePMGR::readAon/writeAon, which dispatch through the
 *     provider pointer stored at nub+0x88;
 *   - with a NULL provider: read returns 0xffffffff, write is a no-op;
 *   - then computes (read | 0x4) and writes it back. The all-ones read result
 *     is exactly what the physical-platform branch accepts.
 *
 * The prelinked com.apple.driver.ApplePMGR already supplies readAon/writeAon
 * (rebound correctly during relink), so this only has to allocate + publish
 * the nub. The base ApplePMGR readAon is a constant 0xffffffff and writeAon
 * returns immediately, so no Apple PMGR hardware is required.
 */
void Nt01PmgrProvider::publishPmgrNub()
{
    if (s_nubPublished) {
        IOLog("Nt01PmgrProvider: ApplePMGRNub already published\n");
        return;
    }
    s_nubPublished = true;

    IOService *nub = OSDynamicCast(IOService, OSMetaClass::allocClassWithName("ApplePMGRNub"));
    if (!nub) {
        IOLog("Nt01PmgrProvider: ApplePMGRNub metaclass unavailable (alloc=NULL)\n");
        return;
    }
    if (!nub->init()) {
        IOLog("Nt01PmgrProvider: ApplePMGRNub init failed\n");
        nub->release();
        return;
    }
    IOService *parent = IOService::getPlatform();
    if (!parent)
        parent = this;
    if (!nub->attach(parent)) {
        IOLog("Nt01PmgrProvider: ApplePMGRNub attach failed\n");
        nub->release();
        return;
    }
    /* Null the provider back-pointer: readAon -> 0xffffffff, writeAon -> no-op. */
    *(uintptr_t *)((char *)nub + 0x88) = 0;
    nub->registerService(kIOServiceSynchronous);
    IOLog("Nt01PmgrProvider: published ApplePMGRNub (%p)\n", nub);
}

IOReturn Nt01PmgrProvider::callPlatformFunction(const OSSymbol *name, bool wait,
                                                void *a, void *b, void *c, void *d)
{
    IOReturn result = IOService::callPlatformFunction(name, wait, a, b, c, d);
    IOLog("Nt01PmgrProvider: platform call %s returned 0x%x\n",
          name ? name->getCStringNoCopy() : "(null)", static_cast<unsigned>(result));
    return result;
}

static volatile uint32_t g_nt01_scm_ticket_next = 0;
static volatile uint32_t g_nt01_scm_ticket_owner = 0;

extern "C" void nt01_scm_lock(void)
{
    const uint32_t my = __atomic_fetch_add(&g_nt01_scm_ticket_next, 1u, __ATOMIC_ACQUIRE);
    while (__atomic_load_n(&g_nt01_scm_ticket_owner, __ATOMIC_ACQUIRE) != my)
        IODelay(50);
}

extern "C" void nt01_scm_unlock(void)
{
    __atomic_fetch_add(&g_nt01_scm_ticket_owner, 1u, __ATOMIC_RELEASE);
}

namespace {
struct ScmExecGuard {
    bool cluster_suspended = false;
    bool bound = false;
    struct processor *prev_bind = nullptr;

    ScmExecGuard()
    {
        nt01_scm_lock();
        if (suspend_cluster_powerdown) {
            suspend_cluster_powerdown();
            cluster_suspended = true;
        }
        if (cpu_to_processor && thread_bind) {
            struct processor *cpu0 = cpu_to_processor(0);
            if (cpu0) {
                prev_bind = thread_bind(cpu0);
                bound = true;
                for (unsigned t = 0; t < 5 && cpu_number() != 0; ++t)
                    IOSleep(1);
            }
        }
    }

    ~ScmExecGuard()
    {
        if (bound && thread_bind)
            thread_bind(prev_bind);
        if (cluster_suspended && resume_cluster_powerdown)
            resume_cluster_powerdown();
        nt01_scm_unlock();
    }
};

static void nt01_kernel_smc(void *, QcomScmRegs *regs)
{
    register uint64_t x0 __asm__("x0") = regs->x0;
    register uint64_t x1 __asm__("x1") = regs->x1;
    register uint64_t x2 __asm__("x2") = regs->x2;
    register uint64_t x3 __asm__("x3") = regs->x3;
    register uint64_t x4 __asm__("x4") = regs->x4;
    register uint64_t x5 __asm__("x5") = regs->x5;
    register uint64_t x6 __asm__("x6") = regs->x6;
    register uint64_t x7 __asm__("x7") = regs->x7;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
    regs->x0 = x0;
    regs->x1 = x1;
    regs->x2 = x2;
    regs->x3 = x3;
    regs->x4 = x4;
    regs->x5 = x5;
    regs->x6 = x6;
    regs->x7 = x7;
}

static void nt01_kernel_sleep_ms(void *, uint32_t ms)
{
    IOSleep(ms ? ms : 1u);
}
}  // namespace

extern "C" void nt01_scm_call(uint64_t fn, uint64_t arginfo,
                              uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                              uint32_t max_busy, uint32_t busy_sleep_ms,
                              QcomScmCallResult *out)
{
    QcomScmCallResult total = {};
    total.x0 = -1;
    const uint64_t began = mach_absolute_time();
    const uint32_t busy_limit = max_busy ? max_busy : 1u;
    int32_t first_cpu = -1;

    for (uint32_t busy = 0; busy < busy_limit; ++busy) {
        QcomScmCallResult attempt = {};
        {
            ScmExecGuard guard;
            attempt.cpu_start = static_cast<int32_t>(cpu_number());
            if (first_cpu < 0)
                first_cpu = attempt.cpu_start;
            qcom_scm_execute_smc(fn, arginfo, a0, a1, a2, a3,
                                 1u, 0u, nt01_kernel_smc, nt01_kernel_sleep_ms, nullptr, &attempt);
            attempt.cpu_end = static_cast<int32_t>(cpu_number());
        }
        total.resumes += attempt.resumes;
        total.waitq_sleeps += attempt.waitq_sleeps;
        total.waitq_polls += attempt.waitq_polls;
        total.x0 = attempt.x0;
        total.x1 = attempt.x1;
        total.x2 = attempt.x2;
        total.x3 = attempt.x3;
        total.x6 = attempt.x6;
        total.cpu_start = first_cpu;
        total.cpu_end = attempt.cpu_end;

        if ((attempt.x0 != QCOM_SCM_V2_EBUSY && attempt.x0 != QCOM_SCM_V2_EBUSY_ALT) ||
            (busy + 1u >= busy_limit)) {
            total.busy_retries = busy;
            break;
        }
        IOSleep(busy_sleep_ms ? busy_sleep_ms : 1u);
    }

    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    total.elapsed_ms = static_cast<uint32_t>(ns / 1000000ULL);
    if (out)
        *out = total;

    if (total.x0 != 0) {
        IOLog("NT01_SCM_FAIL fn=0x%llx x0=%lld x1=0x%llx x2=0x%llx x6=0x%llx res=%u wq=%u/%u busy=%u cpu=%d->%d ms=%u\n",
              static_cast<unsigned long long>(fn),
              static_cast<long long>(total.x0),
              static_cast<unsigned long long>(total.x1),
              static_cast<unsigned long long>(total.x2),
              static_cast<unsigned long long>(total.x6),
              total.resumes, total.waitq_sleeps, total.waitq_polls, total.busy_retries,
              total.cpu_start, total.cpu_end, total.elapsed_ms);
    } else if (total.waitq_sleeps > 0) {
        IOLog("NT01_SCM_WAITQ_OK fn=0x%llx res=%u wq=%u/%u busy=%u cpu=%d->%d ms=%u\n",
              static_cast<unsigned long long>(fn),
              total.resumes, total.waitq_sleeps, total.waitq_polls, total.busy_retries,
              total.cpu_start, total.cpu_end, total.elapsed_ms);
    }
}
