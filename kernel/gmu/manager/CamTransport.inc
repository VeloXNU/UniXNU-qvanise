// Camera RPMh transactions share ACTIVE0 through Nt01RpmhController after GPU cold init completes.
namespace {
using namespace Nt01Vrm;
constexpr Reg kCamWait = static_cast<Reg>(0x20), kCamData = static_cast<Reg>(0x3c), kCamStatus = static_cast<Reg>(0x40);
constexpr uint32_t kCamWriteId = 0x10108;

class CamRailTransport final : public Nt01Rpmh::Transport {
public:
    ColdBus bus{};
    Nt01Vrm::State reader{};
    Nt01Rpmh::Ticket ticket{};
    uint32_t oldId{}, oldAddress{}, oldData{}, oldWait{};
    uint32_t address{}, value{}, response{}, raw{}, done{};
    bool writing{}, triggered{}, active{};
    bool ready() const override { return bus.base != nullptr; }
    unsigned activeMask() const override { return 1; }

    bool restore() {
        bool ok = set(bus, Control, 0);
        ok = set(bus, CmdEnable, 0) && ok;
        ok = set(bus, kCamWait, oldWait) && ok;
        ok = set(bus, kCamData, oldData) && ok;
        ok = set(bus, Address, oldAddress) && ok;
        return set(bus, MsgId, oldId) && ok;
    }

    Nt01Rpmh::Issued issue(unsigned slot, const Nt01Rpmh::Command *cmd, size_t count) override {
        using Nt01Rpmh::Issued;
        if (slot || count != 1 || !cmd || cmd->address != address || cmd->value != value ||
            writing != (cmd->operation == Nt01Rpmh::Operation::Write))
            return Issued::DefinitelyNotTriggered;
        if (!writing) {
            reader = {};
            switch (issueRead(bus, reader, address)) {
            case Result::Triggered: return Issued::Yes;
            case Result::Quarantined: return Issued::Indeterminate;
            default: return Issued::DefinitelyNotTriggered;
            }
        }
        if (bus.read(IrqEnable) != 1 || bus.read(IrqStatus) || bus.read(Status) != 1 ||
            bus.read(CmdEnable) || bus.read(Control))
            return Issued::DefinitelyNotTriggered;
        oldId = bus.read(MsgId);
        oldAddress = bus.read(Address);
        oldData = bus.read(kCamData);
        oldWait = bus.read(kCamWait);
        if (!set(bus, MsgId, kCamWriteId) || !set(bus, Address, address) ||
            !set(bus, kCamData, value) || !set(bus, kCamWait, oldWait | 1) ||
            !set(bus, CmdEnable, 1) || !set(bus, Control, Amc))
            return restore() ? Issued::DefinitelyNotTriggered : Issued::Indeterminate;
        triggered = true;
        bus.write(Control, Amc | Trigger);
        return Issued::Yes;
    }

    bool retirePending(unsigned slot) override {
        if (slot)
            return false;
        raw = bus.read(kCamStatus);
        if (!writing) {
            if (!retire(bus, reader))
                return false;
            response = reader.response;
            return true;
        }
        if (!triggered || !(bus.read(IrqStatus) & 1) || bus.read(Status) != 1 ||
            bus.read(CmdEnable) != 1 || bus.read(MsgId) != kCamWriteId ||
            bus.read(Address) != address || bus.read(kCamData) != value ||
            bus.read(kCamWait) != (oldWait | 1))
            return false;
        if (!set(bus, Control, bus.read(Control) & ~Trigger) || !restore())
            return false;
        bus.write(IrqClear, 1);
        return !(bus.read(IrqStatus) & 1);
    }

