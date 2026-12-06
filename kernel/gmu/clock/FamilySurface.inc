#include "CopyVisibleBgra.h"
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject*);
extern "C" uint64_t native_legacy_surface_width(OSObject*),native_legacy_surface_height(OSObject*),native_legacy_surface_stride(OSObject*);
extern "C" uint32_t native_legacy_surface_format(OSObject*),native_legacy_surface_planes(OSObject*);
extern "C" OSObject *native_legacy_default_surface_create(OSObject*,uint32_t,uint32_t);
extern "C" volatile uint32_t native_legacy_client_calls;
namespace {
OSObject *retainedFamilyDefault;
IOService *retainedSurfaceRoot;
struct OriginalSurfaceMap {
    OSObject *surface=nullptr;
    IOMemoryDescriptor *memory=nullptr;
    IOMemoryMap *map=nullptr;
    IODirection direction=kIODirectionNone;
    uint64_t pitch=0,length=0;
    bool wire(OSObject*input,bool write){
        if(!input||!input->metaCast("IOSurface"))return false;
        input->retain();surface=input;
        if(native_legacy_surface_width(surface)!=Width||native_legacy_surface_height(surface)!=Height||
           native_legacy_surface_format(surface)!=0x42475241||native_legacy_surface_planes(surface)!=0)return false;
        auto desc=native_legacy_surface_descriptor(surface);
        if(!desc||!desc->metaCast("IOMemoryDescriptor"))return false;
        desc->retain();memory=desc;pitch=native_legacy_surface_stride(surface);length=desc->getLength();
        if(pitch<Pitch||length<Pitch||Height-1>(length-Pitch)/pitch)return false;
        const IODirection requested=write?kIODirectionInOut:kIODirectionOut;
        if(memory->prepare(requested)!=kIOReturnSuccess)return false;
        direction=requested;map=memory->map(kIOMapAnywhere|(write?0:kIOMapReadOnly));
        return map&&map->getVirtualAddress()&&map->getLength()>=length;
    }
    bool close(){
        if(map){map->release();map=nullptr;}
        bool ok=true;
        if(direction!=kIODirectionNone){ok=memory->complete(direction)==kIOReturnSuccess;direction=kIODirectionNone;}
        if(memory){memory->release();memory=nullptr;}if(surface){surface->release();surface=nullptr;}return ok;
    }
    ~OriginalSurfaceMap(){close();}
};
bool copyAndCheck(OSObject *source,volatile uint32_t *destination,uint64_t destinationBytes,volatile uint32_t *result){
    OriginalSurfaceMap input;
    if(!input.wire(source,false))return false;
    result[1]=input.pitch;result[2]=input.length;result[3]=native_legacy_surface_format(source);
    uint64_t sourceHash=1469598103934665603ULL,destHash=sourceHash;
    const auto va=input.map->getVirtualAddress();
    if((va&3)||(reinterpret_cast<uintptr_t>(destination)&3)||(input.pitch&3))return false;
    const auto sourceWords=reinterpret_cast<const volatile uint32_t*>(va);
    result[26]=input.map->getLength();result[27]=input.pitch&3;
    const bool copied=nt01CopyVisibleBGRA(Width,Height,0x42475241,0,input.pitch,input.length,Pitch,destinationBytes,
        [&](uint64_t from,uint64_t to,uint64_t bytes){
            const size_t count=bytes/sizeof(uint32_t);
            const auto src=sourceWords+from/4;
            auto dst=destination+to/4;
            result[11]=static_cast<uint32_t>(to/Pitch)+1;
            auto mark=[&](unsigned step){if(!to){result[10]=step;__asm__ volatile("dsb sy":::"memory");}};
            mark(1);
            const uint32_t first=src[0];mark(2);dst[0]=first;mark(3);
            for(size_t x=1;x<count;++x)dst[x]=src[x];
            __asm__ volatile("dsb oshst":::"memory");mark(4);
            // Device accesses must be naturally aligned. Compare three complete
            // pixels per row after copying each full visible row.
            const size_t samples[]={0,count/2,count-1};
            for(size_t x:samples){
                uint32_t a=src[x],b=dst[x];
                if(a!=b){result[28]=x;result[29]=a;result[30]=b;return false;}
                sourceHash=(sourceHash^a)*1099511628211ULL;destHash=(destHash^b)*1099511628211ULL;
            }
            mark(5);result[4]=result[4]+1;return true;
        });
    result[5]=sourceHash;result[6]=sourceHash>>32;result[7]=destHash;result[8]=destHash>>32;
    result[9]=input.close();
    return copied&&result[4]==Height&&sourceHash==destHash&&result[9];
}
bool writePrivatePattern(OSObject *source,uint32_t tag){
    OriginalSurfaceMap input;if(!input.wire(source,true))return false;
    auto p=reinterpret_cast<volatile uint32_t*>(input.map->getVirtualAddress());
    if((input.pitch%4)!=0||input.pitch>UINT32_MAX)return false;
    for(unsigned y=0;y<Height;++y){
        auto row=p+uint64_t(y)*(input.pitch/4);
        for(unsigned x=0;x<Width;++x)row[x]=(y<Height/2)?0xff25476b:0xff733248;
    }
    surfaceText(p,"IOSURFACE",9,740,19,input.pitch/4);
    surfaceText(p,"FRAME",5,1350,23,input.pitch/4);
    char id[4];for(unsigned j=0;j<4;++j)id[j]="0123456789ABCDEF"[(tag>>(12-4*j))&15];
    surfaceText(p,id,4,2130,19,input.pitch/4);
    __asm__ volatile("dsb sy":::"memory");return input.close();
}
}
extern "C" void nt01_retain_default_for_present(OSObject *surface){
    if(!surface||!surface->metaCast("IOSurface"))return;
    OSObject *empty=nullptr;surface->retain();
    if(!__atomic_compare_exchange_n(&retainedFamilyDefault,&empty,surface,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))surface->release();
}
extern "C" void nt01_retain_surface_root_for_present(IOService *root){
    if(!root||!root->metaCast("IOSurfaceRoot"))return;
    IOService *empty=nullptr;root->retain();
    if(!__atomic_compare_exchange_n(&retainedSurfaceRoot,&empty,root,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))root->release();
}
