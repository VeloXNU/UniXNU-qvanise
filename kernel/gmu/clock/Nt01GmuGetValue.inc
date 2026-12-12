#include "../nt01-staged-tables.h"
#include "Nt01ZapImage.h"
extern "C" void nt01_hfi_cnoc(uint32_t *);
static void publishHfiTables(unsigned stage){
    auto b=__atomic_load_n(&clockEvidence,__ATOMIC_ACQUIRE);
    if(!b)return;
    auto out=b+0x160/4;tableTrace[0]=stage;out[0]=0;
    __asm__ volatile("dsb sy":::"memory");
    out[1]=b[1];out[2]=~b[1];out[3]=1;
    for(unsigned i=0;i<20;i++)out[4+i]=tableTrace[i];
    __asm__ volatile("dsb sy":::"memory");out[0]=0x48544231;
    __asm__ volatile("dsb sy":::"memory");
}
static void publishColdOriginal(){
    auto b=__atomic_load_n(&clockEvidence,__ATOMIC_ACQUIRE);
    if(!b)return;
    auto out=b+0x1c0/4;out[0]=0;__asm__ volatile("dsb sy":::"memory");
    out[1]=b[1];out[2]=~b[1];out[3]=1;
    for(unsigned i=0;i<11;i++)out[4+i]=restoreOriginal[i];
    out[15]=11;__asm__ volatile("dsb sy":::"memory");out[0]=0x434c3131;
    __asm__ volatile("dsb sy":::"memory");
}
static bool sendHfiTable(HandshakeIO &io,const uint32_t *packet,unsigned count,unsigned sequence,unsigned base,bool valueReply=false){
    auto mem=activeHfiQueue;
    if(!mem || !packet || count>160 || !count || (packet[0]>>8)!=count || mem->acquireDeviceWrites(0,12288))return false;
    auto w=static_cast<volatile uint32_t*>(mem->descriptor()->getBytesNoCopy());
    auto cmd=w+6,msg=w+18,cr=w+848/4,mr=cr+1024;
    unsigned wr=cmd[11],rd=msg[10];if(wr!=cmd[10] || rd!=msg[11] || (wr|rd)&3 || wr>=1024 || rd>=1024)return false;
    unsigned end=(wr+count+3)&~3u, sent=packet[0]|(sequence<<20);
    const unsigned wire=(packet[0]&255)==12?sent:sent|(1u<<19);
    tableTrace[base]=wire;
    for(unsigned i=0;i<end-wr;i++)cr[(wr+i)&1023]=!i?wire:i<count?packet[i]:0xfafafafau;
    __asm__ volatile("dmb oshst":::"memory");cmd[11]=end&1023;
    if(mem->publishForDevice(0,8192,true))return false;
    __asm__ volatile("dsb sy":::"memory");write(io.core+0x194,1);
    auto start=boardTicks();
    do{if((loadGpuClock(io.core+0x192)&1)||io.fatal())break;IODelay(5);}while(boardTicks()-start<19200000);
    if(!(loadGpuClock(io.core+0x192)&1))return false;
    write(io.core+0x191,1);if(mem->acquireDeviceWrites(0,12288))return false;
    unsigned hdr=mr[rd],n=(hdr>>8)&255;
    tableTrace[base+1]=hdr;tableTrace[base+2]=mr[(rd+1)&1023];tableTrace[base+3]=mr[(rd+2)&1023];
    tableTrace[19]=n==4?mr[(rd+3)&1023]:0;
    if(cmd[10]!=(end&1023) || n<3 || n>4 || ((hdr>>16)&15)!=1 || ((rd+4)&1023)!=msg[11] ||
       (tableTrace[base+2]&~(1u<<19))!=sent)return false;
    msg[10]=(rd+4)&1023;
    return mem->publishForDevice(0,4096,true)==0 && (valueReply || !tableTrace[base+3]);
}
#include "../Nt01StartQueue.h"
static uint32_t pumpEvidence[20]{};
static void publishStartPump(){
    auto ev=__atomic_load_n(&clockEvidence,__ATOMIC_ACQUIRE);
    if(!ev || !pumpEvidence[0])return;
    auto out=ev+0x160/4;out[0]=0;__asm__ volatile("dsb sy":::"memory");
    out[1]=ev[1];out[2]=~ev[1];out[3]=1;
    for(unsigned i=0;i<20;i++)out[4+i]=pumpEvidence[i];
    __asm__ volatile("dsb sy":::"memory");out[0]=0x53504d31;__asm__ volatile("dsb sy":::"memory");
}

static bool drainHfiMsgq(HandshakeIO &io, uint32_t targetCtx, uint32_t targetTs, bool &sawRetire){
    auto mem=activeHfiQueue;
    if(!mem || mem->acquireDeviceWrites(0,12288))return false;
    auto w=static_cast<volatile uint32_t*>(mem->descriptor()->getBytesNoCopy());
    auto msg=w+18;
    volatile uint32_t *mr=w+848/4+1024;
    unsigned rd=msg[10], wr=msg[11];
    if((rd|wr)&3u || rd>=1024u || wr>=1024u)return false;
    bool drained=false;
    while(rd!=wr){
        const uint32_t hdr=mr[rd];
        const unsigned n=(hdr>>8)&255u;
        const unsigned id=hdr&255u;
        const unsigned type=(hdr>>16)&15u;
        if(!n || n>160u)break;
        const unsigned adv=(n+3u)&~3u;
        if(type==0u && id==133u && n>=3u && mr[(rd+1u)&1023u]==targetCtx && mr[(rd+2u)&1023u]==targetTs){
            sawRetire=true;
        }else{
            auto mw=[&](unsigned k){return k<n?mr[(rd+k)&1023u]:0u;};
            IOLog("NT01_F2H_PKT hdr=0x%x w1..7=%x,%x,%x,%x,%x,%x,%x\n",
                  hdr, mw(1), mw(2), mw(3), mw(4), mw(5), mw(6), mw(7));
            if(n>8u){
                IOLog("NT01_F2H_PKT2 w8..15=%x,%x,%x,%x,%x,%x,%x,%x\n",
                      mw(8), mw(9), mw(10), mw(11), mw(12), mw(13), mw(14), mw(15));
            }
        }
        rd=(rd+adv)&1023u;
        drained=true;
    }
    if(loadGpuClock(io.core+0x192)&1u)write(io.core+0x191,1u);
    if(drained){
        __asm__ volatile("dmb oshst":::"memory");
        msg[10]=rd;
        (void)mem->publishForDevice(0,4096,true);
    }
    return true;
}

static bool sendHfiContextQueue(HandshakeIO &io, NativeAdrenoMemory &ctxqMem, const uint32_t *packet, unsigned count, unsigned seq){
    if(!packet || !count || count>160u || (packet[0]>>8)!=count)return false;
    auto *md=ctxqMem.descriptor();
    if(!md || ctxqMem.acquireDeviceWrites(0,4096u))return false;
    auto *hdr=reinterpret_cast<volatile uint32_t*>(md->getBytesNoCopy());
    if(!hdr)return false;
    const uint32_t rd=hdr[5], wr=hdr[6], sz=hdr[2];
    if(sz!=1012u || rd>=sz || wr>=sz)return false;
    const uint32_t padded=(count+3u)&~3u;
    const uint32_t freeWords=(rd>wr)?(rd-wr):(sz-wr+rd);
    if(freeWords<=padded)return false;
    volatile uint32_t *ring=hdr+12u;
    const uint32_t wire=packet[0]|(seq<<20);
    uint32_t idx=wr;
    for(uint32_t i=0;i<padded;++i){
        ring[idx]=(i==0u)?wire:((i<count)?packet[i]:0xfafafafau);
        idx=(idx+1u)%sz;
    }
    __asm__ volatile("dmb oshst":::"memory");
    hdr[6]=idx;
    if(ctxqMem.publishForDevice(0,4096u,true))return false;
    __asm__ volatile("dsb sy":::"memory");
    write(io.core+0x194, 1u<<2);
    return true;
}

static bool openCpSmmuAperture(uint32_t cb, uint32_t &availOut, uint32_t &rcOut){
    auto doSmc=[](uint64_t fn, uint64_t arginfo, uint64_t p0, uint64_t p1, uint64_t p2, uint64_t p3,
                  int64_t &a0Out, uint64_t &a1Out){
        QcomScmCallResult r={};
        nt01_scm_call(fn, arginfo, p0, p1, p2, p3, 20u, 10u, &r);
        a0Out=r.x0; a1Out=r.x1;
    };
    int64_t a0=0; uint64_t a1=0;
    doSmc(qcom_scm_fn(0x06u, 0x01u), qcom_scm_args(1u, 0u, 0u, 0u),
          (2u<<24)|(0x0cu<<8)|0x1bu, 0u, 0u, 0u, a0, a1);
    availOut=a0?(0x80000000u|static_cast<uint32_t>(a0)):static_cast<uint32_t>(a1);
    if(a0 || !a1){rcOut=0xffffffffu; return false;}
    doSmc(qcom_scm_fn(0x0cu, 0x1bu), 4u, 0xffff0000u|(cb&0xffu), 0xffffffffu, 0xffffffffu, 0xffffffffu, a0, a1);
    rcOut=static_cast<uint32_t>(a0);
    return a0==0;
}

