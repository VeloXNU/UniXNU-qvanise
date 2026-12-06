#include <IOKit/IODeviceTreeSupport.h>
// NT01 observations of the IOMedia selected by IOFindBSDRoot and the actual root ioctl.
static volatile uint32_t *nt01IdentitySlot()
{
  return gNt01Mount && gNt01Record ? gNt01Record-(0xf80-0xc80)/4 : nullptr;
}
static void nt01IdText(volatile uint32_t *to,size_t capacity,const char *s)
{
  volatile uint8_t *out=reinterpret_cast<volatile uint8_t *>(to);
  size_t n=0;
  for (;s && n+1<capacity && s[n];++n) out[n]=static_cast<uint8_t>(s[n]);
  for (;n<capacity;++n) out[n]=0;
}
static uint32_t nt01IdProperty(IORegistryEntry *node,const char *key,unsigned &flags,unsigned bit)
{
  if (!node) return 0;
  OSObject *value=node->getProperty(key);
  if (value) flags|=1U<<bit;
  OSData *data=OSDynamicCast(OSData,value);
  if (data) flags|=1U<<(bit+8);
  return data ? data->getLength() : 0;
}
static void nt01IdCounts(volatile uint32_t *r)
{
  uint64_t total=gWindowBytes;
  r[11]=static_cast<uint32_t>(gWindowRequests);
  r[12]=static_cast<uint32_t>(total);r[13]=static_cast<uint32_t>(total>>32);
  r[14]=gNt01WindowIo[0][1];r[15]=gNt01WindowIo[1][1];
}
static void nt01IdCommit(volatile uint32_t *r,unsigned bit)
{
  r[3]|=bit;__asm__ volatile("dsb sy" ::: "memory");
  r[0]=0x524f4935;__asm__ volatile("dsb sy" ::: "memory");
}
extern "C" void nt01_selected_root_identity(IOService *service,const char *bsd,uint32_t mjr,uint32_t mnr,
                                            uint32_t dev,unsigned matchflags)
{
  volatile uint32_t *r=nt01IdentitySlot();if(!r || !service) return;
  r[0]=0;__asm__ volatile("dsb sy" ::: "memory");
  for(unsigned i=1;i<64;++i) r[i]=0;
  r[1]=gNt01Record[1];r[2]=~r[1];r[4]=mjr;r[5]=mnr;r[6]=matchflags;
  uint64_t rid=service->getRegistryEntryID();
  r[9]=static_cast<uint32_t>(rid);r[10]=static_cast<uint32_t>(rid>>32);r[42]=dev;
  OSString *id=OSDynamicCast(OSString,service->getProperty("UUID"));
  const char *uuid=id?id->getCStringNoCopy():nullptr;
  nt01IdText(r+16,16,bsd);nt01IdText(r+20,40,uuid);nt01IdText(r+30,32,service->getMetaClass()->getClassName());
  for (unsigned i=0;i<gPending && i<2;++i) {
    if (uuid && !strcmp(uuid,gPendingUuid[i])) r[8]|=1U<<i;
    IORegistryIterator *parents=IORegistryIterator::iterateOver(service,gIOServicePlane,kIORegistryIterateRecursively|kIORegistryIterateParents);
    if (parents) {
      if (gPendingDevice[i] && ufsMediaHasAncestor(*parents,gPendingDevice[i])) {
        r[7]|=1U<<i;
        char signedUuid[37]={};
        if (gPendingDevice[i]->signedVolumeUuid(signedUuid) && uuid && !strcmp(signedUuid,uuid)) r[54]|=1U<<i;
      }
      parents->release();
    }
  }
  IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
  IORegistryEntry *props=IORegistryEntry::fromPath("/chosen/manifest-properties",gIODTPlane);
  unsigned propertyFlags=(chosen?1U<<24:0U)|(props?1U<<25:0U);
  r[49]=nt01IdProperty(chosen,"system-volume-auth-blob",propertyFlags,0);
  r[50]=nt01IdProperty(chosen,"boot-manifest-hash",propertyFlags,1);
  r[51]=nt01IdProperty(props,"boot-manifest-hash",propertyFlags,2);
  r[53]=nt01IdProperty(props,"system-volume-auth-blob",propertyFlags,3);
  r[48]=propertyFlags;
  OSSafeReleaseNULL(chosen);OSSafeReleaseNULL(props);
  nt01IdCounts(r);nt01IdCommit(r,1);
}
extern "C" {
extern unsigned long gPhysBase, gPhysSize;
extern uint64_t vm_first_phys, vm_last_phys;
}
extern "C" void nt01_query_display_clock(uint32_t *);
extern "C" void nt01_arm_display_domain(volatile uint32_t *);
extern "C" void nt01_arm_display_pipes(volatile uint32_t *);
extern "C" void nt01_arm_scanout(volatile uint32_t *);
extern "C" void nt01_arm_iface(volatile uint32_t *);
extern "C" void nt01_arm_cold_cx(uint32_t,const uint32_t*,volatile uint32_t*);
extern "C" void nt01_run_present_provider_fixture();
extern "C" void nt01_mdp_clock_test(uint32_t *,uint32_t *);
extern "C" void nt01_dsi_enable_once(const uint32_t *,const uint32_t *,volatile uint32_t *);
extern "C" void nt01_dsi_vrm_identity(uint32_t *);
extern "C" void nt01_rpmh_attach_irq(const uint32_t *,volatile uint32_t *);
extern "C" void nt01_active_and_levels(uint32_t *,uint32_t *);
extern "C" void nt01_rpmh_manager_status(uint32_t *);
extern "C" void nt01_rsc_resources(uint32_t *,uint32_t *);
extern "C" void nt01_query_cmd_db(uint32_t *);
extern "C" int nt01_sde_resource_snapshot(uint32_t *, unsigned);
extern "C" bool armcpu_spi_observe(uint32_t, uint32_t *, uint64_t *);

