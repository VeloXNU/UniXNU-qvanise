#pragma once
#include <stddef.h>
#include <stdint.h>
namespace nt01alloc {
struct Request { uint32_t version,kind,firmwareHandle,bytes,align,flags; };
struct Addresses {uint64_t gpu;uint32_t gmu,hostHandle;};
enum class Status { ready, unseen, changed, unsupported, busy, full, quarantined };
// Owner callbacks perform no allocation or mapping during inspect. Only an acquired lease is passed here.
// The gate serializes all operations, including the transport sending a reply.
struct Lease {
    void *owner;
    bool (*inspect)(void*,const Request&,Addresses&);
    bool (*clearHostInitAfterQuiescence)(void*);
    bool (*releaseAfterDomainDrain)(void*);
};
struct Entry {Request request;Addresses addresses;Lease lease;};
class Registry {
public:
    Registry(Entry *storage,size_t capacity):entries_(storage),capacity_(capacity) {}
    Registry(const Registry&)=delete;
    Registry& operator=(const Registry&)=delete;
    Status lookup(const Request&,Addresses&);
    // Adopts the lease only on ready; if rejected the caller remains responsible for it.
    Status adopt(const Request&,const Lease&);
    // All firmware/DMA stopped. Never call this as a response to an F2H allocation request.
    Status resetAfterQuiescence();
    Status releaseAfterDomainDrain();
    size_t size()const{return count_;}
private:
    Entry *entries_;size_t capacity_,count_=0;bool quarantined_=false;
};
}
