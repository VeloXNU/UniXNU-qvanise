namespace {
DeviceBuffer liveDma{};
bool liveDmaExists;
uint32_t lastMaps,lastUnmaps,lastBus,lastExtent;
void dropLiveDma(){
    if(!liveDmaExists)return;
    volatile uint32_t details[32]{};
    auto nub=liveDma.sde;
    liveDma.close(details,true);
    lastMaps=details[15];lastUnmaps=details[21];lastBus=details[14];lastExtent=details[13];
    liveDma={};liveDmaExists=false;
    if(nub)nub->release();
}
void runPanelTransfer(PanelInvocation&job,IOService *client,HeldViewportPresenter&presenter,const SurfaceMap&back){
    auto &request=*job.request;auto record=job.row;uint64_t origin=scanTick();
    presenter.ownedDma=liveDmaExists?liveDma.bus:0;
    auto restore=[&](){
        volatile uint32_t row[16]{};
        bool ok=presenter.submit(BootA,0,origin,row,true)&&presenter.original();
        if(ok){request.beforeEdge=row[2];request.afterEdge=row[3];request.firstPipe=row[8];request.secondPipe=row[9];panelShown=BootA;panelUncertain=false;dropLiveDma();}
        request.restored=ok;return ok;
    };
    if(request.kind==Nt01Panel::RequestKind::Restore){
        request.touched=true;
        job.result=restore()?kIOReturnSuccess:kIOReturnIOError;
        return;
    }
    const auto target=panelShown==TestB?0U:TestB;
    if(!target&&!liveDmaExists){
        const bool got=liveDma.create(client->getProvider());
        if(!got){volatile uint32_t stats[32]{};liveDma.close(stats,true);liveDma={};job.result=kIOReturnNoMemory;return;}
        liveDma.sde->retain();liveDmaExists=true;
    }
    const uint32_t address=target?target:liveDma.bus;
    if(address==panelShown||!presenter.shows(panelShown)){job.result=kIOReturnNotReady;return;}
    presenter.ownedDma=liveDmaExists?liveDma.bus:0;
    auto dst=target?back.words():static_cast<volatile uint32_t*>(liveDma.buffer->getBytesNoCopy());
    const auto bytes=target?BackLength:liveDma.segmentBytes;
    if(!copyAndCheck(request.surface,dst,bytes,record)){
        job.result=kIOReturnNotReadable;return;
    }
    if(!target&&liveDma.cmd->synchronize(kIODirectionOut)!=kIOReturnSuccess){job.result=kIOReturnIOError;return;}
    __asm__ volatile("dsb sy":::"memory");
    request.touched=true;
    if(!presenter.submit(address,0,origin,record+12)){
        panelUncertain=true;restore();job.result=kIOReturnIOError;return;
    }
    panelShown=address;request.beforeEdge=record[14];request.afterEdge=record[15];
    request.firstPipe=record[20];request.secondPipe=record[21];job.result=kIOReturnSuccess;
}
}
