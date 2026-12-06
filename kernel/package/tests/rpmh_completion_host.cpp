// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../../gmu/manager/Nt01RpmhCompletion.h"
#include <cassert>

using namespace Nt01Rpmh;

class TestTransport final : public Transport {
public:
    explicit TestTransport(unsigned slot) : slot_(slot) {}
    bool ready() const override { return true; }
    unsigned activeMask() const override { return 1U << slot_; }
    Issued issue(unsigned slot, const Command *, size_t) override {
        assert(slot == slot_);
        return Issued::Yes;
    }
    bool retirePending(unsigned slot) override {
        assert(slot == slot_);
        return canRetire;
    }
    void didComplete(const Completion &event) override {
        assert(event.ticket.slot == slot_);
        ++notifications;
        status = event.status;
    }
    bool canRetire = true;
    unsigned notifications = 0;
    Status status = Status::NotFound;
private:
    unsigned slot_;
};

int main() {
    Transactions queue;
    TestTransport gpu(0), adsp(1);
    Command gpuRail{4, 1}, adspRail{8, 2};
    Ticket gpuTicket{}, adspTicket{};
    assert(queue.submit(&gpu, Client::Gpu, &gpuRail, 1, gpuTicket) == Status::Ok);
    assert(queue.submit(&adsp, Client::Adsp, &gpuRail, 1, adspTicket) == Status::Busy);
    assert(queue.submit(&adsp, Client::Adsp, &adspRail, 1, adspTicket) == Status::Ok);
    assert(queue.timeout(adspTicket) == Status::TimedOut);
    adsp.canRetire = false;
    auto first = serviceStatus(7, queue);
    assert(first.unowned == 4 && first.unretired == 2 && first.eventsCount == 1);
    assert(first.events[0].owner == &gpu && queue.ownerForIRQ(1) == &adsp);
    adsp.canRetire = true;
    auto late = serviceStatus(2, queue);
    assert(late.eventsCount == 1 && late.late == 1 && late.events[0].owner == &adsp);
    first.events[0].owner->didComplete(first.events[0].event);
    late.events[0].owner->didComplete(late.events[0].event);
    assert(gpu.notifications == 1 && gpu.status == Status::Ok);
    assert(adsp.notifications == 1 && adsp.status == Status::Late);
    assert(!queue.busyMask() && serviceStatus(3, queue).unowned == 3);
}
