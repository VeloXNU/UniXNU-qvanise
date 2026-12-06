// Qvanise downstream adsprpc: sensors static PD uses the context identifier
// from the first SID's low nibble (4), and remote process selector 2.
#include "Nt01SensorFiles.inc"
constexpr unsigned rpcPages=8, reverseCapacity=12288;
constexpr uint32_t sensorIova = 0x10000000;
constexpr uint64_t sensorRpcAddress = (UINT64_C(4) << 32) | sensorIova;
enum SensorRpcStep { attachPd=1, initListener, openDefaultListener, registerListener, waitForRequest, queryCapabilities };
static unsigned sensorAttempt;
static uint64_t rpcDeadline;
static SensorRpcStep current=queryCapabilities;
static bool namedAttach;
static unsigned sensorBankOffset;
static uint64_t rpcContext(SensorRpcStep step) {return (uint64_t(step+sensorAttempt*8)<<16)|0x40|(step==queryCapabilities?0:2);}
static Window sensorSmmu;
static IOBufferMemoryDescriptor *sensorMemory;
static ShengAdspChannel *sensorRpcChannel;
static bool sensorRpcReady, sensorRpcSent;
static uint8_t *sensorRpcPage;
static uint32_t defaultHandle;
static const char rpcAttachFormat[] __attribute__((section("__DATA_CONST,__const"))) =
    "SSC ATTACH %d %x %x\n";