    void didComplete(const Nt01Rpmh::Completion &event) override {
        if (event.client == Nt01Rpmh::Client::Camera && event.ticket.slot == ticket.slot &&
            event.ticket.serial == ticket.serial)
            __atomic_store_n(&done, event.status == Nt01Rpmh::Status::Ok ? 1u : 2u, __ATOMIC_RELEASE);
    }
};

__attribute__((require_constant_initialization)) CamRailTransport camTransport{};
IOLock *camXferLock{};
IOLock *getCamXferLock() {
    IOLock *v = __atomic_load_n(&camXferLock, __ATOMIC_ACQUIRE);
    if (v) return v;
    IOLock *next = IOLockAlloc();
    if (!next) return nullptr;
    if (!__atomic_compare_exchange_n(&camXferLock, &v, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(next);
        return v;
    }
    return next;
}
}  // namespace

int Nt01RpmhController::camRpmhXfer(uint32_t addr, bool write, uint32_t &word) {
    if (!addr || (addr & 3u) || !lock) return -22;
    IOLock *xlock = getCamXferLock();
    if (!xlock) return -12;
    IOLockLock(xlock);

    auto &gpu = coldProbes[2];
    auto &cam = camTransport;
    Nt01Rpmh::Transport *prior = nullptr;
    bool borrowedParked = false;
    uint32_t submitted = 0, retired = 0;

    for (unsigned attempt = 0; attempt < 600 && !prior; ++attempt) {
        const bool gpuReady = native_adreno_fences(&submitted, &retired) && retired != 0;
        if (auto *gate = __atomic_load_n(&bridge.gate, __ATOMIC_ACQUIRE)) {
            IOLockLock(gate);
            IOLockLock(lock);
            const auto route = __atomic_load_n(&bridge.mode, __ATOMIC_ACQUIRE);
            auto *scope = __atomic_load_n(&scopeOwner, __ATOMIC_ACQUIRE);
            const bool exitStage = scope == this ? __atomic_load_n(&scopeFailedExit, __ATOMIC_ACQUIRE) : false;
            const unsigned scopePhase = scope == this ? __atomic_load_n(&scopeArbitration, __ATOMIC_ACQUIRE) : ScopeBusy;
            unsigned parked = ScopeParked;
            const bool reserve = scopePhase == ScopeParked &&
                __atomic_compare_exchange_n(&scopeArbitration, &parked, ScopeBorrowed,
                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            const bool idleGpu = !scope && transport == &gpu;
            if (!cam.active && available && opened && bridge.manager == this && bridge.attached &&
                route == Armed && (idleGpu || (!exitStage && reserve)) && gpuReady &&
                gpu.hw.retired && gpu.bus.base && !transactions.busyMask()) {
                cam.active = true;
                cam.bus.base = gpu.bus.base;
                prior = transport;
                borrowedParked = reserve;
                transport = &cam;
            } else if (reserve) {
                __atomic_store_n(&scopeArbitration, ScopeParked, __ATOMIC_RELEASE);
            }
            IOLockUnlock(lock);
            IOLockUnlock(gate);
        }
        if (!prior) IOSleep(50);
    }

    if (!prior) {
        IOLockUnlock(xlock);
        return -11;
    }

    int rc = -5;
    IOLockLock(bridge.gate);
    IOLockLock(lock);
    auto status = Nt01Rpmh::Status::NotReady;
    if (available && transport == &cam && !transactions.busyMask() &&
        __atomic_load_n(&bridge.mode, __ATOMIC_ACQUIRE) == Armed) {
        cam.reader = {};
        cam.address = addr;
        cam.writing = write;
        cam.value = write ? word : 0;
        cam.response = 0;
        cam.raw = 0;
        cam.triggered = false;
        __atomic_store_n(&cam.done, 0, __ATOMIC_RELEASE);
        Nt01Rpmh::Command cmd{addr, cam.value, write ? Nt01Rpmh::Operation::Write : Nt01Rpmh::Operation::Read};
        status = transactions.submit(&cam, Nt01Rpmh::Client::Camera, &cmd, 1, cam.ticket);
    }
    IOLockUnlock(lock);
    IOLockUnlock(bridge.gate);

    if (status == Nt01Rpmh::Status::Ok) {
        for (unsigned elapsed = 0; elapsed < 250 && !__atomic_load_n(&cam.done, __ATOMIC_ACQUIRE); ++elapsed)
            IOSleep(1);
        const uint32_t d = __atomic_load_n(&cam.done, __ATOMIC_ACQUIRE);
        if (d != 1) {
            timeout(cam.ticket);
            rc = d == 0 ? -60 : -5;
        } else {
            if (!write) word = cam.response;
            rc = (cam.raw & 0x10100u) == 0x10100u ? 0 : -5;
        }
    }

    IOLockLock(bridge.gate);
    IOLockLock(lock);
    if (transport == &cam && !transactions.busyMask() &&
        __atomic_load_n(&bridge.mode, __ATOMIC_ACQUIRE) == Armed) {
        transport = prior;
        if (borrowedParked)
            __atomic_store_n(&scopeArbitration, ScopeParked, __ATOMIC_RELEASE);
    } else if (rc == 0) {
        rc = -16;
    }
    cam.active = false;
    IOLockUnlock(lock);
    IOLockUnlock(bridge.gate);
    IOLockUnlock(xlock);
    return rc;
}

extern "C" int nt01_cam_rpmh_xfer(uint32_t addr, bool write, uint32_t *val) {
    if (!val) return -22;
    auto *mgr = copyCurrentService<Nt01RpmhController>("/arm-io/nt01-rsc-drv2");
    if (!mgr) return -11;
    uint32_t word = *val;
    const int rc = mgr->camRpmhXfer(addr, write, word);
    mgr->release();
    if (!write && rc == 0) *val = word;
    return rc;
}