// Each word distinguishes a DT entry, an actual platform nub, a usable client
// iterator, the diagnostic service itself, and other active direct clients.
static uint32_t nt01DisplayClients(const char *path)
{
  IORegistryEntry *entry = IORegistryEntry::fromPath(path, gIODTPlane);
  if (!entry) return 0;
  uint32_t word = 1U << 31;
  IOPlatformDevice *nub = OSDynamicCast(IOPlatformDevice, entry);
  if (nub) {
    word |= 1U << 30;
    OSIterator *it = nub->getClientIterator();
    if (it) {
      word |= 1U << 29;
      while (OSObject *object = it->getNextObject()) {
        IOService *client = OSDynamicCast(IOService, object);
        if (!client || client->isInactive() || client->getProvider() != nub) continue;
        if (!strcmp(client->getMetaClass()->getClassName(), "Nt01SdeResourceProbe")) {
          word |= 1U << 28;
        } else if ((word & 0xffffU) < 0xffffU) {
          ++word;
        }
      }
      it->release();
    }
  }
  entry->release();
  return word;
}

static void nt01DisplayRoutes(volatile uint32_t *out, uint32_t tag, unsigned words, const uint32_t *sde)
{
  static const char * const paths[] = {"/arm-io/nt01-sde", "/arm-io/nt01-dsi0", "/arm-io/nt01-dsi1",
                                      "/arm-io/nt01-gcc", "/arm-io/nt01-dispcc", "/arm-io/nt01-mmcx"};
  out[0] = 0;
  __asm__ volatile("dsb sy" ::: "memory");
  out[1] = tag; out[2] = ~tag; out[3] = 1;
  for (unsigned i = 0; i < 6; ++i) out[4+i] = nt01DisplayClients(paths[i]);
  uint32_t intid = 0, slots = 0;
  uint64_t count = 0;
  bool ready = false;
  if (words == 12 && sde[0] == 0x53444531 && sde[10] == 83 && sde[11] == 4) {
    intid = 32 + sde[10];  // DT GIC_SPI cells exclude the 32 SGI/PPI IDs.
    ready = armcpu_spi_observe(intid, &slots, &count);
  }
  out[10] = intid; out[11] = slots;
  out[12] = static_cast<uint32_t>(count); out[13] = static_cast<uint32_t>(count >> 32);
  out[14] = ready; out[15] = words;
  __asm__ volatile("dsb sy" ::: "memory");
  out[0] = 0x44525431; // DRT1
  __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" void nt01_software_aes_root_ready(void);
extern "C" void nt01_set_panic_ram(volatile uint32_t *,uint32_t);
extern "C" void nt01_sample_root_msgbuf(volatile uint32_t *,uint32_t,unsigned,int);
extern "C" void nt01_cpu_topology_record(volatile uint32_t *,uint32_t,unsigned);
extern "C" void nt01_mounted_root_identity(unsigned step,uint32_t selected,uint32_t mounted,
                                           uint32_t flags,const char *from,const char *type,
                                           uint32_t command,int status)
{
  volatile uint32_t *r=nt01IdentitySlot();
  if (!r || r[0]!=0x524f4935 || r[1]!=gNt01Record[1]) return;
  r[0]=0;__asm__ volatile("dsb sy" ::: "memory");
  r[43]=selected;r[44]=mounted;r[45]=flags;r[46]=command;r[47]=static_cast<uint32_t>(status);
  nt01IdText(r+38,16,from);nt01IdText(r+60,16,type);nt01IdCounts(r);nt01IdCommit(r,step);
  // The original DarwinBoot boot-args page is inside the reserved RAMCON.
  // Its prefix remains intact. Each observation has its own committed slot.
  static volatile uint32_t *logPage;
  static volatile uint32_t *cpuPage;
  if (step == 2 && !logPage)
    logPage = reinterpret_cast<volatile uint32_t *>(ml_io_map_wcomb(0xd7fb2000ULL,0x1000));
  if (step == 2 && !cpuPage)
    cpuPage = reinterpret_cast<volatile uint32_t *>(ml_io_map_wcomb(0xd7fb3000ULL,0x1000));
  if (cpuPage && (step == 2 || step == 4))
    nt01_cpu_topology_record(cpuPage, r[1], step);
  if (logPage && (step == 2 || step == 4))
    nt01_sample_root_msgbuf(logPage + (step == 2 ? 0x200 : 0x900)/4, r[1], step, status);
  if (step == 4 && logPage) {
    uint32_t words[12] = {};
    const unsigned count = nt01_sde_resource_snapshot(words, 12);
    volatile uint32_t *sde = logPage + 0x8c0/4;
    sde[0] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    sde[1] = r[1];
    sde[2] = ~r[1];
    sde[3] = count;
    for (unsigned i = 0; i < 12; i++) sde[4+i] = words[i];
    __asm__ volatile("dsb sy" ::: "memory");
    sde[0] = 0x53444f34; // SDO4: mounted-root phase 4 observation
    __asm__ volatile("dsb sy" ::: "memory");
    nt01DisplayRoutes(logPage + 0x880/4, r[1], count, words);
    uint32_t clock[12] = {};
    nt01_query_display_clock(clock);
    volatile uint32_t *gate = logPage + 0x840/4;
    gate[0] = 0; __asm__ volatile("dsb sy" ::: "memory");
    gate[1] = r[1]; gate[2] = ~r[1]; gate[3] = 2;
    for (unsigned i=0;i<12;++i) gate[4+i] = clock[i];
    __asm__ volatile("dsb sy" ::: "memory");
    gate[0] = 0x47434332; __asm__ volatile("dsb sy" ::: "memory");
    uint32_t results[13] = {};
    nt01_query_cmd_db(results);
    volatile uint32_t *db = logPage + 0x7c0/4;
    db[0] = 0; __asm__ volatile("dsb sy" ::: "memory");
    db[1] = r[1]; db[2] = ~r[1]; db[3] = 0x20000U | results[0];
    for (unsigned i=0;i<12;++i) db[4+i] = results[1+i];
    __asm__ volatile("dsb sy" ::: "memory");
    db[0] = 0x43444231; __asm__ volatile("dsb sy" ::: "memory");  // CDB1

    uint32_t rsc[12] = {};
    uint32_t cap[3]={};
    nt01_rsc_resources(rsc,cap);
    volatile uint32_t *ro = logPage + 0x780/4;
    ro[0]=0; __asm__ volatile("dsb sy" ::: "memory");
    ro[1]=r[1]; ro[2]=~r[1]; ro[3]=1;
    for (unsigned i=0;i<12;++i) ro[4+i]=rsc[i];
    __asm__ volatile("dsb sy" ::: "memory");
    ro[0]=0x52534331; __asm__ volatile("dsb sy" ::: "memory");
    volatile uint32_t *capSlot=logPage+0x760/4;
    capSlot[0]=0; __asm__ volatile("dsb sy" ::: "memory");
    capSlot[1]=r[1]; capSlot[2]=~r[1]; capSlot[3]=1;
    capSlot[4]=cap[0]; capSlot[5]=cap[1]; capSlot[6]=cap[2]; capSlot[7]=0;
    __asm__ volatile("dsb sy" ::: "memory");
    capSlot[0]=0x52435031; __asm__ volatile("dsb sy" ::: "memory");
    uint32_t vrm[4]={};
    nt01_dsi_vrm_identity(vrm);
    volatile uint32_t *v=logPage+0x700/4;
    uint32_t managed[12]={};
    nt01_rpmh_manager_status(managed);
    volatile uint32_t *manager=logPage+0x720/4;
    manager[0]=0; __asm__ volatile("dsb sy" ::: "memory");
    manager[1]=r[1]; manager[2]=~r[1]; manager[3]=1;
    for (unsigned i=0;i<12;++i) manager[4+i]=managed[i];
    __asm__ volatile("dsb sy" ::: "memory");
    manager[0]=0x52534f31; __asm__ volatile("dsb sy" ::: "memory");
    uint32_t active[21]={},levels[36]={};
    nt01_active_and_levels(active,levels);
    volatile uint32_t *act=logPage+0x480/4;
    act[0]=0; __asm__ volatile("dsb sy" ::: "memory");
    act[1]=r[1];act[2]=~r[1];act[3]=0x10000|active[0];
    for (unsigned i=0;i<20;++i) act[4+i]=active[1+i];
    __asm__ volatile("dsb sy" ::: "memory");act[0]=0x41435431;__asm__ volatile("dsb sy" ::: "memory");
    volatile uint32_t *aux=logPage+0x4e0/4;
    aux[0]=0;__asm__ volatile("dsb sy" ::: "memory");
    aux[1]=r[1];aux[2]=~r[1];aux[3]=1;
    for (unsigned i=0;i<36;++i) aux[4+i]=levels[i];
    __asm__ volatile("dsb sy" ::: "memory");aux[0]=0x41555831;__asm__ volatile("dsb sy" ::: "memory");
    volatile uint32_t *irq=logPage+0x800/4;
    if (irq[0]!=0x49515231 || irq[1]!=r[1] || irq[2]!=~r[1]) {
      irq[0]=0;__asm__ volatile("dsb sy" ::: "memory");
    for(unsigned i=1;i<16;++i) irq[i]=0;
    irq[1]=r[1];irq[2]=~r[1];irq[3]=1;irq[4]=1;irq[5]=static_cast<uint32_t>(kIOReturnNotReady);
    nt01_rpmh_attach_irq(active,irq);
    __asm__ volatile("dsb sy" ::: "memory");irq[0]=0x49515231;__asm__ volatile("dsb sy" ::: "memory");
    v[0]=0;__asm__ volatile("dsb sy" ::: "memory");
    v[1]=r[1];v[2]=~r[1];v[3]=1;v[4]=1;v[5]=vrm[1];v[6]=0;v[7]=0;
    // This run dedicates ACTIVE0 to the normal CX parent request. No VRM read is scheduled.
    // Leave page offsets f20..f5f untouched for the independently tracked PID1 slot.
    volatile uint32_t *ab=logPage+0xd00/4, *inside=logPage+0xe00/4, *mc=logPage+0xf60/4;
    ab[0]=0; mc[0]=0; __asm__ volatile("dsb sy" ::: "memory");
    for(unsigned j=0;j<64;++j)ab[j]=0;
    for(unsigned j=0;j<68;++j)inside[j]=0;
    volatile uint32_t *pipes=logPage+0x940/4;
    for(unsigned j=0;j<112;++j)pipes[j]=0;
    pipes[1]=r[1];pipes[2]=~r[1];pipes[3]=1;__asm__ volatile("dsb sy":::"memory");pipes[0]=0x46504231;nt01_arm_display_pipes(pipes);
    volatile uint32_t *scan=logPage+0xb00/4;
    for(unsigned j=0;j<128;++j)scan[j]=0;
    volatile uint32_t *domain=logPage+0xca0/4;
    domain[1]=r[1];domain[2]=~r[1];domain[3]=1;__asm__ volatile("dsb sy":::"memory");domain[0]=0x44534d31;nt01_arm_display_domain(domain);
    scan[1]=r[1];scan[2]=~r[1];scan[3]=1;__asm__ volatile("dsb sy":::"memory");scan[0]=0x46535631;nt01_arm_scanout(scan);
    inside[1]=r[1];inside[2]=~r[1];inside[3]=1;__asm__ volatile("dsb sy" ::: "memory");inside[0]=0x49464331;nt01_arm_iface(inside);
    ab[1]=r[1]; mc[1]=r[1]; ab[2]=~r[1]; mc[2]=~r[1]; ab[3]=1; mc[3]=2;
    __asm__ volatile("dsb sy" ::: "memory");ab[0]=0x44504131;
    nt01_arm_cold_cx(r[1],active,ab);
    nt01_set_panic_ram(logPage+0x200/4,r[1]);
    nt01_software_aes_root_ready();
    uint32_t measured[40]={}, claims[36]={}; claims[34]=r[1]; nt01_mdp_clock_test(claims,measured); nt01_run_present_provider_fixture();

    for(unsigned j=0;j<36;++j)mc[4+j]=claims[j];
    __asm__ volatile("dsb sy" ::: "memory");mc[0]=0x4d444332;
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("dsb sy" ::: "memory");v[0]=0x52445231;__asm__ volatile("dsb sy" ::: "memory");
    }


  }

  // Report what the kernel saw, independently of what the camera captures.
  if (logPage && (step == 2 || step == 4)) {
    volatile uint32_t *screen=logPage+0x140/4;
    screen[0]=0;
    __asm__ volatile("dsb sy" ::: "memory");
    PE_Video video={};
    int rc=PE_current_console(&video);
    screen[1]=r[1]; screen[2]=~r[1]; screen[3]=step;
    screen[4]=rc; screen[5]=static_cast<uint32_t>(video.v_baseAddr);
    screen[6]=static_cast<uint32_t>(static_cast<uint64_t>(video.v_baseAddr)>>32);
    screen[7]=video.v_width; screen[8]=video.v_height; screen[9]=video.v_rowBytes;
    screen[10]=video.v_depth; screen[11]=video.v_rotate; screen[12]=video.v_display;
    screen[13]=0; // The mounted-root observer does not own a framebuffer mapping.
    screen[14]=static_cast<uint32_t>(status);
    __asm__ volatile("dsb sy" ::: "memory");
    volatile uint64_t *vm=reinterpret_cast<volatile uint64_t *>(logPage+0x180/4);
    vm[0]=0;
    __asm__ volatile("dsb sy" ::: "memory");
    vm[1]=static_cast<uint64_t>(r[1]) | (static_cast<uint64_t>(~r[1])<<32);
    vm[2]=step; vm[3]=gPhysBase; vm[4]=gPhysSize;
    vm[5]=mem_size; vm[6]=mem_actual; vm[7]=vm_first_phys; vm[8]=vm_last_phys;
    vm[9]=QcomUfsInternal::dmaPhys(); vm[10]=QcomUfsInternal::dmaSize();
    __asm__ volatile("dsb sy" ::: "memory");
    vm[0]=0x564d4c35;
    screen[0]=0x53435235;
    __asm__ volatile("dsb sy" ::: "memory");
  }
}