// The private 32-bit IOVA window covers metadata and bounded reverse-call buffers.
// Three private page tables precede that page in our contiguous allocation.
static __attribute__((minsize)) int prepareSensorRpc()
{
    constexpr unsigned page = 4096;
    if (!mapWindow(sensorSmmu, 0x15000000, 0xd0000)) return -1;
    sensorMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous |
        (IOOptionBits)kIOMemoryMapperNone, (3+rpcPages)*page, page);
    if (!sensorMemory) return -2;
    IOByteCount contiguous=0;
    uint64_t pa=sensorMemory->getPhysicalSegment(0,&contiguous,kIOMemoryMapperNone);
    auto *v=static_cast<uint8_t *>(sensorMemory->getBytesNoCopy());
    if (!v || !pa || (pa & (page-1)) || contiguous<(3+rpcPages)*page || pa+(3+rpcPages)*page>(UINT64_C(1)<<40)) return -3;
    memset(v,0,(3+rpcPages)*page);
    auto *l1=reinterpret_cast<uint64_t *>(v);
    auto *l2=reinterpret_cast<uint64_t *>(v+page);
    auto *l3=reinterpret_cast<uint64_t *>(v+2*page);
    l1[sensorIova>>30]=(pa+page)|3;
    l2[(sensorIova>>21)&511]=(pa+2*page)|3;
    for (unsigned i=0;i<rpcPages;++i) l3[((sensorIova>>12)&511)+i]=(pa+(3+i)*page)|UINT64_C(0x60000000000f43);
    sensorRpcPage=v+3*page;
    for (unsigned off=0;off<(3+rpcPages)*page;off+=64)
        __asm__ volatile("dc civac, %0"::"r"(v+off):"memory");
    __asm__ volatile("dsb sy":::"memory");

    AppsSmmuLock guard;
    if (!guard.ready()) return -4;
    auto read=[](unsigned off) {return rd(sensorSmmu,off);};
    auto write=[](unsigned off,uint32_t val) {wr(sensorSmmu,off,val);};
    uint32_t id0=read(0x20),id1=read(0x24),id2=read(0x28);
    unsigned slots=id0&255,banks=id1&255,basePages=1u<<(((id1>>28)&7)+1);
    if (!(id0&(1u<<30)) || !(id2&(1u<<12)) || (id1>>31) || !slots || slots>128 ||
        banks<2 || banks>128 || (banks+basePages)*page>0xd0000) return -5;
    bool used[128]={};
    unsigned freeSlots[2]={},found=0;
    // Refuse to replace an existing route, including overlapping masked SIDs.
    constexpr uint16_t ids[]={0x1004,0x1044}, masks[]={0x80,0x20};
    for (unsigned i=0;i<slots;++i) {
        uint32_t match=read(0x800+4*i);
        if (!(match>>31)) {
            if (found<2) freeSlots[found++]=i;
            continue;
        }
        unsigned mask=(match>>16)&0x7fff;
        for (unsigned n=0;n<2;++n)
            if (!((match^ids[n]) & 0x7fff & ~(mask|masks[n]))) {
                return -6;
            }
        uint32_t route=read(0xc00+4*i);
        if (!(route&0x30000) && (route&255)<128) used[route&255]=true;
    }
    if (found!=2) return -7;
    unsigned bank=banks-1;
    unsigned stage2Banks=(id1>>16)&255;
    while (bank && bank>=stage2Banks) {
        uint32_t control=read((basePages+bank)*page);
        // Unrouted banks may retain implementation-defined reset values in
        // SCTLR. Only M determines whether stage-1 translation is active.
        if (!used[bank] && !(control&1)) break;
        if (bank>=banks-3 || bank==1) IOLog(rpcAttachFormat,-80-int(used[bank]),bank,control);
        --bank;
    }
    if (!bank || bank<stage2Banks) return -8;
    unsigned cb=(basePages+bank)*page;
    sensorBankOffset=cb;
    IOLog(rpcAttachFormat,0,bank,read(cb));
    write(cb,0);
    if (read(cb)!=0) return -9;
    write(0x1800+bank*4,1); write(0x1000+bank*4,0x10000);
    if (read(0x1800+bank*4)!=1 || read(0x1000+bank*4)!=0x10000) return -9;
    write(cb+0x20,uint32_t(pa));write(cb+0x24,uint32_t(pa>>32));
    write(cb+0x10,2); // 40-bit output
    write(cb+0x30,32u|(1u<<23)); write(cb+0x38,0xff);
    write(cb+0x618,0);write(cb+0x7f0,0);
    unsigned spin=10000;
    while ((read(cb+0x7f4)&1) && --spin) {}
    if (!spin || read(cb+0x20)!=uint32_t(pa) || read(cb+0x24)!=uint32_t(pa>>32)) return -10;
    write(cb,0x61);
    if (!(read(cb)&1)) return -11;
    uint32_t previousRoutes[2]={read(0xc00+4*freeSlots[0]),read(0xc00+4*freeSlots[1])};
    auto undoRoutes=[&](unsigned last) {
        for (unsigned i=0;i<=last;++i) {
            write(0x800+4*freeSlots[i],0);
            write(0xc00+4*freeSlots[i],previousRoutes[i]);
        }
        write(cb,0);
    };
    for (unsigned n=0;n<2;++n) {
        uint32_t match=0x80000000u|(uint32_t(masks[n])<<16)|ids[n];
        unsigned slot=freeSlots[n];
        write(0xc00+4*slot,bank);
        if (read(0xc00+4*slot)!=bank) {undoRoutes(n);return -12;}
        write(0x800+4*slot,match);
        if (read(0x800+4*slot)!=match) {undoRoutes(n);return -13;}
    }
    return 0;
}
static int sendSensorCall(SensorRpcStep step,uint32_t handle,uint32_t scalars)
{
    struct Message {
        uint32_t pid,tid;
        uint64_t context;
        uint32_t handle,scalars;
        uint64_t address,size;
    } msg={step==attachPd || step==queryCapabilities?0u:1u,1,rpcContext(step),handle,scalars,
           (scalars&0xffffff)?sensorRpcAddress:0,4096};
    static_assert(sizeof(msg)==40,"adsprpc smq_msg");
    for (unsigned off=0;off<(step==waitForRequest?rpcPages*4096:4096);off+=64)
        __asm__ volatile("dc civac, %0"::"r"(sensorRpcPage+off):"memory");
    __asm__ volatile("dsb sy":::"memory");
    int rc=sheng_adsp_send(sensorRpcChannel,&msg,sizeof msg);
    if (step!=waitForRequest || !reverseCalls || rc) IOLog(rpcAttachFormat,10+int(step),rc,scalars);
    return rc;
}
static void sensorRpcState(void *,int up)
{
    IOLog(rpcFormat,up);
    if (!up) {rpcDeadline=0;return;}
    if (!sensorRpcReady || sensorRpcSent) return;
    clock_interval_to_deadline(1000,kMillisecondScale,&rpcDeadline);
}
// One page is owned by exactly one outstanding invocation. Both open and
// next2 have two input and two output buffers, aligned as in adsprpc.
static void listenerBuffers(const uint32_t *size,unsigned count=4,bool reverse=false)
{
    memset(sensorRpcPage,0,4096);
    auto *args=reinterpret_cast<uint64_t *>(sensorRpcPage);
    auto *list=reinterpret_cast<uint32_t *>(sensorRpcPage+16*count);
    auto *pages=reinterpret_cast<uint64_t *>(sensorRpcPage+24*count);
    constexpr unsigned offsets[]={768,896,1024,1152};
    for (unsigned i=0;i<count;++i) {
        if (!size[i]) continue;
        unsigned off=reverse && i==1?4096:reverse && i==3?16384:offsets[i];
        args[i*2]=sensorIova+off;args[i*2+1]=size[i];
        list[i*2]=1;list[i*2+1]=i;
        pages[i*2]=sensorRpcAddress+(off&~4095u);
        pages[i*2+1]=((off%4096+size[i]+4095)&~4095u);
    }
}
static void invokeAttach()
{
    const uint32_t sizes[]={namedAttach?8u:4u,8};
    listenerBuffers(sizes,namedAttach?2:1);
    const uint32_t input[]={1,8};
    memcpy(sensorRpcPage+768,input,sizes[0]);
    if (namedAttach) memcpy(sensorRpcPage+896,"sscrpcd",8);
    current=attachPd;
    sendSensorCall(current,1,namedAttach?0x0c020000:0x10000);
}
static uint32_t lastReverseSc;
static int lastReverseStatus;
static uint64_t reverseLogDeadline;
static const char reverseFormat[] __attribute__((section("__DATA_CONST,__const"))) =
    "NT01_SSC_REG requests=%u files=%u last_sc=%x rc=%d groups=%u board=%x\n";