static bool loadZapShader(uint32_t &stageOut, int32_t &initRc, int32_t &memRc, int32_t &authRc){
    stageOut=0; initRc=-999; memRc=-999; authRc=-999;
    auto doSmc=[](uint64_t fn, uint64_t arginfo, uint64_t p0, uint64_t p1, uint64_t p2, uint64_t p3,
                  int64_t &a0Out, uint64_t &a1Out){
        QcomScmCallResult r={};
        nt01_scm_call(fn, arginfo, p0, p1, p2, p3, 30u, 10u, &r);
        a0Out=r.x0; a1Out=r.x1;
    };

    constexpr uint32_t kGpuPasId=13u;
    constexpr uint64_t kZapPhys=0x9b09a000ull, kZapBytes=0x2000ull, kZapSpan=0x1000ull;

    stageOut=2;
    NativeAdrenoMemory zapMeta;
    if(zapMeta.allocate(4096u, 40, true, 4096u) || zapMeta.spanCount()!=1u)return false;
    uint8_t *meta=static_cast<uint8_t*>(zapMeta.mapping()?zapMeta.mapping():(zapMeta.descriptor()?zapMeta.descriptor()->getBytesNoCopy():nullptr));
    if(!meta){(void)zapMeta.release(); return false;}
    bzero(meta, 4096u);
    for(size_t i=0;i<sizeof(kNt01ZapMeta);++i)meta[i]=kNt01ZapMeta[i];
    if(zapMeta.publishForDevice(0, 4096u, true)){(void)zapMeta.release(); return false;}

    stageOut=3;
    int64_t a0=0; uint64_t a1=0;
    doSmc(qcom_scm_fn(0x02u, 0x01u), 2u|(2u<<6), kGpuPasId, zapMeta.spans()[0].physical, 0u, 0u, a0, a1);
    initRc=int32_t(a0?a0:int64_t(a1));
    if(a0 || a1){(void)zapMeta.release(); return false;}

    stageOut=4;
    doSmc(qcom_scm_fn(0x02u, 0x02u), 3u, kGpuPasId, kZapPhys, kZapSpan, 0u, a0, a1);
    memRc=int32_t(a0?a0:int64_t(a1));
    if(a0 || a1){(void)zapMeta.release(); return false;}

    stageOut=5;
    {
        IODeviceMemory *zm=IODeviceMemory::withRange(kZapPhys, kZapBytes);
        IOMemoryMap *zmap=zm?zm->map(kIOMapAnywhere|kIOMapWriteCombineCache):nullptr;
        if(!zmap){
            if(zm)zm->release();
            (void)zapMeta.release();
            return false;
        }
        volatile uint8_t *region=reinterpret_cast<volatile uint8_t*>(zmap->getVirtualAddress());
        for(size_t b=0;b<sizeof(kNt01ZapSeg1);++b)region[b]=kNt01ZapSeg1[b];
        for(size_t b=sizeof(kNt01ZapSeg1);b<kZapSpan;++b)region[b]=0;
        __asm__ volatile("dsb sy":::"memory");
        zmap->release();
        zm->release();
    }

    stageOut=6;
    doSmc(qcom_scm_fn(0x02u, 0x05u), 1u, kGpuPasId, 0u, 0u, 0u, a0, a1);
    authRc=int32_t(a0?a0:int64_t(a1));
    (void)zapMeta.release();
    if(a0 || a1)return false;
    stageOut=7;
    return true;
}

