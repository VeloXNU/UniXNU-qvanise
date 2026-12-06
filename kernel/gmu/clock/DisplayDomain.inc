#include "PresentBootSurface.inc"
namespace {
volatile uint32_t *domainArchive=nullptr;
constexpr uint64_t displayReservation[]={0x3142464eULL,1ULL,0xe3940000ULL,0xe4d08000ULL,0x15c8000ULL,
                                         0x13c6800ULL,7200ULL,(2880ULL<<32)|1800ULL};
}
extern "C" void nt01_arm_display_domain(volatile uint32_t *r){__atomic_store_n(&domainArchive,r,__ATOMIC_RELEASE);}
extern "C" __attribute__((noinline)) void nt01_display_route_status(IOService* client,IODeviceMemory*mdp,const ReadWindow*dsi,volatile uint32_t*scan,volatile uint32_t *pipes){
    auto invocation=currentPanelCall();
    auto r=invocation?invocation->domain:__atomic_load_n(&domainArchive,__ATOMIC_ACQUIRE);
    if(!r||!client||r[1]!=pipes[1]||r[2]!=~r[1]||pipes[4]!=4||pipes[110]!=63)return;
    scanPhase(r,1);
    IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    uint64_t descriptor[8]{};
    bool got=chosen&&copyValue(chosen,"nt01-scanout-backbuffer",descriptor);
    if(chosen)chosen->release();
    if(!got){r[23]=1;return;}
    for(unsigned i=0;i<8;++i)if(descriptor[i]==displayReservation[i])r[5]|=1U<<i;
    if(r[5]!=255){r[23]=2;return;}
    r[6]=static_cast<uint32_t>(descriptor[3]);r[7]=static_cast<uint32_t>(descriptor[4]);
    scanPhase(r,2);
    // These two exact unprotected crops were observed across the previous
    // hardware edge, so that the acquired SMMU aperture describes live display.
    if(pipes[7]!=2||pipes[6]!=3||pipes[8]!=6||pipes[9]!=2||pipes[10]!=0x30000||pipes[111]){r[23]=3;return;}
    for(unsigned i=0;i<2;++i){auto src=pipes+56+13*i;
        if(src[0]!=i||(src[1]&15)||src[2]!=(invocation?invocation->expectedScan:descriptor[2])||src[12]!=src[2]||(src[3]&65535)!=descriptor[6]||
           src[4]!=((2880U<<16)|900U)||src[5]!=i*900||src[11]){r[23]=4;return;}
    }
    IORegistryEntry *entry=IORegistryEntry::fromPath("/arm-io/nt01-display-smmu",gIODTPlane);
    auto dev=OSDynamicCast(IOPlatformDevice,entry);
    uint32_t pair[2]{},stream[2]{},bits=0;
    bool current=dev&&same(dev,"nt01,source-path","/soc/apps-smmu@15000000")&&same(dev,"compatible","qcom,qsmmu-v500")&&
        same(dev,"nt01,display-cb","/soc/qcom,smmu_sde_unsec_cb")&&copyValue(dev,"qcom,handoff-smrs",pair)&&
        copyValue(dev,"nt01,display-dma-stream",stream)&&!memcmp(pair,stream,sizeof(pair))&&
        stream[0]==0x1c00&&stream[1]==2&&copyValue(dev,"nt01,display-iova-bits",bits)&&bits==32&&
        (dev->getDeviceMemoryCount()==1||(dev->getResources()==kIOReturnSuccess&&dev->getDeviceMemoryCount()==1));
    if(!current||!dev->open(client)){if(entry)entry->release();r[23]=5;return;}
    do{
        auto m=dev->getDeviceMemoryWithIndex(0);ReadWindow gr;
        if(!m||m->getLength()!=0x100000||!gr.attach(m,0x15000000,0,0x1000)){r[23]=6;break;}
        scanPhase(r,3);
        r[9]=gr.get(0x20);r[10]=gr.get(0x24);r[8]=gr.get(0);r[11]=r[9]&255;
        if(!(r[9]&(1U<<27))||!r[11]||r[9]==0xffffffff||r[10]==0xffffffff||(r[8]&1)){r[23]=7;break;}
        bool extended=(r[8]&8)!=0;
        if(extended&&!(r[9]&256)){r[23]=8;break;}
        scanPhase(r,4);
        for(unsigned i=0;i<r[11];++i){
            uint32_t smr=gr.get(0x800+4*i),mask=(smr>>16)&(extended?0xffff:0x7fff);
            if(!extended && !(smr>>31))continue;
            unsigned match=0;
            for(unsigned k=0;k<2;++k)if(!(((smr&65535)^(0x1c00U+2*k))&~mask&65535U))match|=1U<<k;
            if(!match)continue;
            uint32_t mode=gr.get(0xc00+4*i);
            if(extended&&!(mode&(1U<<10)))continue;
            for(unsigned k=0;k<2;++k)if(match&(1U<<k)){
                auto out=r+14+3*k;out[0]=i;out[1]=smr;out[2]=mode;r[12+k]=r[12+k]+1;
            }
        }
        if(r[12]!=1||r[13]!=1){r[23]=9;break;}
        if(r[16]!=r[19]){r[23]=10;break;}
        scanPhase(r,5);
        unsigned type=(r[16]>>16)&3,cb=r[16]&255;
        if(type!=0){if(type!=1)r[23]=11;break;}
        uint64_t page=(r[10]>>31)?65536:4096;
        // Per the platform driver's GR1/CB offsets, the context-bank aperture
        // starts halfway through the DT resource; read no table or memory.
        if(cb>=(r[10]&255)||page+(4*cb)+4>0x80000||0x80000+page*cb+4>0x100000){r[23]=12;break;}
        ReadWindow attrib,ctrl,attr2;
        if(!attrib.attach(m,0x15000000,page+4*cb,4)||!ctrl.attach(m,0x15000000,0x80000+page*cb,4)||
           !attr2.attach(m,0x15000000,page+0x800+4*cb,4)){r[23]=13;break;}
        scanPhase(r,6);
        r[20]=attrib.get(0);r[21]=ctrl.get(0);r[22]=attr2.get(0);
        scanPhase(r,7);
        nt01_present_boot_surface(client,mdp,dsi,scan,r,pipes);
    }while(false);
    dev->close(client);entry->release();
}
