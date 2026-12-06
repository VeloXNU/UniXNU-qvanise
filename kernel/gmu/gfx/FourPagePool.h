#pragma once
#include "Nt01Scratch.h"
namespace nt01gfx {
enum class PoolResult {ready,unavailable,unsupported,changed,exhausted,quarantined};
class FourPagePool {
public:
    // Caller has already cold-mapped all pages and verified the two leaves for each.
    // Transfers lifetime management only on success. Keep backing objects at stable addresses.
    PoolResult take(Scratch*,Scratch*,Scratch*,Scratch*);
    PoolResult respond(const ScratchRequest&,ScratchReply&);
    PoolResult releaseAfterDomainDrain();
    FourPagePool()=default;
    FourPagePool(const FourPagePool&)=delete;
    FourPagePool& operator=(const FourPagePool&)=delete;
private:
    struct Slot { Scratch *page=nullptr;bool claimed=false;ScratchRequest request{}; };
    Slot slots_[4]{};unsigned count_=0;bool quarantined_=false;
};
}