#include "Nt01Hwsched.inc"
static void probeGxAndHwsched(HandshakeIO &io, unsigned seq){
    const uint32_t gxVote[4]={0x41eu, 1u, 1u, 1u};
    for(unsigned j=14;j<20;++j)tableTrace[j]=0;
    const bool voteOk=sendHfiTable(io, gxVote, 4, seq++, 14);
    const uint32_t vHdr=tableTrace[15], vErr=tableTrace[17];

    const uint32_t gxBefore=loadGpuClock(io.core+0xd0);
    write(io.core+0x194, 1u<<30);
    unsigned oobPolls=1;
    for(;oobPolls<=100;++oobPolls){
        if(loadGpuClock(io.core+0x192)&(1u<<31))break;
        IODelay(100);
    }
    write(io.core+0x191, 1u<<31);
    const uint32_t gxAfter=loadGpuClock(io.core+0xd0);
    const bool gxOn=(oobPolls<=100) && !(gxAfter&3u);
    if (gxOn) {
        unsigned gxLvl = 10u, gxBw = 9u;
        PE_parse_boot_argn("nt01-gx-lvl", &gxLvl, sizeof(gxLvl));
        PE_parse_boot_argn("nt01-gx-bw", &gxBw, sizeof(gxBw));
        if (gxLvl < 1u) gxLvl = 1u;
        if (gxLvl > 12u) gxLvl = 12u;
        if (gxBw < 1u) gxBw = 1u;
        if (gxBw > 9u) gxBw = 9u;
        const uint32_t boostVote[4] = {0x41eu, 1u, gxLvl, gxBw};
        for (unsigned j = 14; j < 20; ++j) tableTrace[j] = 0;
        bool boostOk = sendHfiTable(io, boostVote, 4, seq++, 14);
        uint32_t bHdr = tableTrace[15], bErr = tableTrace[17];
        IOLog("NT01_GX_BOOST lvl=%u bw=%u ok=%u hdr=0x%x err=0x%x\n",
              gxLvl, gxBw, unsigned(boostOk), bHdr, bErr);
        if ((!boostOk || bErr) && gxLvl > 10u) {
            const uint32_t fb10[4] = {0x41eu, 1u, 10u, 8u};
            for (unsigned j = 14; j < 20; ++j) tableTrace[j] = 0;
            boostOk = sendHfiTable(io, fb10, 4, seq++, 14);
            bHdr = tableTrace[15]; bErr = tableTrace[17];
            IOLog("NT01_GX_BOOST_FB10 lvl=10 bw=8 ok=%u hdr=0x%x err=0x%x\n",
                  unsigned(boostOk), bHdr, bErr);
        }
        if ((!boostOk || bErr) && gxLvl > 8u) {
            const uint32_t fbVote[4] = {0x41eu, 1u, 8u, 6u};
            for (unsigned j = 14; j < 20; ++j) tableTrace[j] = 0;
            const bool fbOk = sendHfiTable(io, fbVote, 4, seq++, 14);
            IOLog("NT01_GX_BOOST_FB lvl=8 bw=6 ok=%u hdr=0x%x err=0x%x\n",
                  unsigned(fbOk), tableTrace[15], tableTrace[17]);
        }
    }

    IODeviceMemory *gpuDev=gxOn?IODeviceMemory::withRange(0x3d00000, 0x40000):nullptr;
    IOMemoryMap *gpuMap=gpuDev?gpuDev->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    volatile uint32_t *g=gpuMap?reinterpret_cast<volatile uint32_t*>(gpuMap->getVirtualAddress()):nullptr;

    IODeviceMemory *aoDev=gxOn?IODeviceMemory::withRange(0x3d8e000, 0x1000):nullptr;
    IOMemoryMap *aoMap=aoDev?aoDev->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    volatile uint32_t *aoPage=aoMap?reinterpret_cast<volatile uint32_t*>(aoMap->getVirtualAddress()):nullptr;
    volatile uint32_t *aoBusy=aoPage?(aoPage+0xc00/4):nullptr;

    IODeviceMemory *mrcDev=gxOn?IODeviceMemory::withRange(0x3d7d000, 0x1000):nullptr;
    IOMemoryMap *mrcMap=mrcDev?mrcDev->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    volatile uint32_t *mrcPage=mrcMap?reinterpret_cast<volatile uint32_t*>(mrcMap->getVirtualAddress()):nullptr;

    uint32_t rbbm=0xdeadbeefu, st3=0, int0=0, sqe=0, flt=0, gbif=0, trust=0, sc0=0;
    if(g){
        rbbm=loadGpuClock(g+0x210);
        st3=loadGpuClock(g+0x213);
        int0=loadGpuClock(g+0x201);
        sqe=loadGpuClock(g+0x808);
        flt=loadGpuClock(g+0x821);
        gbif=loadGpuClock(g+0x3c45);
        trust=loadGpuClock(g+0x0f400);
        sc0=loadGpuClock(g+0x03c01);
    }
    uint32_t apAvail=0, apRc=0xffffffffu;
    if(gxOn)(void)openCpSmmuAperture(startStore?startStore->bank():0u, apAvail, apRc);
    IOLog("NT01_GX_ON vote=%u/0x%x/0x%x oob=%u gx=0x%x->0x%x rbbm=0x%x st3=0x%x int0=0x%x sqe=0x%x flt=0x%x gbif=0x%x trust=0x%x sc0=0x%x ap=0x%x/0x%x\n",
          unsigned(voteOk), vHdr, vErr, oobPolls, gxBefore, gxAfter, rbbm, st3, int0, sqe, flt, gbif, trust, sc0, apAvail, apRc);
    handshakeObservation[40]=unsigned(voteOk);
    handshakeObservation[41]=gxAfter;
    handshakeObservation[42]=rbbm;
    handshakeObservation[43]=trust;
    handshakeObservation[44]=sc0;
    handshakeObservation[45]=apAvail;
    handshakeObservation[46]=apRc;
    handshakePhase(0x101u);

    NativeAdrenoMemory sqeMem, aqeMem, coldMem, ibMem, scratchMem, ctxqMem;
    uint64_t sqeH=0, aqeH=0, coldH=0, ibH=0, scrH=0, ctxqH=0;
    constexpr uint32_t ctxqGmuVa=0x64000000u;
    uint32_t ctxqMappedVa=0u;
    uint64_t sqeVa=0, aqeVa=0, coldVa=0, ibVa=0, scrVa=0;
    bool cleanTeardown=true;

    IOReturn mapRc=kIOReturnSuccess;
    unsigned mapStep=0;
    auto mapBuf=[&](NativeAdrenoMemory &m, unsigned upper, size_t bytes, const uint8_t *src, size_t srcLen,
                    unsigned perms, uint64_t &vaOut, uint64_t &hOut)->bool{
        mapStep++;
        mapRc=m.allocate(bytes, 36, false, bytes);
        if(mapRc)return false;
        void *ptr=m.mapping()?m.mapping():(m.descriptor()?m.descriptor()->getBytesNoCopy():nullptr);
        if(!ptr){mapRc=kIOReturnNoMemory;return false;}
        memset(ptr, 0, bytes);
        if(src && srcLen && srcLen<=bytes)memcpy(ptr, src, srcLen);
        mapRc=m.publishForDevice(0, bytes, true);
        if(mapRc)return false;
        mapRc=startStore->globalVm()->findAddress(upper, bytes, 4096u, &vaOut);
        if(mapRc)return false;
        mapRc=startStore->globalVm()->map(&m, upper, vaOut, perms, 0, 2, &hOut);
        if(mapRc)return false;
        return true;
    };

    const auto *rel=Nt01GmuRelease::published();
    const bool readyToInit=gxOn && g && aoBusy && startStore && startStore->globalVm() && startGfxTtbr0 &&
       rel && rel->images.sqe.data && rel->images.sqe.size>4u &&
       rel->images.aqe.data && rel->images.aqe.size>4u;
    if(!readyToInit){
        IOLog("NT01_G3C3_SKIP gx=%u g=%u ao=%u st=%u vm=%u ttbr=%u rel=%u sqe=%zu aqe=%zu\n",
              unsigned(gxOn), unsigned(g!=nullptr), unsigned(aoBusy!=nullptr),
              unsigned(startStore!=nullptr), unsigned(startStore && startStore->globalVm()),
              unsigned(startGfxTtbr0!=0), unsigned(rel!=nullptr),
              rel?rel->images.sqe.size:0ul, rel?rel->images.aqe.size:0ul);
    }else{
        const size_t sqePayload=rel->images.sqe.size-4u;
        const size_t aqePayload=rel->images.aqe.size-4u;
        const size_t sqeAlloc=(sqePayload+4095u)&~size_t(4095u);
        const size_t aqeAlloc=(aqePayload+4095u)&~size_t(4095u);
        const unsigned privRx=ArmSmmu4KRead|ArmSmmu4KExecute|ArmSmmu4KPrivileged;
        const unsigned privRw=ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged;
        const unsigned usrRwx=ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KExecute;
        const unsigned usrRw=ArmSmmu4KRead|ArmSmmu4KWrite;

        bool prepOk=mapBuf(sqeMem, 1u, sqeAlloc, rel->images.sqe.data+4u, sqePayload, privRx, sqeVa, sqeH);
        prepOk=prepOk && mapBuf(aqeMem, 1u, aqeAlloc, rel->images.aqe.data+4u, aqePayload, privRx, aqeVa, aqeH);
        prepOk=prepOk && mapBuf(coldMem, 1u, 4096u, nullptr, 0u, privRw, coldVa, coldH);
        prepOk=prepOk && mapBuf(ibMem, 0u, 4096u, nullptr, 0u, usrRwx, ibVa, ibH);
        prepOk=prepOk && mapBuf(scratchMem, 0u, 4096u, nullptr, 0u, usrRw, scrVa, scrH);

        constexpr uint64_t mask49=(UINT64_C(1)<<49)-1u;
        const uint64_t sqeVa49=sqeVa&mask49, aqeVa49=aqeVa&mask49, coldVa49=coldVa&mask49;

        handshakeObservation[40]=unsigned(prepOk);
        handshakeObservation[41]=mapStep;
        handshakeObservation[42]=static_cast<uint32_t>(mapRc);
        handshakePhase(0x102u);
        if(!prepOk){
            IOLog("NT01_G3C3_PREP_FAIL step=%u rc=0x%x op=%u\n", mapStep, mapRc, unsigned(startStore->globalVm()->lastResult().operation));
        }else{
            // Stock SM8650 gen7_start hardware setup
            write(g+0x03c45, 0x00000000u); // GBIF_HALT
            write(g+0x00016, 0x00000000u); // RBBM_GBIF_HALT
            write(g+0x03c03, 0x00071620u); // GBIF_QSB_SIDE0
            write(g+0x03c04, 0x00071620u); // GBIF_QSB_SIDE1
            write(g+0x03c05, 0x00071620u); // GBIF_QSB_SIDE2
            write(g+0x03c06, 0x00071620u); // GBIF_QSB_SIDE3
            write(g+0x00011, 0x02120212u); // RBBM_GBIF_CLIENT_QOS_CNTL
            if(mrcPage)write(mrcPage+0x42c/4, 0x00000033u); // GMU_MRC_GBIF_QOS_CTRL (0x1f50b)

            write(g+0x00e3a, 0x010240e0u); // UCHE_GBIF_GX_CONFIG
            write(g+0x0050b, 0xffffffffu); // RBBM_PERFCTR_GPU_BUSY_MASKED
            write(g+0x00e09, 0xfffff000u); // UCHE_TRAP_BASE_LO
            write(g+0x00e0a, 0x0001ffffu); // UCHE_TRAP_BASE_HI
            write(g+0x00e07, 0xfffff000u); // UCHE_WRITE_THRU_BASE_LO
            write(g+0x00e08, 0x0001ffffu); // UCHE_WRITE_THRU_BASE_HI
            write(g+0x00e0b, 0x01000000u); // UCHE_GMEM_RANGE_MIN_LO
            write(g+0x00e0c, 0x00000000u); // UCHE_GMEM_RANGE_MIN_HI
            write(g+0x00e0d, 0x012fffffu); // UCHE_GMEM_RANGE_MAX_LO (3 MiB GMEM)
            write(g+0x00e0e, 0x00000000u); // UCHE_GMEM_RANGE_MAX_HI
            uint32_t ucheWays = 0x00800000u;
            PE_parse_boot_argn("nt01-uche-ways", &ucheWays, sizeof(ucheWays));
            write(g+0x00e17, ucheWays); // UCHE_CACHE_WAYS
            IOLog("NT01_GPU_UCHE val=0x%x\n", ucheWays);
            {
                unsigned llccMode = 0u;
                PE_parse_boot_argn("nt01-gpu-llcc", &llccMode, sizeof(llccMode));
                if (llccMode) {
                    uint32_t s9a = 0, s9b = 0, s11a = 0, s11b = 0;
                    bool llccOk = (llccMode == 2u);
                    if (llccMode == 1u) {
                        IODeviceMemory *llccDev = IODeviceMemory::withRange(0x25800000ULL, 0x10000ULL);
                        IOMemoryMap *llccMap = llccDev ? llccDev->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
                        if (llccDev) llccDev->release();
                        if (llccMap) {
                            volatile uint32_t *b = reinterpret_cast<volatile uint32_t *>(llccMap->getVirtualAddress());
                            auto actSlice = [&](unsigned sid, uint32_t &before, uint32_t &after) -> bool {
                                const unsigned off = (sid * 0x1000u) / 4u;
                                before = loadGpuClock(b + off + 1u);
                                write(b + off + 0u, 0x3u); // ACT_CTRL: OPCODE_ACTIVATE(1<<1) | ACT_TRIG(1)
                                write(b + off + 0u, 0x2u); // clear ACT_TRIG
                                bool done = false;
                                for (unsigned k = 0; k < 200u; ++k) {
                                    after = loadGpuClock(b + off + 1u);
                                    if ((after & 0x10u) && !(after & 0x2u)) { done = true; break; }
                                    IODelay(1);
                                }
                                write(b + off + 2u, 0x1u); // ACT_CLEAR
                                after = loadGpuClock(b + off + 1u);
                                return done || (after & 0x1u);
                            };
                            const bool ok9 = actSlice(9u, s9a, s9b);
                            const bool ok11 = actSlice(11u, s11a, s11b);
                            llccMap->release();
                            llccOk = ok9 && ok11;
                        }
                    }
                    if (llccOk) {
                        constexpr uint32_t kScid = 9u;
                        const uint32_t cntl1 = (kScid << 25) | (kScid << 20) | (kScid << 15) | (kScid << 10) | (kScid << 5) | kScid;
                        const uint32_t cntl0 = (kScid << 10) | (1u << 8);
                        write(g + 0x03c02, cntl1); // GEN7_GBIF_SCACHE_CNTL1
                        write(g + 0x03c01, cntl0); // GEN7_GBIF_SCACHE_CNTL0
                    }
                    IOLog("NT01_LLCC m=%u ok=%u s9=%x->%x s11=%x->%x\n", llccMode, unsigned(llccOk), s9a, s9b, s11a, s11b);
                }
            }
            write(g+0x00e12, loadGpuClock(g+0x00e12)|0x40000000u); // gen7_start 0x358cc
            write(g+0x00e3c, 0x0006690eu); // UCHE_CMDQ_CONFIG
            write(g+0x00500, 0x00000001u); // RBBM_PERFCTR_CNTL
            write(g+0x008d0, 0x00000000u); // GEN7_CP_PERFCTR_CP_SEL_0 = 0 (PERF_CP_ALWAYS_COUNT)
            write(g+0x08e08, 0x00000016u); // RB_NC_MODE_CNTL
            write(g+0x0b604, 0x00000006u); // TPL1_NC_MODE_CNTL
            write(g+0x0ae02, 0x00000026u); // SP_NC_MODE_CNTL
            write(g+0x08602, 0x00000060u); // GRAS_NC_MODE_CNTL
            write(g+0x00e01, 0x00600000u); // UCHE_MODE_CNTL
            write(g+0x0001f, 0x40cfffffu); // RBBM_INTERFACE_HANG_INT_CNTL
            write(g+0x00e19, 0x00000080u); // UCHE_CLIENT_PF
            write(g+0x0b609, 0x3fe05ff4u);
            write(g+0x0b60a, 0x3fa0ebeeu);
            write(g+0x0b60b, 0x3f5193edu);
            write(g+0x0b60c, 0x3f0243f0u);
            write(aoPage+0xc38/4, 0xff000000u); // GPU_GMU_AO_GPU_CX_BUSY_MASK (0x23b0e)
            write(io.core+0x42, 0x00002604u);   // GMU_CX_GMU_POWER_COUNTER_SELECT_1 (0x1f842)
            write(io.core+0x41, (loadGpuClock(io.core+0x41)&~0xffu)|0x20u); // 0x1f841
            write(io.core+0x40, 0x00000001u);   // GMU_CX_GMU_POWER_COUNTER_ENABLE (0x1f840)
            write(g+0x08e50, 0x00000001u);
            write(g+0x08e28, loadGpuClock(g+0x08e28)|0x00080000u); // RB_CMP_DBG_ECO_CNTL
            write(g+0x0b602, 0x000c0700u); // TPL1_DBG_ECO_CNTL
            write(g+0x0084f, 0x0000000bu); // CP_PROTECT_CNTL
            static constexpr struct { uint32_t reg, start, end, na; } kGen790Prot[48] = {
                {0x850,0x00000,0x004ff,0},{0x851,0x0050b,0x00563,0},{0x852,0x00584,0x006c1,0},{0x853,0x00706,0x00706,0},
                {0x854,0x00720,0x0073f,0},{0x855,0x00760,0x007ff,0},{0x856,0x00800,0x00882,1},{0x857,0x008a0,0x008a8,1},
                {0x858,0x008ab,0x00a40,0},{0x859,0x00900,0x0094d,1},{0x85a,0x0098d,0x00a3f,1},{0x85b,0x00a41,0x00bff,1},
                {0x85c,0x00df0,0x00df1,1},{0x85d,0x00e01,0x00e01,1},{0x85e,0x00e07,0x00e0f,1},{0x85f,0x02840,0x03cc3,1},
                {0x860,0x03cc4,0x05cc3,0},{0x861,0x08630,0x087ff,1},{0x862,0x08e00,0x08e00,1},{0x863,0x08e08,0x08e08,1},
                {0x864,0x08e50,0x08e6f,1},{0x865,0x08e79,0x09100,1},{0x866,0x09624,0x097ff,1},{0x867,0x09b0b,0x09dff,0},
                {0x868,0x09e1a,0x09e1b,1},{0x869,0x09e40,0x09e40,1},{0x86a,0x09e64,0x09e64,1},{0x86b,0x09e70,0x09e71,1},
                {0x86c,0x09e78,0x09fff,1},{0x86d,0x0a630,0x0a7ff,1},{0x86e,0x0ae02,0x0ae02,1},{0x86f,0x0ae50,0x0ae5f,1},
                {0x870,0x0ae66,0x0ae69,1},{0x871,0x0ae6f,0x0ae72,1},{0x872,0x0b602,0x0b607,1},{0x873,0x0ec00,0x0fbff,1},
                {0x874,0x0fc00,0x11bff,0},{0x875,0x18400,0x1857f,0},{0x876,0x18580,0x1a57f,1},{0x877,0x1a580,0x1c57f,1},
                {0x878,0x1c580,0x1e57f,1},{0x879,0x1f400,0x1f843,1},{0x87a,0x1f844,0x1f8b7,0},{0x87b,0x1f87f,0x1f8a2,1},
                {0x87c,0x1f8b8,0x218b7,1},{0x87d,0x27800,0x2787f,1},{0x87e,0x27880,0x27c01,0},{0x87f,0x27c02,0x27c02,1}
            };
            for(unsigned i=0;i<48u;++i){
                const uint32_t v=(kGen790Prot[i].start&0x3ffffu)|(((kGen790Prot[i].end-kGen790Prot[i].start)&0x1fffu)<<18)|(kGen790Prot[i].na<<31);
                write(g+kGen790Prot[i].reg, v);
            }
            write(g+0x00844, 0x0000006fu); // CP_APRIV_CNTL
            write(g+0x00ad0, 0x0000000fu); // CP_BV_APRIV_CNTL
            write(g+0x00b31, 0x0000000fu); // CP_LPAC_APRIV_CNTL
            write(g+0x00b78, 0x00000001u); // CP_AQE_APRIV_CNTL
            write(g+0x0f803, 0x00000000u); // RBBM_SECVID_TSB_CNTL
            write(g+0x0f800, 0xf0000000u); // RBBM_SECVID_TSB_TRUSTED_BASE_LO (kgsl 0x35d78)
            write(g+0x0f801, 0x00000000u); // RBBM_SECVID_TSB_TRUSTED_BASE_HI
            write(g+0x0f802, 0x10000000u); // RBBM_SECVID_TSB_TRUSTED_SIZE
            write(aoPage+0xc24/4, 0x00020202u); // GPU_GMU_AO_GMU_CGC_MODE_CNTL (0x23b09)
            write(aoPage+0xc28/4, 0x00010111u); // GPU_GMU_AO_GMU_CGC_DELAY_CNTL (0x23b0a)
            write(aoPage+0xc2c/4, 0x00005555u); // GPU_GMU_AO_GMU_CGC_HYST_CNTL (0x23b0b)
            write(g+0x000ad, 0x00000001u);      // RBBM_CLOCK_CNTL_GLOBAL
            write(g+0x0011e, 0x00000001u);      // RBBM_CGC_GLOBAL_LOAD_CMD
            write(g+0x0011f, 0x00000001u);      // RBBM_CGC_P2S_TRIG_CMD
            bool cgcOk=false;
            for(unsigned i=0;i<100u;++i){
                if(loadGpuClock(g+0x00122)&1u){cgcOk=true;break;}
                IODelay(100);
            }
            write(g+0x000ad, 0x00000000u);      // RBBM_CLOCK_CNTL_GLOBAL = 0
            write(g+0x00038, 0x00000000u); // RBBM_INT_0_MASK

            auto *coldPage=reinterpret_cast<nt01power::ColdPage*>(coldMem.descriptor()->getBytesNoCopy());
            const bool capOk=coldPage && nt01power::capture(0x43051401u, *coldPage, [&](uint32_t off, uint32_t &val){
                if(off>=0x10000u)return false;
                val=loadGpuClock(g+off);
                return true;
            });
            if(capOk)(void)coldMem.publishForDevice(0, 4096u, true);

            write(g+0x00830, uint32_t(sqeVa49));
            write(g+0x00831, uint32_t(sqeVa49>>32));
            write(g+0x00b70, uint32_t(aqeVa49));
            write(g+0x00b71, uint32_t(aqeVa49>>32));
            write(g+0x00b72, uint32_t(aqeVa49));
            write(g+0x00b73, uint32_t(aqeVa49>>32));
            (void)startStore->globalVm()->invalidateTlb();
            write(g+0x00908, 0u);
            volatile uint32_t *smmuLive=__atomic_load_n(&::Nt01GfxOwner::irqRegs, __ATOMIC_ACQUIRE);
            const uint32_t preRbbm=loadGpuClock(g+0x00210);
            const uint32_t preInt0=loadGpuClock(g+0x00201);
            const uint32_t preCpInt=loadGpuClock(g+0x00823);
            const uint32_t preSqePc=loadGpuClock(g+0x00909);
            const uint32_t preBusy=loadGpuClock(aoBusy+0x30/4);
            const uint32_t smr1=smmuLive?loadGpuClock(smmuLive+0x800/4+1):0u;
            const uint32_t s2cr1=smmuLive?loadGpuClock(smmuLive+0xc00/4+1):0u;
            const uint32_t smr2=smmuLive?loadGpuClock(smmuLive+0x800/4+2):0u;
            const uint32_t s2cr2=smmuLive?loadGpuClock(smmuLive+0xc00/4+2):0u;
            IOLog("NT01_PRE_CPINIT sqe=0x%llx aqe=0x%llx cold=0x%llx busy=0x%x rbbm=0x%x int0=0x%x cpint=0x%x pc=0x%x cap=%u cgc=%u smr1=0x%x s2cr1=0x%x smr2=0x%x s2cr2=0x%x\n",
                  static_cast<unsigned long long>(sqeVa49),
                  static_cast<unsigned long long>(aqeVa49),
                  static_cast<unsigned long long>(coldVa49),
                  preBusy, preRbbm, preInt0, preCpInt, preSqePc, unsigned(capOk), unsigned(cgcOk),
                  smr1, s2cr1, smr2, s2cr2);
            IOSleep(60);
            handshakeObservation[40]=unsigned(capOk);
            handshakeObservation[41]=unsigned(cgcOk);
            handshakeObservation[42]=unsigned(mrcPage!=nullptr);
            handshakePhase(0x103u);

            uint32_t cpInit[10]{};
            bool cpOk=false;
            uint32_t cHdr=0, cErr=0, busy=0xffffffffu;
            if(capOk && nt01cp::init(0x43051401u, false, {coldVa49, 4096u}, cpInit)){
                uint32_t rawInit[11]{};
                rawInit[0]=(11u<<8)|0x83u;
                for(unsigned i=0;i<10u;++i)rawInit[1u+i]=cpInit[i];
                for(unsigned j=14;j<20;++j)tableTrace[j]=0;
                handshakePhase(0x104u);
                cpOk=sendHfiTable(io, rawInit, 11u, seq++, 14u);
                cHdr=tableTrace[15]; cErr=tableTrace[17];
                handshakeObservation[40]=unsigned(cpOk);
                handshakeObservation[41]=cHdr;
                handshakeObservation[42]=cErr;
                handshakePhase(0x1041u);
                if(cpOk){
                    for(unsigned i=0;i<2000u;++i){
                        busy=loadGpuClock(aoBusy+0x30/4);
                        write(g+0x00908, 0u);
                        handshakeObservation[40]=busy;
                        handshakeObservation[41]=loadGpuClock(g+0x00210);
                        handshakeObservation[42]=loadGpuClock(g+0x00201);
                        handshakeObservation[43]=loadGpuClock(g+0x00909);
                        handshakeObservation[44]=loadGpuClock(g+0x00823);
                        handshakeObservation[45]=loadGpuClock(g+0x00821);
                        handshakeObservation[46]=smmuLive?loadGpuClock(smmuLive+(0x20000+0x58)/4):0u;
                        handshakeObservation[47]=smmuLive?loadGpuClock(smmuLive+0x48/4):0u;
                        handshakePhase(0x20000000u|i);
                        if(!(busy&0x800000u))break;
                        IODelay(i<32u ? 1u : 100u);
                    }
                }else{
                    busy=loadGpuClock(aoBusy+0x30/4);
                }
                handshakeObservation[43]=busy;
                handshakePhase(0x1042u);
            }
            uint32_t trustBefore=loadGpuClock(g+0x0f400), trustAfter=trustBefore;
            bool zapOk=false, secOk=false;
            uint32_t zapStage=0, secHdr=0, secErr=0, secBusy=0xffffffffu;
            int32_t zapInitRc=-999, zapMemRc=-999, zapAuthRc=-999;
            if(cpOk && !(busy&0x800000u)){
                zapOk=loadZapShader(zapStage, zapInitRc, zapMemRc, zapAuthRc);
                if(zapOk){
                    const uint32_t secPkt[3]={(3u<<8)|0x83u, 0x70e60001u, 0x00000000u};
                    for(unsigned j=14;j<20;++j)tableTrace[j]=0;
                    secOk=sendHfiTable(io, secPkt, 3u, seq++, 14u);
                    secHdr=tableTrace[15]; secErr=tableTrace[17];
                    if(secOk){
                        for(unsigned i=0;i<2000u;++i){
                            secBusy=loadGpuClock(aoBusy+0x30/4);
                            if(!(secBusy&0x800000u))break;
                            IODelay(100);
                        }
                    }
                    trustAfter=loadGpuClock(g+0x0f400);
                }else if(trustBefore!=0u){
                    write(g+0x0f400, 0u);
                    trustAfter=loadGpuClock(g+0x0f400);
                }
            }
            IOLog("NT01_ZAP ok=%u st=%u init=%d mem=%d auth=%d sec=%u/0x%x/0x%x sbusy=0x%x trust=0x%x->0x%x\n",
                  unsigned(zapOk), zapStage, zapInitRc, zapMemRc, zapAuthRc,
                  unsigned(secOk), secHdr, secErr, secBusy, trustBefore, trustAfter);
            IOSleep(40);
            write(g+0x00908, 0u);
            const uint32_t sqePc=loadGpuClock(g+0x00909);
            const uint32_t cpInt=loadGpuClock(g+0x00823);
            const uint32_t cpProt=loadGpuClock(g+0x00824);
            const uint32_t cpRbbm=loadGpuClock(g+0x00210);
            const uint32_t cpSt3=loadGpuClock(g+0x00213);
            const uint32_t cpSqe=loadGpuClock(g+0x00808);
            volatile uint32_t *smmu=__atomic_load_n(&::Nt01GfxOwner::irqRegs, __ATOMIC_ACQUIRE);
            const uint32_t smmuF=__atomic_load_n(&::Nt01GfxOwner::faults, __ATOMIC_ACQUIRE);
            const uint32_t smmuFsr=smmu?loadGpuClock(smmu+(0x20000+0x58)/4):0u;
            handshakeObservation[40]=unsigned(cpOk);
            handshakeObservation[41]=busy;
            handshakeObservation[42]=cpRbbm;
            handshakeObservation[43]=cpSqe;
            handshakeObservation[44]=cpInt;
            handshakeObservation[45]=sqePc;
            handshakeObservation[46]=smmuFsr;
            handshakeObservation[47]=smmuF;
            handshakePhase(0x105u);
            IOLog("NT01_CP_INIT cap=%u cgc=%u mrc=%u ok=%u/0x%x/0x%x busy=0x%x rbbm=0x%x st3=0x%x sqe=0x%x pc=0x%x flt=0x%x cpint=0x%x prot=0x%x int0=0x%x trust=0x%x->0x%x\n",
                  unsigned(capOk), unsigned(cgcOk), unsigned(mrcPage!=nullptr), unsigned(cpOk), cHdr, cErr, busy,
                  cpRbbm, cpSt3, cpSqe, sqePc,
                  loadGpuClock(g+0x821), cpInt, cpProt, loadGpuClock(g+0x201), trustBefore, trustAfter);
            IOSleep(40);
            {
                const uint32_t bvRptr=loadGpuClock(g+0x00a66);
                const uint32_t bvErr=loadGpuClock(g+0x00a61);
                const uint32_t bvRpaLo=loadGpuClock(g+0x00a98), bvRpaHi=loadGpuClock(g+0x00a99);
                write(g+0x00a87, 0u); const uint32_t bvPc=loadGpuClock(g+0x00a88);
                write(g+0x00a87, 1u); const uint32_t bvHdr=loadGpuClock(g+0x00a88);
                write(g+0x00b29, 0u); const uint32_t lpPc=loadGpuClock(g+0x00b2a);
                const uint32_t lpRptr=loadGpuClock(g+0x00b06), lpWptr=loadGpuClock(g+0x00b07);
                write(g+0x00ba8, 0u); const uint32_t aq0Pc=loadGpuClock(g+0x00bac);
                write(g+0x00ba9, 0u); const uint32_t aq1Pc=loadGpuClock(g+0x00bad);
                const uint32_t brRptr=loadGpuClock(g+0x00806), brWptr=loadGpuClock(g+0x00807);
                IOLog("NT01_CP_BV rb=%u/%u bvrp=%u bverr=0x%x bvpc=0x%x bvhdr=0x%x bvrpa=0x%x_%08x lprb=%u/%u lppc=0x%x aq=0x%x/0x%x\n",
                      brRptr, brWptr, bvRptr, bvErr, bvPc, bvHdr, bvRpaHi, bvRpaLo, lpRptr, lpWptr, lpPc, aq0Pc, aq1Pc);
            }
            {
                uint64_t smmuFar=0ull;
                uint32_t smmuSyn0=0u;
                if(smmu && (smmuFsr & ~0x600u)){
                    smmuFar=*reinterpret_cast<const volatile uint64_t*>(smmu+(0x20000+0x60)/4);
                    smmuSyn0=loadGpuClock(smmu+(0x20000+0x68)/4);
                }
                IOLog("NT01_CP_SMMU f=%u fsr=0x%x far=0x%llx syn0=0x%x sqeVa=0x%llx coldVa=0x%llx\n",
                      smmuF, smmuFsr, static_cast<unsigned long long>(smmuFar), smmuSyn0,
                      static_cast<unsigned long long>(sqeVa49), static_cast<unsigned long long>(coldVa49));
            }
            if(busy&0x800000u){
                bool dummy=false;
                (void)drainHfiMsgq(io, 1u, 1u, dummy);
            }
            handshakePhase(0x106u);

            uint64_t sop=0, eop=0;
            const bool hasSlots=startStore->slots(1u, sop, eop);
            sop&=mask49; eop&=mask49;
            bool regOk=false, ptrOk=false;
            uint32_t rHdr=0, rErr=0, pHdr=0, pErr=0;
            if(cpOk && !(busy&0x800000u) && hasSlots){
                IOReturn cqRc=ctxqMem.allocate(4096u, 36, false, 4096u);
                if(cqRc==kIOReturnSuccess){
                    auto *cqPtr=reinterpret_cast<uint32_t*>(ctxqMem.descriptor()->getBytesNoCopy());
                    if(cqPtr){
                        bzero(cqPtr, 4096u);
                        cqPtr[1]=ctxqGmuVa+0x30u;
                        cqPtr[2]=(4096u-0x30u)/4u;
                        cqRc=ctxqMem.publishForDevice(0, 4096u, true);
                        if(cqRc==kIOReturnSuccess){
                            constexpr unsigned gmuPerm=ArmSmmu4KRead|ArmSmmu4KWrite|ArmSmmu4KPrivileged;
                            cqRc=Nt01GmuMapping::vm.map(&ctxqMem, 0, ctxqGmuVa, gmuPerm, 0, 2, &ctxqH);
                            if(cqRc==kIOReturnSuccess && ctxqH)ctxqMappedVa=ctxqGmuVa;
                        }
                    }else{
                        cqRc=kIOReturnNoMemory;
                    }
                }
                if(!ctxqMappedVa){
                    IOLog("NT01_CTXQ_FAIL rc=0x%x\n", cqRc);
                }
                const uint32_t regCtx[7]={0x780u, 1u, 1u<<5, uint32_t(startGfxTtbr0), uint32_t(startGfxTtbr0>>32), 1u, startStore->bank()};
                for(unsigned j=14;j<20;++j)tableTrace[j]=0;
                regOk=ctxqMappedVa && sendHfiTable(io, regCtx, 7u, seq++, 14u);
                rHdr=tableTrace[15]; rErr=tableTrace[17];
                if(regOk){
                    const uint32_t ptrCtx[10]={0xa86u, 1u, uint32_t(sop), uint32_t(sop>>32), uint32_t(eop), uint32_t(eop>>32), 0u, 0u, 0u, ctxqMappedVa};
                    for(unsigned j=14;j<20;++j)tableTrace[j]=0;
                    ptrOk=sendHfiTable(io, ptrCtx, 10u, seq++, 14u);
                    pHdr=tableTrace[15]; pErr=tableTrace[17];
                }
                IOLog("NT01_HWSCHED_CTX reg=%u/0x%x/0x%x ptr=%u/0x%x/0x%x ctxq=0x%x sop=0x%llx eop=0x%llx ttbr=0x%llx\n",
                      unsigned(regOk), rHdr, rErr, unsigned(ptrOk), pHdr, pErr, ctxqMappedVa,
                      static_cast<unsigned long long>(sop),
                      static_cast<unsigned long long>(eop),
                      static_cast<unsigned long long>(startGfxTtbr0));
                handshakeObservation[40]=unsigned(regOk);
                handshakeObservation[41]=unsigned(ptrOk);
                handshakeObservation[42]=rErr;
                handshakeObservation[43]=pErr;
                handshakePhase(0x107u);
            }

            if(regOk && ptrOk){
                auto *scr=reinterpret_cast<volatile uint32_t*>(scratchMem.descriptor()->getBytesNoCopy());
                auto *ib=reinterpret_cast<uint32_t*>(ibMem.descriptor()->getBytesNoCopy());
                scr[0]=0x11223344u; scr[1]=0xcafebabeu;
                (void)scratchMem.publishForDevice(0, 4096u, true);
                uint32_t ibWords[4]{};
                const bool buildOk=nt01cp::scratch(0x43051401u, {scrVa, 4096u}, 0x11223344u, 0x5a750001u, ibWords);
                if(buildOk){
                    for(unsigned i=0;i<4u;++i)ib[i]=ibWords[i];
                    (void)ibMem.publishForDevice(0, 4096u, true);
                    (void)startStore->globalVm()->invalidateTlb();
                }
                const uint32_t ibPkt[11]={0xb82u, 1u, 1u<<5, 1u, 0u, 0u, 1u, 0u, uint32_t(ibVa), uint32_t(ibVa>>32), 16u};
                handshakePhase(0x108u);
                const bool sent=buildOk && sendHfiContextQueue(io, ctxqMem, ibPkt, 11u, seq++);
                bool sawRetire=false;
                uint32_t retiredTs=0, obs=0, can=0;
                if(sent){
                    for(unsigned poll=0;poll<5000u;++poll){
                        (void)drainHfiMsgq(io, 1u, 1u, sawRetire);
                        (void)startStore->retired(1u, retiredTs);
                        if(!scratchMem.acquireDeviceWrites(0, 4096u)){
                            obs=scr[0]; can=scr[1];
                        }
                        if(sawRetire && retiredTs==1u && obs==0x5a750001u)break;
                        IODelay(100);
                    }
                }
                uint32_t ctxqRd=0, ctxqWr=0;
                if(ctxqMem.descriptor() && !ctxqMem.acquireDeviceWrites(0, 4096u)){
                    auto cq=static_cast<const volatile uint32_t*>(ctxqMem.descriptor()->getBytesNoCopy());
                    if(cq){ctxqRd=cq[5]; ctxqWr=cq[6];}
                }
                const uint32_t pmRbbm=loadGpuClock(g+0x210);
                const uint32_t pmCpInt=loadGpuClock(g+0x823);
                handshakeObservation[40]=unsigned(sawRetire);
                handshakeObservation[41]=retiredTs;
                handshakeObservation[42]=obs;
                handshakeObservation[43]=can;
                handshakeObservation[44]=ctxqRd;
                handshakeObservation[45]=ctxqWr;
                handshakeObservation[46]=pmRbbm;
                handshakeObservation[47]=pmCpInt;
                handshakePhase(0x109u);
                IOLog("NT01_PM4_FENCE sent=%u retire=%u ts=%u obs=0x%x can=0x%x cq=%u/%u rbbm=0x%x st3=0x%x sqe=0x%x flt=0x%x int0=0x%x\n",
                      unsigned(sent), unsigned(sawRetire), retiredTs, obs, can, ctxqRd, ctxqWr,
                      pmRbbm, loadGpuClock(g+0x213), loadGpuClock(g+0x808),
                      loadGpuClock(g+0x821), loadGpuClock(g+0x201));
                {
                    volatile uint32_t *smmu2=__atomic_load_n(&::Nt01GfxOwner::irqRegs, __ATOMIC_ACQUIRE);
                    const uint32_t smmuF2=__atomic_load_n(&::Nt01GfxOwner::faults, __ATOMIC_ACQUIRE);
                    const uint32_t smmuFsr2=smmu2?loadGpuClock(smmu2+(0x20000+0x58)/4):0u;
                    uint64_t smmuFar2=0ull;
                    uint32_t smmuSyn02=0u;
                    if(smmu2 && (smmuFsr2 & ~0x600u)){
                        smmuFar2=*reinterpret_cast<const volatile uint64_t*>(smmu2+(0x20000+0x60)/4);
                        smmuSyn02=loadGpuClock(smmu2+(0x20000+0x68)/4);
                    }
                    IOLog("NT01_PM4_SMMU f=%u fsr=0x%x far=0x%llx syn0=0x%x ibVa=0x%llx scrVa=0x%llx cpint=0x%x\n",
                          smmuF2, smmuFsr2, static_cast<unsigned long long>(smmuFar2), smmuSyn02,
                          static_cast<unsigned long long>(ibVa), static_cast<unsigned long long>(scrVa), pmCpInt);
                }
                if(sawRetire && retiredTs==1u && obs==0x5a750001u){
                    nt01StartPersistentGpuService(io, g, aoPage, seq);
                }
                IOSleep(60);
            }
        }
    }

    if(gxOn){
        bool dummy=false;
        (void)drainHfiMsgq(io, 1u, 1u, dummy);
        const uint32_t gxOff[4]={0x41eu, 0u, 0u, 0u};
        for(unsigned j=14;j<20;++j)tableTrace[j]=0;
        const bool voteOff=sendHfiTable(io, gxOff, 4u, seq++, 14u);
        write(io.core+0x194, 1u<<31);
        for(unsigned i=0;i<1000u;++i){
            if((loadGpuClock(io.core+0xd0)&3u)!=0u)break;
            IODelay(100);
        }
        const uint32_t gxAfterOff=loadGpuClock(io.core+0xd0);
        cleanTeardown=((gxAfterOff&3u)!=0u);
        IOLog("NT01_GX_OFF vote0=%u gx=0x%x\n", unsigned(voteOff), gxAfterOff);
        handshakePhase(0x10au);
    }

    if(mrcMap)mrcMap->release();
    if(mrcDev)mrcDev->release();
    if(aoMap)aoMap->release();
    if(aoDev)aoDev->release();
    if(gpuMap)gpuMap->release();
    if(gpuDev)gpuDev->release();

    if(cleanTeardown && ctxqH)(void)Nt01GmuMapping::vm.unmap(ctxqH);
    if(cleanTeardown && ctxqMem.backed())(void)ctxqMem.release();
    if(cleanTeardown && startStore && startStore->globalVm()){
        if(scrH)(void)startStore->globalVm()->unmap(scrH);
        if(ibH)(void)startStore->globalVm()->unmap(ibH);
        if(coldH)(void)startStore->globalVm()->unmap(coldH);
        if(aqeH)(void)startStore->globalVm()->unmap(aqeH);
        if(sqeH)(void)startStore->globalVm()->unmap(sqeH);
        if(scratchMem.backed())(void)scratchMem.release();
        if(ibMem.backed())(void)ibMem.release();
        if(coldMem.backed())(void)coldMem.release();
        if(aqeMem.backed())(void)aqeMem.release();
        if(sqeMem.backed())(void)sqeMem.release();
    }
}
static void captureStart(HandshakeIO &io,unsigned seq){
    auto mem=activeHfiQueue;
    if(!mem || mem->acquireDeviceWrites(0,12288))return;
    auto w=static_cast<volatile uint32_t*>(mem->descriptor()->getBytesNoCopy());
    auto cmd=w+6,msg=w+18,cr=w+848/4;
    unsigned wr=cmd[11],rd=msg[10];if(wr!=cmd[10] || rd!=msg[11] || (wr|rd)&3 || wr>=1024 || rd>=1024)return;
    const unsigned sent=(seq<<20)|0x10a;
    cr[wr]=sent;for(unsigned i=1;i<4;i++)cr[(wr+i)&1023]=0xfafafafau;
    __asm__ volatile("dmb oshst":::"memory");cmd[11]=(wr+4)&1023;
    if(mem->publishForDevice(0,8192,true))return;
    coreTrace[41]=sent;__asm__ volatile("dsb sy":::"memory");write(io.core+0x194,1);
    Nt01StartQueue<HandshakeIO,NativeAdrenoMemory> queue(io,*mem,w,(wr+4)&1023);
    auto resolve=[&](const GmuStartPump::Packet &p,GmuStartReply::DualScratch &lease){
        if(!coreTrace[44]){
            coreTrace[42]=(msg[11]-msg[10])&1023;coreTrace[43]=cmd[10];coreTrace[44]=p.size;
            for(unsigned i=0;i<p.size;i++)coreTrace[45+i]=p.words[i];
        }
        if(!startPool || p.size!=11)return false;
        nt01gfx::ScratchRequest req{p.words[1],p.words[5],p.words[7],p.words[9],p.words[10],p.words[4]};
        nt01gfx::ScratchReply grant{};
        if(req.kind==16 && startCmdBuf && startCmdBuf->reply(req,grant)){
            lease={0,grant.gmuVa,false,true,false,true};
            pumpEvidence[0]=1;pumpEvidence[2]=0;pumpEvidence[3]=0;
            pumpEvidence[4]=grant.gmuVa;pumpEvidence[5]=grant.hostHandle;publishStartPump();
            IOLog("NT01_HFI_ALLOC cmd k=16 h=%u fl=0x%x sz=%u gmu=0x%x\n", req.firmwareHandle, req.flags, req.bytes, grant.gmuVa);
            return true;
        }
        if(startPool->respond(req,grant)==nt01gfx::PoolResult::ready && grant.hostHandle==req.firmwareHandle){
            lease={grant.gpuVa,grant.gmuVa,true,true,true,true};
            pumpEvidence[0]=1;pumpEvidence[2]=grant.gpuVa;pumpEvidence[3]=grant.gpuVa>>32;
            pumpEvidence[4]=grant.gmuVa;pumpEvidence[5]=grant.hostHandle;publishStartPump();
            IOLog("NT01_HFI_ALLOC pool k=%u h=%u fl=0x%x sz=%u gpu=0x%llx gmu=0x%x\n",
                  req.kind, req.firmwareHandle, req.flags, req.bytes,
                  static_cast<unsigned long long>(grant.gpuVa), grant.gmuVa);
            return true;
        }
        if(!startDynPool || !startDynPool->grant(req.kind, req.firmwareHandle, req.flags, req.bytes, req.align, lease))return false;
        pumpEvidence[0]=1;pumpEvidence[2]=uint32_t(lease.gpuVa);pumpEvidence[3]=uint32_t(lease.gpuVa>>32);
        pumpEvidence[4]=lease.gmuVa;pumpEvidence[5]=req.firmwareHandle;publishStartPump();
        return true;
    };
    auto r=GmuStartPump::run(queue,sent,seq+1,resolve);
    if(queue.broken)r.stop=GmuStartPump::Stop::Transport;
    pumpEvidence[0]=2;pumpEvidence[1]=r.header;pumpEvidence[6]=r.replies;pumpEvidence[7]=unsigned(r.stop);
    for(unsigned i=0;i<11 && i<r.last.size;i++)pumpEvidence[8+i]=r.last.words[i];
    pumpEvidence[19]=r.last.size;publishStartPump();
    for(unsigned i=0;i<3;i++)for(unsigned k=0;k<6;k++){coreTrace[2+12*i+2*k]=otherLeaves[i][k];coreTrace[3+12*i+2*k]=otherLeaves[i][k]>>32;}
    coreTrace[38]=r.kinds[0];coreTrace[39]=r.kinds[1];
    coreTrace[61]=r.stop==GmuStartPump::Stop::Started;coreTrace[62]=r.replies;coreTrace[63]=unsigned(r.stop);
    IOLog("NT01_HFI_START stop=%u rep=%u ack=%u hdr=0x%x last_sz=%u w0=0x%x w1=0x%x w2=0x%x\n",
          unsigned(r.stop), r.replies, unsigned(r.stop==GmuStartPump::Stop::Started),
          r.header, r.last.size, r.last.words[0], r.last.words[1], r.last.words[2]);
    if(r.stop!=GmuStartPump::Stop::Started){
        IOLog("NT01_HFI_LAST w3=0x%x w4=0x%x w5=0x%x w6=0x%x w7=0x%x w8=0x%x w9=0x%x w10=0x%x\n",
              r.last.words[3], r.last.words[4], r.last.words[5], r.last.words[6],
              r.last.words[7], r.last.words[8], r.last.words[9], r.last.words[10]);
    }
    if(r.stop==GmuStartPump::Stop::Started){
        probeGxAndHwsched(io, seq+1u+r.replies);
    }
}
// First cold hwsched request in the board's KGSL: GET_VALUE(GMU_WARMBOOT).
static void requestWarmboot(HandshakeIO &io){
    auto s=handshakeObservation;auto mem=activeHfiQueue;
    if(!mem || !mem->descriptor() || mem->descriptor()->getLength()!=18*4096)return;
    auto w=static_cast<volatile uint32_t*>(mem->descriptor()->getBytesNoCopy());
    if(!w || mem->acquireDeviceWrites(0,8192))return;
    volatile uint32_t *cmd=w+6,*msg=w+18,*cmdRing=w+848/4,*replyRing=w+(848+4096)/4;
    s[29]=0x10030cu;s[30]=1;
    if(cmd[0]!=1 || msg[0]!=1 || cmd[3]!=1024 || msg[3]!=1024 || cmd[10] || cmd[11] || msg[10] || msg[11])return;
    cmdRing[0]=s[29];cmdRing[1]=125;cmdRing[2]=0;cmdRing[3]=0xfafafafa;
    __asm__ volatile("dmb oshst":::"memory");cmd[11]=4;
    if(mem->publishForDevice(0,4096,true))return;
    __asm__ volatile("dsb sy":::"memory");write(io.core+0x194,1);s[30]=2;
    uint64_t start=boardTicks();
    do{s[31]=loadGpuClock(io.core+0x192);if((s[31]&1)||io.fatal())break;IODelay(5);}while(boardTicks()-start<19200000);
    if(!(s[31]&1))return;
    write(io.core+0x191,1);s[30]=3;
    if(mem->acquireDeviceWrites(0,8192))return;
    const unsigned rd=msg[10],wr=msg[11];s[34]=cmd[10];s[35]=wr;
    if(rd || wr<4 || wr>=1024 || (wr&3))return;
    for(unsigned i=0;i<4;i++)s[39+i]=replyRing[i];
    unsigned size=(s[39]>>8)&255,type=(s[39]>>16)&15;
    if(size<4 || ((size+3)&~3u)!=wr || type!=1 || s[40]!=s[29] || s[34]!=4)return;
    msg[10]=wr;
    if(mem->publishForDevice(0,4096,true))return;
    s[30]=4;s[43]=wr;
    if(s[41]!=1 || s[42] || !activeWarmbootScratch || cmd[11]!=4 || wr!=4)return;
    const unsigned h=(2u<<20)|(5u<<8)|154u;
    cmdRing[4]=h;cmdRing[5]=0;cmdRing[6]=0;cmdRing[7]=activeWarmbootScratch;cmdRing[8]=4096;
    for(unsigned i=9;i<12;i++)cmdRing[i]=0xfafafafa;
    __asm__ volatile("dmb oshst":::"memory");cmd[11]=12;
    if(mem->publishForDevice(0,4096,true))return;
    __asm__ volatile("dsb sy":::"memory");write(io.core+0x194,1);s[51]=1;
    start=boardTicks();
    do{if((loadGpuClock(io.core+0x192)&1)||io.fatal())break;IODelay(5);}while(boardTicks()-start<19200000);
    if(!(loadGpuClock(io.core+0x192)&1))return;
    write(io.core+0x191,1);
    if(mem->acquireDeviceWrites(0,8192) || cmd[10]!=12 || msg[10]!=4 || msg[11]!=8)return;
    for(unsigned i=0;i<3;i++)s[52+i]=replyRing[4+i];
    unsigned n=(s[52]>>8)&255;s[55]=n==4?replyRing[7]:0;
    if(((s[52]>>16)&15)!=1 || (n!=3 && n!=4) || s[53]!=h)return;
    msg[10]=8;if(mem->publishForDevice(0,4096,true))return;s[51]=2;
    if(s[54] || s[55])return;
    nt01_hfi_cnoc(tableTrace+1);
    publishHfiTables(1);
    bool perf=sendHfiTable(io,nt01hfitables::perf,52,3,6);publishHfiTables(perf?2:11);if(!perf)return;
    uint32_t bw[160];
    nt01hfitables::Cn0 cn{tableTrace[1],tableTrace[2],tableTrace[3],tableTrace[4],tableTrace[5]};
    if(!nt01hfitables::bandwidth(cn,bw)){publishHfiTables(12);return;}
    bool accepted=sendHfiTable(io,bw,160,4,10);publishHfiTables(accepted?3:13);
    if(!accepted)return;
    // Our diagnostic owner has no AOP mailbox client or ACD configuration.
    // KGSL first boot leaves BCL disabled until GX and the signed shader complete.
    static constexpr unsigned ids[]={1,16};
    unsigned noIfpc=0u;
    PE_parse_boot_argn("nt01-no-ifpc",&noIfpc,sizeof(noIfpc));
    uint32_t featureReplies[4][4]{};
    unsigned done=0;
    for(unsigned i=0;i<2;i++){
        if(i==0 && noIfpc==2u){
            featureReplies[0][0]=0xdead0001u;
            ++done;
            continue;
        }
        const uint32_t enableVal=(i==0 && noIfpc==1u)?0u:1u;
        uint32_t packet[]={0x40b,ids[i],enableVal,0u};
        for(unsigned j=14;j<20;j++)tableTrace[j]=0;
        bool ok=sendHfiTable(io,packet,4,5+i,14);
        for(unsigned j=0;j<3;j++)featureReplies[i][j]=tableTrace[14+j];
        featureReplies[i][3]=tableTrace[17]|(tableTrace[19]<<16);
        if(!ok || tableTrace[19])break;++done;
    }
    IOLog("NT01_GMU_FEAT no_ifpc=%u done=%u r0=0x%x/0x%x r1=0x%x/0x%x\n",
          noIfpc, done, featureReplies[0][0], featureReplies[0][3], featureReplies[1][0], featureReplies[1][3]);
    for(unsigned i=0;i<4;i++)for(unsigned j=0;j<4;j++)tableTrace[1+4*i+j]=featureReplies[i][j];
    tableTrace[17]=done;tableTrace[18]=accepted;tableTrace[19]=2;
    publishHfiTables(0x100+done);
    if(done!=2)return;
    uint32_t featureSnapshot[20];memcpy(featureSnapshot,tableTrace,sizeof(featureSnapshot));
    static constexpr uint32_t bail[]={0x40b,17,1,0},core[]={0x20e,0},context[]={0x30c,121,0};
    const uint32_t *msgList[]={bail,core,context};const unsigned counts[]={4,2,3};
    coreTrace[0]=1;
    for(unsigned i=0;i<3;i++){
        for(unsigned j=14;j<20;j++)tableTrace[j]=0;
        bool ok=sendHfiTable(io,msgList[i],counts[i],7+i,14,i==2);
        unsigned at=2+5*i;
        for(unsigned j=0;j<4;j++)coreTrace[at+j]=tableTrace[14+j];
        coreTrace[at+4]=tableTrace[19];
        if(!ok || tableTrace[19] || (i==2 && (tableTrace[17]>1 || ((tableTrace[15]>>8)&255)!=4)))break;
        coreTrace[1]=i+1;
    }
    if(coreTrace[1]==3 && coreTrace[17]){
        static constexpr uint32_t bin[]={0x40d,117,1,0x2710f}, aqe[]={0x40b,29,1,0};
        const uint32_t *messages[]={bin, aqe};
        unsigned next=10;
        for(unsigned i=0;i<2;i++){
            for(unsigned j=14;j<20;j++)tableTrace[j]=0;
            bool ok=sendHfiTable(io,messages[i],4,next++,14);
            unsigned at=21+5*i;for(unsigned j=0;j<4;j++)coreTrace[at+j]=tableTrace[14+j];
            coreTrace[at+4]=tableTrace[19];
            if(!ok || tableTrace[19])break;
            coreTrace[19]|=1u<<i;
        }
        if(coreTrace[19]==3u){
            Nt01Hwsched::gHwPreemptActive=false;
            unsigned hwPreemptVal=5u; // bit[1:0]=LEVEL(1), bit[2]=USES_GMEM(1), bit[3]=SKIP_SAVE_RESTORE(0); 0xffffffffu=disable
            PE_parse_boot_argn("nt01-hw-preempt",&hwPreemptVal,sizeof(hwPreemptVal));
            if(hwPreemptVal!=0xffffffffu){
                const uint32_t preemptMsg[4]={0x40bu,2u,1u,hwPreemptVal};
                for(unsigned j=14;j<20;j++)tableTrace[j]=0;
                const bool pOk=sendHfiTable(io,preemptMsg,4u,next++,14u);
                Nt01Hwsched::gHwPreemptActive=pOk && ((tableTrace[17]|(tableTrace[19]<<16))==0u);
                IOLog("NT01_GMU_PREEMPT val=0x%x ok=%u hdr=0x%x err=0x%x\n",
                      hwPreemptVal, unsigned(pOk), tableTrace[15], tableTrace[17]|(tableTrace[19]<<16));
            }
            captureStart(io,next);
        }
    }
    if(!pumpEvidence[0]){memcpy(tableTrace,featureSnapshot,sizeof(featureSnapshot));publishHfiTables(0x100+done);}
}
