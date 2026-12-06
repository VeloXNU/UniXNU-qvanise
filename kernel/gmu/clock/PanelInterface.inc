extern "C" void nt01_panel_publish_framebuffer(IOService *display){
    if(!display||!display->metaCast("NativeLegacyDisplay")||!display->metaCast("IOMobileFramebufferLegacy"))return;
    IOService *nil=nullptr;display->retain();
    if(!__atomic_compare_exchange_n(&panelFramebuffer,&nil,display,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED))display->release();
}
extern "C" void nt01_panel_unpublish_framebuffer(IOService *display){
    if(display&&__atomic_compare_exchange_n(&panelFramebuffer,&display,(IOService*)nullptr,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))display->release();
}
extern "C" bool nt01_framebuffer_eligible(IOService *display){
    return display&&display==__atomic_load_n(&panelFramebuffer,__ATOMIC_ACQUIRE)&&__atomic_load_n(&panelReadyTag,__ATOMIC_ACQUIRE);
}
namespace {
unsigned receiptCount;
void recordOffer(Nt01Panel::Request &r,IOReturn rc,const PanelInvocation *job,uint32_t tag){
    auto family=__atomic_load_n(&familyTrace,__ATOMIC_ACQUIRE);if(!family||family[1]!=tag)return;
    auto base=family-0x400/4;
    if(!receiptCount){
        for(unsigned i=0;i<256;++i)base[i]=0;
        base[1]=tag;base[2]=~tag;base[3]=1;__asm__ volatile("dsb sy":::"memory");base[0]=0x50525631;
    }
    unsigned index=receiptCount++;base[4]=receiptCount;
    base[5]=lastMaps;base[6]=lastUnmaps;base[7]=lastBus;base[8]=lastExtent;
    if(index>=10)return;
    auto row=base+16+index*24;
    row[1]=unsigned(r.kind);row[2]=rc;row[3]=r.touched;row[4]=r.restored;
    row[5]=r.beforeEdge;row[6]=r.afterEdge;row[7]=r.firstPipe;row[8]=r.secondPipe;
    row[9]=r.descriptorPitch;row[10]=r.expectedFence;row[11]=r.completedFence;
    if(job){row[12]=job->row[4];row[13]=job->row[9];row[14]=job->domain[4];row[15]=job->pipes[4];}
    if(job){row[20]=job->held;row[21]=job->released;row[22]=job->powerResult;}
    row[16]=panelShown;row[17]=actualOffers;row[18]=panelUncertain;row[19]=liveDmaExists;
    __asm__ volatile("dsb sy":::"memory");row[0]=index+1;
}
}
IOReturn Nt01SdeResourceProbe::callPlatformFunction(const OSSymbol *name,bool wait,void *first,void *second,void *third,void *fourth){
    if(!name||!name->isEqualTo("NT01PresentIOSurface"))
        return IOService::callPlatformFunction(name,wait,first,second,third,fourth);
    auto display=static_cast<IOService*>(first);
    auto req=static_cast<Nt01Panel::Request*>(second);
    if(!req||third||fourth||!nt01_framebuffer_eligible(display)||isInactive()||!target(getProvider()))
        return kIOReturnNotPermitted;
    if(ml_at_interrupt_context()||!ml_get_interrupts_enabled())return kIOReturnNotReady;
    unsigned idle=0;
    if(!__atomic_compare_exchange_n(&panelBusy,&idle,1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return kIOReturnBusy;
    auto tag=__atomic_load_n(&panelReadyTag,__ATOMIC_ACQUIRE);
    auto &j=currentCallStorage;j={};j.request=req;j.result=kIOReturnNotReady;j.expectedScan=panelShown;
    const bool rollback=req->kind==Nt01Panel::RequestKind::Restore;
    const bool test=req->kind==Nt01Panel::RequestKind::BootstrapDefault||req->kind==Nt01Panel::RequestKind::BootstrapPrivate;
    bool retained=false;
    do{
        if(rollback && panelShown==BootA&&!panelUncertain){req->restored=true;j.result=kIOReturnSuccess;break;}
        if(panelUncertain && !rollback){j.result=kIOReturnNotReady;break;}
        if(!rollback){
            if(!test && req->kind!=Nt01Panel::RequestKind::ReadyFamilySurface){j.result=kIOReturnBadArgument;break;}
            if((test&&(__atomic_load_n(&fixtureThread,__ATOMIC_ACQUIRE)!=current_thread()||native_legacy_client_calls))||(!test&&int32_t(req->completedFence-req->expectedFence)<0)){j.result=kIOReturnNotReady;break;}
            if(!req->surface || !req->surface->metaCast("IOSurface") || !req->descriptor ||
               native_legacy_surface_descriptor(req->surface)!=req->descriptor || req->descriptorPitch!=native_legacy_surface_stride(req->surface)){
                j.result=kIOReturnBadArgument;break;
            }
            req->surface->retain();req->descriptor->retain();retained=true;
            if(!test)++actualOffers;
        }
        uint32_t *records[]={j.iface,j.scan,j.pipes,j.domain};
        for(auto block:records){block[1]=tag;block[2]=~tag;block[3]=1;}
        __atomic_store_n(&panelOwnerThread,current_thread(),__ATOMIC_RELEASE);
        uint32_t power[36]{},clocks[40]{};power[34]=tag;
        checkMdpClocks(power,clocks);
        j.held=power[26];j.released=power[27];j.powerResult=power[15];
        __atomic_store_n(&panelOwnerThread,(thread_t)nullptr,__ATOMIC_RELEASE);
        // If a post-latch power release reports an error, the scanout still
        // happened. The physical completion must not be submitted a second time.
    }while(false);
    if(retained){req->descriptor->release();req->surface->release();}
    const IOReturn rc=j.result;
    if(!rollback||req->touched)recordOffer(*req,rc,&j,tag);
    __atomic_store_n(&panelBusy,0,__ATOMIC_RELEASE);return rc;
}
extern "C" IOReturn nt01_framebuffer_submit(IOService *display,Nt01Panel::Request *req){
    if(!nt01_framebuffer_eligible(display))return kIOReturnUnsupported;
    auto mdp=mdpClientAt<Nt01SdeResourceProbe>("/arm-io/nt01-sde");
    if(!mdp)return kIOReturnNotReady;
    auto rc=static_cast<IOService*>(mdp)->callPlatformFunction("NT01PresentIOSurface",false,display,req,nullptr,nullptr);
    mdp->release();return rc;
}
extern "C" void nt01_run_present_provider_fixture(){
    auto tag=__atomic_load_n(&panelReadyTag,__ATOMIC_ACQUIRE);
    if(!tag||native_legacy_client_calls)return;
    OSDictionary *match=IOService::serviceMatching("NativeLegacyDisplay");
    IOService *display=match?IOService::copyMatchingService(match):nullptr;
    if(match)match->release();
    if(!display)return;
    if(!nt01_framebuffer_eligible(display)){display->release();return;}
    auto def=__atomic_exchange_n(&retainedFamilyDefault,(OSObject*)nullptr,__ATOMIC_ACQ_REL);
    auto root=__atomic_exchange_n(&retainedSurfaceRoot,(IOService*)nullptr,__ATOMIC_ACQ_REL);
    OSObject *second=nullptr;__atomic_store_n(&fixtureThread,current_thread(),__ATOMIC_RELEASE);
    auto submit=[&](OSObject *s,Nt01Panel::RequestKind kind){
        if(!s||native_legacy_client_calls)return false;
        Nt01Panel::Request r{kind,s,native_legacy_surface_descriptor(s),0,0,native_legacy_surface_stride(s)};
        return nt01_framebuffer_submit(display,&r)==kIOReturnSuccess;
    };
    if(def&&root&&submit(def,Nt01Panel::RequestKind::BootstrapDefault)){
        second=native_legacy_default_surface_create(root,Width,Height);
        if(second&&second!=def&&native_legacy_surface_descriptor(second)!=native_legacy_surface_descriptor(def)
           &&writePrivatePattern(second,tag)&&submit(second,Nt01Panel::RequestKind::BootstrapPrivate))IOSleep(4200);
    }
    Nt01Panel::Request restore{Nt01Panel::RequestKind::Restore,nullptr,nullptr,0,0,0};
    (void)nt01_framebuffer_submit(display,&restore);__atomic_store_n(&fixtureThread,(thread_t)nullptr,__ATOMIC_RELEASE);display->release();
    if(second)second->release();if(root)root->release();if(def)def->release();
}
