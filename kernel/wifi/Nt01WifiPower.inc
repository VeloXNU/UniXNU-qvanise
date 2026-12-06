#include "Nt01WifiRails.h"
extern "C" bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);

namespace {
using namespace Nt01Vrm;
constexpr Reg wifiWait = static_cast<Reg>(0x20), wifiData = static_cast<Reg>(0x3c);
constexpr Reg wifiStatus = static_cast<Reg>(0x40);
constexpr uint32_t wifiWriteId = 0x10108;

class WifiRailTransport final : public Nt01Rpmh::Transport {
public:
    ColdBus bus{};
    Nt01Vrm::State reader{};
    Nt01Rpmh::Ticket ticket{};
    uint32_t oldId{}, oldAddress{}, oldData{}, oldWait{};
    uint32_t address{}, value{}, response{}, raw{}, done{};
    bool writing{}, triggered{};
    bool ready() const override { return bus.base != nullptr; }
    unsigned activeMask() const override { return 1; }

    bool restore() {
        bool ok = set(bus, Control, 0);
        ok = set(bus, CmdEnable, 0) && ok;
        ok = set(bus, wifiWait, oldWait) && ok;
        ok = set(bus, wifiData, oldData) && ok;
        ok = set(bus, Address, oldAddress) && ok;
        return set(bus, MsgId, oldId) && ok;
    }

