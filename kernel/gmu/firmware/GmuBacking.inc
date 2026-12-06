#include "GmuBackingLayout.h"
#include "NativeAdrenoSmmuMemory.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <mach/vm_param.h>

namespace Nt01GmuBacking {
struct Published { Layout layout; IOBufferMemoryDescriptor *memory[16]; unsigned copied,pages; };
static Published owned{};
static NativeAdrenoMemory buffers[16];
static NativeAdrenoTablePages tables;
static ArmSmmu4KLiveArena aperture{};
static ArmSmmu4KLiveState pageState{};
static ArmSmmu4KLiveVisibility visibility{};
static struct { unsigned phase, index; IOReturn rc; } diagnosis{};

static unsigned state=0;
enum : unsigned { Idle, Preparing, Complete, InvalidPlan, AllocationFailed, InvalidPage, CopyFailed };

static unsigned populate(const Nt01GmuRelease::Prepared &fw,Published &build,unsigned outputBits) {
    if (!layout(fw,static_cast<uint32_t>(PAGE_SIZE),build.layout)) return InvalidPlan;
    for (unsigned i=0;i<build.layout.count;++i) {
        const auto &r=build.layout.ranges[i];
        diagnosis={1,i,buffers[i].allocate(r.length,outputBits,false,r.length)};
        if (diagnosis.rc!=kIOReturnSuccess) return AllocationFailed;
        auto *md=buffers[i].descriptor();
        if (!md) return AllocationFailed;
        build.memory[i]=md;
        void *mem=md->getBytesNoCopy();
        if (!mem || md->getLength()!=r.length) return AllocationFailed;
        bzero(mem,r.length);
        for (unsigned off=0;off<r.length;off+=PAGE_SIZE) {
            IOByteCount span=0;
            auto pa=md->getPhysicalSegment(off,&span,kIOMemoryMapperNone);
            if (!pa || (pa&(PAGE_SIZE-1)) || span<PAGE_SIZE) return InvalidPage;
            ++build.pages;
        }
    }
    for (unsigned i=0;i<fw.loadCount;++i) {
        const auto &l=fw.loads[i];
        if (!external(l.region)) continue;
        int index=destination(build.layout,l);
        if(index<0) return InvalidPlan;
        const auto &r=build.layout.ranges[index];
        uint8_t *base=static_cast<uint8_t *>(build.memory[index]->getBytesNoCopy());
        auto target=base+(l.gmuAddress-r.address);
        memcpy(target,l.payload.data,l.payload.size);
        if(memcmp(target,l.payload.data,l.payload.size)) return CopyFailed;
        build.copied+=static_cast<unsigned>(l.payload.size);
    }
    // Publish the CPU's newly written bytes before another bus master may read them.
    for(unsigned i=0;i<build.layout.count;++i) {
        diagnosis={2,i,buffers[i].publishForDevice(0,build.layout.ranges[i].length,false)};
        if(diagnosis.rc!=kIOReturnSuccess) return CopyFailed;
    }
    // A bounded, empty TTBR0, owned in CPU memory. No context-bank or stream writes.
    // The board's lower GMU cached and noncached-kernel VMAs fit below 0x80000000.
    constexpr uint64_t first=0x4000, end=0x80000000;
    diagnosis={3,0,NativeAdrenoPrepareSmmuMemory(&tables,32,outputBits,first,end-first,0,
        (end-first)/4096,&aperture,&pageState,&visibility)};
    if(diagnosis.rc!=kIOReturnSuccess) return InvalidPage;
    if(tables.pageCount()!=1 || !pageState.prepared || pageState.poisoned ||
       pageState.tables.leaf_pages!=0 || !pageState.tables.root_physical) return InvalidPage;
    diagnosis.phase=4;
    return Complete;
}
unsigned prepare(const Nt01GmuRelease::Prepared &fw,unsigned outputBits) {
    unsigned before=Idle;
    if (__atomic_compare_exchange_n(&state,&before,Preparing,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        Published build{};
        unsigned result=populate(fw,build,outputBits);
        if(result==Complete) owned=build;
        else {
            if(!tables.quarantined()) tables.release();
            for (auto &buffer:buffers) if (buffer.backed() && !buffer.quarantined()) buffer.release();
        }
        __atomic_store_n(&state,result,__ATOMIC_RELEASE);
    }
    return __atomic_load_n(&state,__ATOMIC_ACQUIRE);
}
// Only the board's eventual native VM attach path consumes this root plus these exact BOs.
bool nativeObjects(unsigned n,NativeAdrenoMemory **buffer,NativeAdrenoTablePages **pages,
                   ArmSmmu4KLiveArena **arena,ArmSmmu4KLiveState **live) {
    if(!buffer || !pages || !arena || !live || __atomic_load_n(&state,__ATOMIC_ACQUIRE)!=Complete ||
       n>=owned.layout.count) return false;
    *buffer=&buffers[n]; *pages=&tables; *arena=&aperture; *live=&pageState; return true;
}
void report(unsigned step) {
    unsigned s=__atomic_load_n(&state,__ATOMIC_ACQUIRE);
    if(s==Idle || s==Preparing) return;
    IOLog("GMUDOM%u state=%u phase=%u index=%u rc=%x bos=%u rootpages=%u leaves=%u prepared=%u\n",step,
        s,diagnosis.phase,diagnosis.index,static_cast<unsigned>(diagnosis.rc),
        s==Complete?owned.layout.count:0,static_cast<unsigned>(tables.pageCount()),
        static_cast<unsigned>(pageState.tables.leaf_pages),pageState.prepared);
}
const Published *get() {
    return __atomic_load_n(&state,__ATOMIC_ACQUIRE)==Complete?&owned:nullptr;
}
}
