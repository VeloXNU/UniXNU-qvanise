// Read-only view of the firmware-kept pipelines. The parent holds the three
// rail references, the GCC18 reference, DISPCC and the verified inner AHB.
namespace {
volatile uint32_t *scanArchive=nullptr;
struct ReadWindow {
    IOMemoryMap *mapping=nullptr;
    bool attach(IODeviceMemory *memory, uint64_t base,unsigned offset,unsigned bytes){
        if(!memory || bytes<4 || offset>memory->getLength() || bytes>memory->getLength()-offset)return false;
        IOByteCount span=0;
        if(memory->getPhysicalSegment(0,&span,kIOMemoryMapperNone)!=base || span<offset+bytes)return false;
        IODeviceMemory *slice=IODeviceMemory::withSubRange(memory,offset,bytes);
        if(!slice)return false;
        mapping=slice->map(kIOMapAnywhere|kIOMapInhibitCache|kIOMapReadOnly);
        slice->release();
        return mapping&&mapping->getPhysicalAddress()==base+offset&&mapping->getLength()==bytes&&mapping->getVirtualAddress();
    }
    uint32_t get(unsigned off) const{
        auto p=reinterpret_cast<volatile const uint32_t*>(mapping->getVirtualAddress()+off);
        uint32_t value=*p; __asm__ volatile("dmb oshld" ::: "memory");return value;
    }
    ~ReadWindow(){if(mapping)mapping->release();}
};
uint64_t scanTick(){uint64_t v;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(v)::"memory");return v;}
void scanPhase(volatile uint32_t*r,uint32_t v){r[4]=v;__asm__ volatile("dsb sy":::"memory");}
bool dualDsi(ReadWindow (&dsi)[2], IODeviceMemory *mdp){
    IORegistryEntry *primary=IORegistryEntry::fromPath("/arm-io/nt01-primary",gIODTPlane);
    IORegistryEntry *panel=IORegistryEntry::fromPath("/arm-io/nt01-panel",gIODTPlane);
    uint32_t ctrls[2]{},selected=0,ph=0;
    bool ok=primary&&panel&&copyValue(primary,"qcom,dsi-ctrl",ctrls)&&
        copyValue(primary,"nt01,boot-selected-panel",selected)&&copyValue(panel,"phandle",ph)&&selected==ph&&ph;
    if(primary)primary->release();if(panel)panel->release();
    for(unsigned i=0;ok&&i<2;++i){
        IORegistryEntry *obj=IORegistryEntry::fromPath(i?"/arm-io/nt01-dsi1":"/arm-io/nt01-dsi0",gIODTPlane);
        auto dev=OSDynamicCast(IOPlatformDevice,obj);uint32_t index=0,handle=0;IOByteCount span=0;
        ok=dev&&copyValue(dev,"cell-index",index)&&index==i&&copyValue(dev,"phandle",handle)&&handle==ctrls[i]&&
           same(dev,"reg-names","dsi_ctrl\0disp_cc_base\0mdp_intf_base")&&
           (dev->getDeviceMemoryCount()==3 || (dev->getResources()==kIOReturnSuccess && dev->getDeviceMemoryCount()==3));
        if(ok){
            auto view=dev->getDeviceMemoryWithIndex(2);
            ok=view&&view->getLength()==0x300&&view->getPhysicalSegment(0,&span,kIOMemoryMapperNone)==0xae36000+i*0x1000&&
               span>=0x300&&dsi[i].attach(mdp,0xae00000,0x36000+i*0x1000,0x300);
        }
        if(obj)obj->release();
    }
    return ok;
}
}
#include "ScanoutPipe.inc"
extern "C" void nt01_arm_scanout(volatile uint32_t *r){__atomic_store_n(&scanArchive,r,__ATOMIC_RELEASE);}
extern "C" __attribute__((noinline)) void nt01_scanout_held(IOService *client,IODeviceMemory *disp,volatile uint32_t *iface){
    auto invocation=currentPanelCall();
    auto r=invocation?invocation->scan:__atomic_load_n(&scanArchive,__ATOMIC_ACQUIRE);
    if(!r||r[1]!=iface[1]||r[2]!=~r[1]||!client)return;
    scanPhase(r,1);
    Nt01SdeFacts facts{}; auto sde=client->getProvider();
    if(!target(sde)||!inspect(sde,facts)||!sde->open(client))return;
    do{
        uint64_t freq=0;__asm__ volatile("mrs %0,cntfrq_el0":"=r"(freq));
        r[5]=static_cast<uint32_t>(freq);if(freq!=19200000){r[30]=1;break;}
        auto mdp=sde->getDeviceMemoryWithIndex(0);
        ReadWindow core,secondary,mdpGate,vsync,hw,top,dsi[2];
        if(!core.attach(disp,0xaf00000,0x9000,8)||!secondary.attach(disp,0xaf00000,0xb000,8)||
           !mdpGate.attach(disp,0xaf00000,0x800c,4)||!vsync.attach(disp,0xaf00000,0x8024,4)){r[30]=2;break;}
        scanPhase(r,2);
        r[6]=core.get(0);r[7]=core.get(4);r[8]=secondary.get(0);r[9]=secondary.get(4);
        r[10]=mdpGate.get(0);r[11]=vsync.get(0);
        // The primary SDE is in MDSS core. Secondary GDSC is recorded
        // independently; its DT lists no consumer for our primary route.
        if(!(r[7]&(1U<<16)) || !(r[6]&(1U<<31))){r[30]=3;break;}
        if((r[10]>>31) || !(r[10]&1)){r[30]=4;break;}
        if(!hw.attach(mdp,0xae00000,0,4)||!top.attach(mdp,0xae00000,0x1000,0x400)){r[30]=5;break;}
        if(!dualDsi(dsi,mdp)){r[30]=6;break;}
        scanPhase(r,3);
        r[12]=hw.get(0);if((r[12]>>28)!=0xa){r[30]=7;break;}
        r[13]=top.get(0x2f4);r[14]=top.get(0x2f8);r[15]=top.get(0x3f0);
        uint32_t previous[2]{}, counts[2]{},active=0;
        uint64_t start=scanTick(),preceding[2]={start,start};
        for(unsigned k=0;k<2;k++){
            unsigned f=16+5*k;
            r[f]=dsi[k].get(0x26c);r[f+1]=dsi[k].get(0x4);r[f+2]=dsi[k].get(0x2b4);r[f+3]=dsi[k].get(0xa8);
            if(!(r[f]&1))continue;
            previous[k]=dsi[k].get(0xac);r[f+4]=previous[k];active|=1U<<k;
        }
        r[26]=active;scanPhase(r,4);if(!active){r[30]=8;break;}
        // Bounds bracket each observed edge even when a previous sample was
        // descheduled. One independently tagged series for each physical half.
        for(unsigned iteration=0;iteration<4000 && scanTick()-start<freq/3;++iteration){
            for(unsigned k=0;k<2;++k){
                if(!(active&(1U<<k)) || counts[k]>=6)continue;
                auto before=scanTick();auto current=dsi[k].get(0xac);
                auto line=dsi[k].get(0xb0)&0xffff;auto after=scanTick();
                if(current!=previous[k]){
                    auto row=r+32+48*k+4*counts[k];row[0]=current;row[1]=line;
                    row[2]=static_cast<uint32_t>(preceding[k]-start);row[3]=static_cast<uint32_t>(after-start);
                    previous[k]=current;r[27+k]=++counts[k];
                }
                preceding[k]=before;
            }
            if((!(active&1)||counts[0]==6)&&(!(active&2)||counts[1]==6))break;
            IODelay(150);
        }
        r[29]=static_cast<uint32_t>(scanTick()-start);r[30]=core.get(4);r[31]=mdpGate.get(0);
        scanPhase(r,5);
        nt01_observe_display_pipes(client,mdp,dsi,r);
    }while(false);
    sde->close(client);
}