    Nt01Rpmh::Issued issue(unsigned slot, const Nt01Rpmh::Command *cmd, size_t count) override {
        using Nt01Rpmh::Issued;
        if (slot || count != 1 || !cmd || cmd->address != address || cmd->value != value ||
            writing != (cmd->operation == Nt01Rpmh::Operation::Write))
            return Issued::DefinitelyNotTriggered;
        if (!writing) {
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
        oldData = bus.read(wifiData);
        oldWait = bus.read(wifiWait);
        if (!set(bus, MsgId, wifiWriteId) || !set(bus, Address, address) ||
            !set(bus, wifiData, value) || !set(bus, wifiWait, oldWait | 1) ||
            !set(bus, CmdEnable, 1) || !set(bus, Control, Amc))
            return restore() ? Issued::DefinitelyNotTriggered : Issued::Indeterminate;
        triggered = true;
        bus.write(Control, Amc | Trigger);
        return Issued::Yes;
    }

    bool retirePending(unsigned slot) override {
        if (slot)
            return false;
        raw = bus.read(wifiStatus);
        if (!writing) {
            if (!retire(bus, reader))
                return false;
            response = reader.response;
            return true;
        }
        if (!triggered || !(bus.read(IrqStatus) & 1) || bus.read(Status) != 1 ||
            bus.read(CmdEnable) != 1 || bus.read(MsgId) != wifiWriteId ||
            bus.read(Address) != address || bus.read(wifiData) != value ||
            bus.read(wifiWait) != (oldWait | 1))
            return false;
        if (!set(bus, Control, bus.read(Control) & ~Trigger) || !restore())
            return false;
        bus.write(IrqClear, 1);
        return !(bus.read(IrqStatus) & 1);
    }

    void didComplete(const Nt01Rpmh::Completion &event) override {
        if (event.client == Nt01Rpmh::Client::Wifi && event.ticket.slot == ticket.slot &&
            event.ticket.serial == ticket.serial)
            __atomic_store_n(&done, event.status == Nt01Rpmh::Status::Ok ? 1u : 2u, __ATOMIC_RELEASE);
    }
};

__attribute__((require_constant_initialization)) WifiRailTransport wifiTransport{};
bool wifiRailOnce{};
}

int Nt01RpmhController::qualifyWifiRails(const uint32_t *bases, int (*checkPins)()) {
    if (!Nt01Wifi::validAddresses(bases) || !lock)
        return 1;
    auto &gpu = coldProbes[2];
    auto &wifi = wifiTransport;
    // A failed GPU lease can leave its transport registered after the
    // worker has returned. Borrow only a fully retired slot, while keeping
    // the GPU scope and all of its regulator votes intact.
    Nt01Rpmh::Transport *prior = nullptr;
    unsigned route = 0, ddr = 0, owner = 0, previous = 0, busy = 0, bcm = 0;
    unsigned exitStage = 0, bcmError = 0, lastRaw = 0, scopePhase = 0;
    bool borrowedParked = false;
    uint32_t submitted = 0, retired = 0;
    for (unsigned attempt = 0; attempt < 300 && !prior; ++attempt) {
        const bool gpuReady = native_adreno_fences(&submitted, &retired) && retired != 0;
        if (auto *gate = __atomic_load_n(&bridge.gate, __ATOMIC_ACQUIRE)) {
            IOLockLock(gate);
            IOLockLock(lock);
            route = __atomic_load_n(&bridge.mode, __ATOMIC_ACQUIRE);
            auto *scope = __atomic_load_n(&scopeOwner, __ATOMIC_ACQUIRE);
            owner = scope != nullptr;
            exitStage = scope == this ? __atomic_load_n(&scopeFailedExit, __ATOMIC_ACQUIRE) : 0;
            scopePhase = scope == this ? __atomic_load_n(&scopeArbitration, __ATOMIC_ACQUIRE) : ScopeBusy;
            unsigned parked = ScopeParked;
            const bool reserve = scopePhase == ScopeParked &&
                __atomic_compare_exchange_n(&scopeArbitration, &parked, ScopeBorrowed,
                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            // After reserving a parked scope, leave cannot add another BCM
            // operation until this attempt gives the transport back.
            const bool stationary = exitStage || reserve;
            ddr = stationary ? diag[1] : owner ? 0xff : 0;
            bcm = stationary ? diag[2] : 0;
            bcmError = stationary ? diag[14] : 0;
            const auto *last = stationary && opCount && opCount <= sizeof(ops) / sizeof(ops[0])
                ? &ops[opCount - 1] : nullptr;
            lastRaw = last ? last->rawStatus : 0;
            const bool settled = last && transport == last && last->bus.base == gpu.bus.base &&
                (last->writing ? last->write.retired : last->read.consumed) &&
                __atomic_load_n(&last->done, __ATOMIC_ACQUIRE) == 1 &&
                (lastRaw & 0x10100) == 0x10100;
            const bool idleGpu = !owner && transport == &gpu;
            previous = transport == &gpu ? 2 : transport == &coldProbes[0] ? 1 : transport ? 3 : 0;
            busy = transactions.busyMask();
            if (!wifiRailOnce && available && opened && bridge.manager == this && bridge.attached &&
                route == Armed && (idleGpu || settled) && gpuReady && gpu.hw.retired && gpu.bus.base && !busy) {
                wifiRailOnce = true;
                wifi.bus.base = gpu.bus.base;
                prior = transport;
                borrowedParked = reserve;
                transport = &wifi;
            } else if (reserve) {
                __atomic_store_n(&scopeArbitration, ScopeParked, __ATOMIC_RELEASE);
            }
            IOLockUnlock(lock);
            IOLockUnlock(gate);
        }
        if (!prior)
            IOSleep(100);
    }
    if (!prior) {
        kprintf("NT01_WIFI_POWER no_lease route=%u ddr=%u owner=%u previous=%u busy=%u bcm=%x exit=%u err=%u raw=%x phase=%u gpu=%u/%u\n",
                route, ddr, owner, previous, busy, bcm, exitStage, bcmError, lastRaw, scopePhase, submitted, retired);
        return 2;
    }

    auto transfer = [&](uint32_t addr, bool write, uint32_t &word) {
        IOLockLock(bridge.gate);
        IOLockLock(lock);
        auto status = Nt01Rpmh::Status::NotReady;
        if (available && transport == &wifi && !transactions.busyMask() &&
            __atomic_load_n(&bridge.mode, __ATOMIC_ACQUIRE) == Armed) {
            wifi.reader = {};
            wifi.address = addr;
            wifi.writing = write;
            wifi.value = write ? word : 0;
            wifi.raw = 0;
            wifi.triggered = false;
            __atomic_store_n(&wifi.done, 0, __ATOMIC_RELEASE);
            Nt01Rpmh::Command cmd{addr, wifi.value, write ? Nt01Rpmh::Operation::Write : Nt01Rpmh::Operation::Read};
            status = transactions.submit(&wifi, Nt01Rpmh::Client::Wifi, &cmd, 1, wifi.ticket);
        }
        IOLockUnlock(lock);
        IOLockUnlock(bridge.gate);
        if (status != Nt01Rpmh::Status::Ok)
            return false;
        for (unsigned elapsed = 0; elapsed < 250 && !__atomic_load_n(&wifi.done, __ATOMIC_ACQUIRE); ++elapsed)
            IOSleep(1);
        if (__atomic_load_n(&wifi.done, __ATOMIC_ACQUIRE) != 1) {
            timeout(wifi.ticket);
            return false;
        }
        if (!write)
            word = wifi.response;
        return (wifi.raw & 0x10100) == 0x10100;
    };

    using namespace Nt01Wifi;
    uint32_t snapshot[railCount][registerCount]{};
    bool readable = true;
    for (unsigned rail = 0; rail < railCount && readable; ++rail) {
        for (unsigned reg = 0; reg < registerCount && readable; ++reg) {
            uint32_t response = 0;
            readable = transfer(bases[rail] + 4 * reg, false, response);
            snapshot[rail][reg] = votePayload(response);
        }
        kprintf("NT01_WIFI_RAIL %s addr=%05x mv=%x en=%x mode=%x ok=%u\n",
                rails[rail].name, bases[rail], snapshot[rail][Voltage],
                snapshot[rail][Enable], snapshot[rail][Mode], readable);
    }

    Vote votes[railCount * registerCount]{};
    unsigned count = 0, applied = 0;
    int result = !readable ? 3 : !makeVotes(bases, snapshot, votes, count) ? 4 : 0;
    auto apply = [&](const Vote &vote, bool rollback) {
        const uint32_t wanted = rollback ? vote.oldValue : vote.newValue;
        uint32_t writeWord = wanted, readback = UINT32_MAX;
        const bool sent = transfer(vote.address, true, writeWord);
        const uint32_t writeStatus = wifi.raw;
        const bool read = transfer(vote.address, false, readback);
        if (!sent || !read || votePayload(readback) != wanted) {
            kprintf("NT01_WIFI_VOTE addr=%05x restore=%u sent=%u read=%u want=%08x got=%08x wr=%08x rd=%08x\n",
                    vote.address, rollback, sent, read, wanted, readback, writeStatus, wifi.raw);
            return false;
        }
        return true;
    };
    while (!result && applied < count)
        if (!apply(votes[applied++], false))
            result = 5;

    if (!result) {
        IOSleep(60);
        if (checkPins)
            result = checkPins();
    }
    const int forwardResult = result;
    if (result != powerRestoreUncertain && result != powerRuntimeOwned) {
        while (applied)
            if (!apply(votes[--applied], true))
                result = 6;
    }

    IOLockLock(bridge.gate);
    IOLockLock(lock);
    if (transport == &wifi && !transactions.busyMask() &&
        __atomic_load_n(&bridge.mode, __ATOMIC_ACQUIRE) == Armed) {
        transport = prior;
        if (borrowedParked)
            __atomic_store_n(&scopeArbitration, ScopeParked, __ATOMIC_RELEASE);
    } else if (!result || result == powerRuntimeOwned) {
        result = 7;
    }
    IOLockUnlock(lock);
    IOLockUnlock(bridge.gate);
    kprintf("NT01_WIFI_POWER result=%d forward=%d votes=%u raw=%08x addr=%05x\n",
            result, forwardResult, count, wifi.raw, wifi.address);
    return result;
}

extern "C" int nt01_wifi_qualify_rails(int (*checkPins)()) {
    Nt01RpmhController *controller = nullptr;
    for (unsigned attempt = 0; attempt < 150 && !controller; ++attempt) {
        if (__atomic_load_n(&wifiRailBasesReady, __ATOMIC_ACQUIRE))
            controller = copyCurrentService<Nt01RpmhController>("/arm-io/nt01-rsc-drv2");
        if (!controller)
            IOSleep(100);
    }
    if (!controller)
        return __atomic_load_n(&wifiRailBasesReady, __ATOMIC_ACQUIRE) ? 8 : 9;
    const int result = controller->qualifyWifiRails(wifiRailBases, checkPins);
    controller->release();
    return result;
}
