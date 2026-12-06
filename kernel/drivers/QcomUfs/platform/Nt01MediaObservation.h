// Included after the native root windows, media matcher and counters.
static uint32_t gNt01RegisterTimes[2][2];
static void nt01RegistrationTime(const char *label,bool returned)
{
  if (!gNt01Mount || !gNt01MountStart) return;
  unsigned i=!strcmp(label,"OS")?0:1;
  uint32_t ms=static_cast<uint32_t>((timerTicks()-gNt01MountStart)/24000)+1;
  gNt01RegisterTimes[i][returned]=ms;
  volatile uint32_t *record=gNt01Record-(0xf80-0xe40)/4;
  record[16+i*16+14+returned]=ms;
  __asm__ volatile("dsb sy" ::: "memory");
}
static bool nt01ClassContains(const char *name,const char *fragment)
{
  const size_t len=strlen(fragment);
  while (*name) { if (!strncmp(name,fragment,len)) return true; ++name; }
  return false;
}
static uint32_t nt01MediaClassHash(const char *s)
{
  uint32_t hash=2166136261U;
  while (*s) hash=(hash ^ static_cast<uint8_t>(*s++))*16777619U;
  return hash;
}
static void nt01RecordMedia(unsigned tick)
{
  if (!gNt01Mount || !gNt01Record) return;
  volatile uint32_t *record=gNt01Record-(0xf80-0xe40)/4;
  uint32_t data[48]={};
  data[1]=gNt01Record[1]; data[2]=~data[1]; data[3]=tick;
  data[4]=gNt01Record[30]; data[5]=static_cast<uint32_t>(gWindowRequests); data[6]=static_cast<uint32_t>(native_ufs_block_reads);
  data[7]=static_cast<uint32_t>(native_ufs_block_failures);
  uint64_t bytes=gWindowBytes;
  data[8]=static_cast<uint32_t>(bytes); data[9]=static_cast<uint32_t>(bytes>>32);
  data[10]=native_ufs_integrity_failures; data[11]=static_cast<uint32_t>(native_ufs_verified_blocks);
  data[12]=gRootDiagnostic.result; data[13]=gRootDiagnostic.verify;
  IOService *resources=IOService::getResourceService();
  data[14]=gPending;
  if (resources) data[14]|=1U<<16;
  if (resources && resources->getProperty("IOBSD")) data[14]|=1U<<17;
  data[15]=gNt01Record[31];
  for (unsigned index=0;index<gPending && index<2;++index) {
    IOService *window=gPendingDevice[index];
    uint32_t *w=data+16+16*index;
    w[12]=gNt01WindowIo[index][0]; w[13]=gNt01WindowIo[index][1];
    w[14]=gNt01RegisterTimes[index][0]; w[15]=gNt01RegisterTimes[index][1];
    if (!window || !(data[4] & (1U<<index))) continue;
    w[0]=window->getState(); w[1]=window->getBusyState();
    if (window->metaCast("IOBlockStorageDevice")) w[4]|=1024;
    OSObject *typeObject=window->getProperty("device-type");
    if (typeObject) w[4]|=256;
    OSString *typeString=OSDynamicCast(OSString,typeObject);
    if (typeString && !strcmp(typeString->getCStringNoCopy(),"Generic")) w[4]|=128;
    IORegistryIterator *children=IORegistryIterator::iterateOver(window,gIOServicePlane,kIORegistryIterateRecursively);
    if (!children) continue;
    for (unsigned n=0;n<64;++n) {
      IOService *entry=OSDynamicCast(IOService,children->getNextObject());
      if (!entry) break;
      const char *classname=entry->getMetaClass()->getClassName();
      if (n<4 && classname) w[8+n]=nt01MediaClassHash(classname);
      w[2]++; w[3]|=entry->getBusyState()?1U<<((n<31)?n:31):0U;
      if (classname) {
        if (nt01ClassContains(classname,"BlockStorageDriver")) w[4]|=1;
        if (!strcmp(classname,"IOMedia")) w[4]|=2;
        if (nt01ClassContains(classname,"BSDClient")) w[4]|=4;
        if (nt01ClassContains(classname,"PartitionScheme")) w[4]|=8;
        if (nt01ClassContains(classname,"APFS")) w[4]|=16;
        if (nt01ClassContains(classname,"Container")) w[4]|=32;
        if (nt01ClassContains(classname,"Volume")) w[4]|=64;
      }
      OSString *uuid=OSDynamicCast(OSString,entry->getProperty("UUID"));
      if (uuid) { ++w[5]; if (!strcmp(uuid->getCStringNoCopy(),gPendingUuid[index])) ++w[7]; }
      if (entry->getProperty(kIOBSDNameKey)) ++w[6];
      OSBoolean *whole=OSDynamicCast(OSBoolean,entry->getProperty("Whole"));
      if (whole && whole->isTrue()) w[4]|=512;
    }
    children->release();
  }
  record[0]=0; __asm__ volatile("dsb sy" ::: "memory");
  for(unsigned i=1;i<48;++i)record[i]=data[i];
  __asm__ volatile("dsb sy" ::: "memory");record[0]=0x4d445835;
  __asm__ volatile("dsb sy" ::: "memory");
}
