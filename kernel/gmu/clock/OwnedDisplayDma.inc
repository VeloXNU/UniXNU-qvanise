// A device-local mapper for the live, non-secure firmware display context.
// It has no method for installing page tables and covers only the pinned
// descriptor supplied by this display driver; unrelated requests are rejected.
#include <IOKit/IOMapper.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
class Nt01OwnedDisplayDma : public IOMapper {
    OSDeclareDefaultStructors(Nt01OwnedDisplayDma)
    IOBufferMemoryDescriptor *allowed=nullptr;
    IODMACommand *transaction=nullptr;
    uint64_t first=0,total=0;
    bool active=false;
    uint32_t windows[4]{};
public:
    uint32_t maps=0,unmaps=0,mapFlags=0,physicalSegments=0,lastReject=0;
    bool initHardware(IOService *provider) override {
        uint32_t spec[3]{},id=0;
        fIsSystem=false;
        return provider&&same(provider,"nt01,source-path","/soc/qcom,smmu_sde_unsec_cb")&&
            same(provider,"compatible","qcom,smmu_sde_unsec")&&copyValue(provider,"iommu-id",id)&&id==0x6b5&&
            copyValue(provider,"nt01,firmware-iommus",spec)&&spec[0]==0x51&&spec[1]==0x1c00&&spec[2]==2&&
            copyValue(provider,"qcom,iommu-dma-addr-pool",windows)&&windows[0]==0x60000&&windows[1]==0xe38e0000&&
            windows[2]==0xe6440000&&windows[3]==0x19bc0000;
    }
    uint64_t getPageSize()const override {return PAGE_SIZE;}
    bool allow(IOBufferMemoryDescriptor *buffer,IODMACommand *cmd,uint64_t len){
        if(active||allowed||!buffer||!cmd||len!=0x13c8000||buffer->getLength()!=len)return false;
        uint64_t at=0,start=0;uint32_t n=0;
        while(at<len){
            IOByteCount size=0;auto phys=buffer->getPhysicalSegment(at,&size,kIOMemoryMapperNone);
            if(!size||!phys||size>len-at)return false;
            if(!n)start=phys;
            if(phys!=start+at)return false;
            at+=size;++n;
        }
        if(!start||(start&0x3fff)||start>0xffffffffULL||len>0x100000000ULL-start)return false;
        bool within=false;
        for(unsigned i=0;i<4;i+=2){uint64_t base=windows[i],size=windows[i+1];if(start>=base&&start-base<size&&len<=size-(start-base))within=true;}
        if(!within)return false;
        allowed=buffer;transaction=cmd;first=start;total=len;physicalSegments=n;return true;
    }
    IOReturn iovmMapMemory(IOMemoryDescriptor *m,uint64_t off,uint64_t len,uint32_t flags,
                           const IODMAMapSpecification *spec,IODMACommand *cmd,const IODMAMapPageList *,
                           uint64_t *addr,uint64_t *size)override {
        mapFlags=flags;
        if(m!=allowed||!allowed||cmd!=transaction||active){lastReject=1;return kIOReturnNotPermitted;}
        if(!spec||spec->numAddressBits!=32||off||len!=total||!addr||!size||
           !(flags&kIODMAMapReadAccess)||(flags&kIODMAMapWriteAccess)){lastReject=2;return kIOReturnBadArgument;}
        *addr=first;*size=total;active=true;++maps;return kIOReturnSuccess;
    }
    IOReturn iovmUnmapMemory(IOMemoryDescriptor *m,IODMACommand *cmd,uint64_t addr,uint64_t len)override{
        if(!active||m!=allowed||cmd!=transaction||addr!=first||len!=total)return kIOReturnNotPermitted;
        active=false;++unmaps;return kIOReturnSuccess;
    }
    IOReturn iovmInsert(uint32_t,uint64_t,uint64_t,uint64_t,uint64_t)override{return kIOReturnUnsupported;}
    uint64_t mapToPhysicalAddress(uint64_t a)override{return active&&a>=first&&a-first<total?a:0;}
    uint64_t base()const{return first;}
};
OSDefineMetaClassAndStructors(Nt01OwnedDisplayDma,IOMapper)
