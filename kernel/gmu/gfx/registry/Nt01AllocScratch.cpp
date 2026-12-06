#include "Nt01AllocRegistry.h"
#include "../Nt01Scratch.h"
namespace nt01alloc {
Lease verifiedScratchLease(nt01gfx::Scratch &scratch){
    return {&scratch,
        [](void *owner,const Request&r,Addresses &out){
            auto *s=static_cast<nt01gfx::Scratch*>(owner);
            nt01gfx::ScratchReply reply{};
            if(!s->reply({r.version,r.kind,r.firmwareHandle,r.bytes,r.align,r.flags},reply))return false;
            out={reply.gpuVa,reply.gmuVa,reply.hostHandle};return true;
        },
        nullptr, // current single-coldboot experiment has no authenticated warm-restart transition
        [](void *owner){return !static_cast<nt01gfx::Scratch*>(owner)->releaseAfterDomainDrain();}
    };
}
}
