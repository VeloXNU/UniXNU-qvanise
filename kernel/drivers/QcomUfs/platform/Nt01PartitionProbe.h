// Read-only NT01 diagnostic; the caller provides LUN 0 READ(10), 4096-byte blocks.
struct Nt01PartitionEvidence {
  uint32_t headerCrc, entriesCrc, index, first, last, guid[4];
};

template<class Read>
static unsigned nt01IdentifyPartition (Read read, uint32_t lastLba, uint8_t *front,
                                       uint8_t *back, Nt01PartitionEvidence &out) {
  if (lastLba < 12 || !read(1,front) || !read(lastLba,back)) return 1;
  for (unsigned side=0; side<2; ++side) {
    uint8_t *h=side ? back : front;
    const uint32_t size=le32(h+12);
    if (memcmp(h,"EFI PART",8) || le32(h+8)!=0x10000 || size<92 || size>4096 ||
        le32(h+20) || le64(h+24)!=(side ? lastLba : 1U) ||
        le64(h+32)!=(side ? 1U : lastLba) || rootCrc32(h,size,true)!=le32(h+16)) return 2;
  }
  uint64_t start=le64(front+40), end=le64(front+48);
  uint64_t primary=le64(front+72), secondary=le64(back+72);
  uint32_t count=le32(front+80);
  // NT01 LUN 0 holds at most 32 entries, all inside a single 4 KiB block.
  if (!count || count>32 || le32(front+84)!=128 || memcmp(front+40,back+40,32) ||
      !rootEntryUsed(front+56) || memcmp(front+80,back+80,12) ||
      primary<2 || primary>=start || start>end || secondary<=end || secondary>=lastLba) return 3;
  out.headerCrc=le32(front+16); out.entriesCrc=le32(front+88);
  if (!read(primary,front) || !read(secondary,back) ||
      memcmp(front,back,count*128) || rootCrc32(front,count*128)!=out.entriesCrc) return 4;
  const uint8_t name[14]={'u',0,'n',0,'i',0,'x',0,'n',0,'u',0,0,0};
  bool found=false;
  for (unsigned i=0;i<count;++i) {
    const uint8_t *e=front+128*i;
    if (!rootEntryUsed(e)) continue;
    uint64_t lo=le64(e+32), hi=le64(e+40);
    if (!rootEntryUsed(e+16) || lo<start || hi<lo || hi>end) return 5;
    for(unsigned j=0;j<i;++j) {
      const uint8_t *prior=front+128*j;
      if (rootEntryUsed(prior) && (!memcmp(e+16,prior+16,16) ||
          (lo<=le64(prior+40) && hi>=le64(prior+32)))) return 5;
    }
    if (memcmp(e+56,name,sizeof(name))) continue;
    if (found) return 6;
    found=true; out.index=i+1; out.first=(uint32_t)lo; out.last=(uint32_t)hi;
    memcpy(out.guid,e+16,16);
  }
  if (!found) return 7;
  return 0; // The media itself was never opened.
}