// Export only the volatile files generated from the packaged register defaults.
static unsigned preloadDefaults;
static void sensorRpcTick()
{
    if (reverseLogDeadline && mach_absolute_time()>=reverseLogDeadline) {
        static const char prefix[] __attribute__((section("__DATA_CONST,__const"))) =
            "/mnt/vendor/persist/sensors/registry/registry/";
        static const char groups[][52] __attribute__((section("__DATA_CONST,__const"))) = {
            "lanai_stk3a8x.json.stk3a8x_0_platform.config",
            "lanai_icm4x6xx_0.json.icm4x6xx_0_platform.config",
            "lanai_ak991x_0.json.ak0991x_0_platform.config"
        };
        unsigned present=0;
        for (auto *file=registryFiles;file;file=file->next) {
            if (!file->size || strncmp(file->name,prefix,sizeof(prefix)-1)) continue;
            for (unsigned i=0;i<3;++i)
                if (!strcmp(file->name+sizeof(prefix)-1,groups[i])) {
                    present|=1u<<i;
                    static const char info[] __attribute__((section("__DATA_CONST,__const"))) =
                        "NT01_REG_FILE group=%u size=%u read=%u\n";
                    IOLog(info,i,file->size,file->bytesRead);

                }
        }
        IOLog(reverseFormat,reverseCalls,fileAttempts,lastReverseSc,lastReverseStatus,registryCount,present);
        reverseLogDeadline=0;
    }
    if (!rpcDeadline || mach_absolute_time()<rpcDeadline) return;
    // The addon lives on the Data volume. Answering before it is mounted
    // turns a normal startup race into a permanent missing registry.
    if (!sensorAttempt) {
        static unsigned checks;
        static const char inputPath[] __attribute__((section("__DATA_CONST,__const"))) =
            "/private/var/ngpu/sensors/vendor/etc/sensors/sns_reg_config";
        void *file=nullptr;
        uint64_t size=0;
        int rc=sheng_fw_open(inputPath,&file,&size);
        if (file) sheng_fw_close(file);
        if (rc) {
            if (++checks==1 || checks%20==0) IOLog(rpcAttachFormat,-50,rc,checks);
            clock_interval_to_deadline(1000,kMillisecondScale,&rpcDeadline);
            return;
        }
        if (preloadDefaults && !loadRegistryDefaults()) {
            IOLog(rpcAttachFormat,-51,0,0);
            rpcDeadline=0;return;
        }
    }
    rpcDeadline=0;++sensorAttempt;
    if (current==attachPd) {invokeAttach();return;}
    const uint32_t sizes[]={4,255*4};
    listenerBuffers(sizes,2);
    uint32_t count=255;memcpy(sensorRpcPage+768,&count,4);
    sensorRpcSent=!sendSensorCall(queryCapabilities,2,0x10100);
}
static void sensorRpcReceive(void *,const uint8_t *data,uint32_t length)
{
    if (length!=12 && length!=16 && length!=24) return;
    uint64_t context;
    uint32_t result;
    memcpy(&context,data,8);memcpy(&result,data+8,4);
    if (length==24) {
        uint32_t flags,version;
        memcpy(&flags,data+12,4);memcpy(&version,data+20,4);
        if (version!=2 || (flags!=0 && flags!=3)) return;
    }
    if ((context&~UINT64_C(3))!=(rpcContext(current)&~UINT64_C(3))) return;
    if (current!=waitForRequest || !reverseCalls || result) IOLog(rpcAttachFormat,20+int(current),result,length);
    if (result && (current==attachPd || current==queryCapabilities)) {
        IOLog(rpcAttachFormat,-40,rd(sensorSmmu,sensorBankOffset+0x58),rd(sensorSmmu,0x48));
        if (sensorAttempt<3) {clock_interval_to_deadline(1500,kMillisecondScale,&rpcDeadline);return;}
        if (current==queryCapabilities) {invokeAttach();return;}
    }
    if (result) return;
    __asm__ volatile("dsb sy":::"memory");
    switch (current) {
    case queryCapabilities: {
        uint32_t attr;
        memcpy(&attr,sensorRpcPage+896+4*133,4);
        namedAttach=attr!=0;
        IOLog(rpcAttachFormat,31,134,attr);
        invokeAttach();
        break;
    }
    case attachPd:
        current=initListener;
        sendSensorCall(current,3,3u<<24);
        break;
    case initListener: {
        static const char module[] __attribute__((section("__DATA_CONST,__const")))="adsp_default_listener";
        const uint32_t sizes[]={8,sizeof module,8,128};
        listenerBuffers(sizes);
        const uint32_t input[]={sizeof module,128};
        memcpy(sensorRpcPage+768,input,sizeof input);memcpy(sensorRpcPage+896,module,sizeof module);
        current=openDefaultListener;
        sendSensorCall(current,0,0x00020200);
        break;
    }
    case openDefaultListener: {
        uint32_t status;
        memcpy(&defaultHandle,sensorRpcPage+1024,4);memcpy(&status,sensorRpcPage+1028,4);
        if (status || !defaultHandle) {IOLog(rpcAttachFormat,-30,status,defaultHandle);return;}
        current=registerListener;
        sendSensorCall(current,defaultHandle,0);
        break;
    }
    case registerListener: {
        memset(sensorRpcPage+4096,0,rpcPages*4096-4096);
        const uint32_t sizes[]={16,0,16,reverseCapacity};
        listenerBuffers(sizes,4,true);
        const uint32_t input[]={0,UINT32_MAX,0,reverseCapacity};
        memcpy(sensorRpcPage+768,input,sizeof input);
        current=waitForRequest;
        sendSensorCall(current,3,0x04020200);
        break;
    }
    case waitForRequest: {
        uint32_t h[4];
        memcpy(h,sensorRpcPage+1024,sizeof h);
        unsigned used=0;
        memset(sensorRpcPage+4096,0,reverseCapacity);
        int rc=h[3]>reverseCapacity?14:dispatchSensorRequest(h[1],h[2],sensorRpcPage+16384,h[3],
                                                               sensorRpcPage+4096,reverseCapacity,&used);
        lastReverseSc=h[2];lastReverseStatus=rc;
        clock_interval_to_deadline(1000,kMillisecondScale,&reverseLogDeadline);
        static uint32_t failedMethods;
        unsigned method=(h[2]>>24)&31;
        bool firstFailure=rc && !(failedMethods&(1u<<method));
        if (firstFailure) failedMethods|=1u<<method;
        if (++reverseCalls<=8 || firstFailure || !(reverseCalls%512)) IOLog(rpcAttachFormat,30,h[2],rc);
        const uint32_t sizes[]={16,used,16,reverseCapacity};
        listenerBuffers(sizes,4,true);
        const uint32_t input[]={h[0],(uint32_t)rc,used,reverseCapacity};
        memcpy(sensorRpcPage+768,input,sizeof input);
        sendSensorCall(current,3,0x04020200);
        break;
    }
    }
}
