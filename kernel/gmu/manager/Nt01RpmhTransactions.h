// All operations run on the owning controller's serialized work loop.
// Only a backend holding the firmware handoff may implement issue/collect.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace Nt01Rpmh {
constexpr unsigned kActive=3, kCommands=16;
enum class Client : uint8_t { Wifi, Adsp, Usb, Audio, Video, Keyboard, Display, Gpu, Camera, Count };
enum class Status : uint8_t {
    Ok, NotReady, Invalid, Busy, NotFound, AlreadyDone, Uncertain, Late, TimedOut
};
enum class Phase : uint8_t { Free, Submitted, Quarantined };
enum class Issued : uint8_t { Yes, DefinitelyNotTriggered, Indeterminate };
enum class Operation : uint8_t { Write, Read };
struct Command { uint32_t address, value; Operation operation=Operation::Write; };
struct Ticket { uint64_t serial; unsigned slot; };
struct Completion { Ticket ticket; Client client; Status status; };
// A transport must outlive its outstanding tickets and deferred callbacks. issue() is bounded, nonblocking; DefinitelyNotTriggered
// also guarantees any partially staged command has been rolled back. IRQ retirement
// consumes observed hardware status and drains the old completion before slot reuse.
class Transport {
public:
    virtual bool ready() const=0;
    virtual unsigned activeMask() const=0;
    virtual Issued issue(unsigned,const Command *,size_t)=0;
    virtual bool retirePending(unsigned)=0;
    virtual void didComplete(const Completion &)=0;
};
struct Saved {
    Transport *owner;
    uint64_t serial;
    Client client;
    Phase phase;
    uint8_t count;
    uint32_t addresses[kCommands];
};

class Transactions {
    Saved pending[kActive]{};
    uint64_t sequence{};
public:
    unsigned busyMask() const {
        unsigned bits=0;
        for (unsigned i=0;i<kActive;++i) if (pending[i].phase!=Phase::Free) bits|=1U<<i;
        return bits;
    }
    // Caller must hold the same serialization for issue and for collecting IRQ completions.
    Status submit(Transport *backend, Client client, const Command *cmd, size_t count, Ticket &out) {
        out={};
        if (!cmd || count==0 || count>kCommands || client>=Client::Count) return Status::Invalid;
        for (size_t i=0;i<count;++i) if (!cmd[i].address || (cmd[i].address&3U)) return Status::Invalid;
        if (!backend || !backend->ready()) return Status::NotReady;
        const unsigned owned=backend->activeMask()&((1U<<kActive)-1);
        unsigned selected=kActive;
        for (unsigned i=0;i<kActive;++i) {
            const auto &old=pending[i];
            if (old.phase==Phase::Free) {
                if (selected==kActive && (owned&(1U<<i))) selected=i;
                continue;
            }
            for (unsigned a=0;a<old.count;++a)
                for (size_t b=0;b<count;++b)
                    if (old.addresses[a]==cmd[b].address) return Status::Busy;
        }
        if (selected==kActive || sequence==UINT64_MAX) return Status::Busy;
        auto &s=pending[selected];
        s.owner=backend;
        s.serial=++sequence; s.client=client; s.phase=Phase::Submitted; s.count=static_cast<uint8_t>(count);
        for (size_t i=0;i<count;++i) s.addresses[i]=cmd[i].address;
        Ticket ticket{s.serial,selected};
        const auto issued=backend->issue(selected,cmd,count);
        if (issued==Issued::DefinitelyNotTriggered) {s={};return Status::NotReady;}
        out=ticket;
        if (issued==Issued::Indeterminate) {s.phase=Phase::Quarantined;return Status::Uncertain;}
        return Status::Ok;
    }
    Status timeout(Ticket t) {
        if (t.slot>=kActive || !t.serial) return Status::Invalid;
        auto &s=pending[t.slot];
        if (s.serial!=t.serial || s.phase==Phase::Free) return Status::NotFound;
        if (s.phase==Phase::Quarantined) return Status::AlreadyDone;
        s.phase=Phase::Quarantined;return Status::TimedOut;
    }
    // Snapshot software tickets BEFORE ack; backend must verify+retire the hardware
    // event before complete. A bare/stale hardware slot number is never a ticket.
    bool ticketForIRQ(unsigned slot, Ticket &out) const {
        if (slot>=kActive || pending[slot].phase==Phase::Free) return false;
        out={pending[slot].serial,slot};return true;
    }
    Transport *ownerForIRQ(unsigned slot) const {
        return slot<kActive && pending[slot].phase!=Phase::Free ? pending[slot].owner : nullptr;
    }
    Status completeAfterRetire(Ticket t, Completion &event) {
        if (t.slot>=kActive || !t.serial) return Status::Invalid;
        auto &s=pending[t.slot];
        if (s.serial!=t.serial || s.phase==Phase::Free) return Status::NotFound;
        const auto status=s.phase==Phase::Quarantined?Status::Late:Status::Ok;
        event={t,s.client,status}; s={}; return status;
    }
    // Call ONLY after the original physical transaction is conclusively drained
    // and its old IRQ is no longer pending. A timeout alone never satisfies it.
    Status rollbackDrained(Ticket t, bool quiescedAndAcked) {
        if (!quiescedAndAcked) return Status::NotReady;
        if (t.slot>=kActive || !t.serial) return Status::Invalid;
        auto &s=pending[t.slot];
        if (s.serial!=t.serial || s.phase!=Phase::Quarantined) return Status::NotFound;
        s={};return Status::Ok;
    }
};
}
