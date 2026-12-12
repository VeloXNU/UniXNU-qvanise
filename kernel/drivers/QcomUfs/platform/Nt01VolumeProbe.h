// Observe exactly three pages, after a fresh validated GPT matches a trusted prior capture.
#include "ObservedVolumeIds.h"
struct Nt01VolumeIdentity {
  uint32_t first, last;
  uint8_t partGuid[16];
};
struct Nt01VolumeEvidence {
  uint32_t pagesRead, apsbLba[2];
  uint8_t uuid[2][16];
};
template<class Read,class Hash>
static unsigned nt01VerifyVolumes(Read read, Hash sha256, const Nt01VolumeIdentity &actual,
                                  const Nt01VolumeIdentity &approved, uint8_t *buf,
                                  Nt01VolumeEvidence &obs) {
  static const uint8_t zero[16]={};
  if (!actual.first || actual.last<actual.first || actual.first!=approved.first || actual.last!=approved.last ||
      !memcmp(approved.partGuid,zero,16) ||
      memcmp(approved.partGuid,actual.partGuid,16)) return 1;
  if (!read(actual.first,buf)) return 2;
  obs.pagesRead=1;
  uint8_t digest[32];
  sha256(buf,4064,digest);
  if(memcmp(digest,buf+4064,32)) return 3;
  sha256(buf,4096,digest);
  if(memcmp(digest,kManifestDigest,32) || memcmp(buf,"SHNGROOT",8) || le32(buf+8)!=2 || le32(buf+12)!=4) return 4;
  const uint64_t span=(uint64_t(actual.last)-actual.first+1)*4096;
  const uint64_t bytes=le64(buf+16);
  if(!bytes || bytes>span) return 5;
#if defined(NT01_IPSW_24B156)
  const uint64_t inner[2]={0x10000000,0x0e750000};
#else
  const uint64_t inner[2]={0x10000000,0x0f0a8000};
#endif
  const char *names[2]={"OS","SystemOS"};
  for(unsigned i=0;i<2;++i) {
    const uint8_t *entry=buf+24+i*128;
    const uint64_t start=le64(entry+32), size=le64(entry+40);
    if(memcmp(entry,names[i],i?9:3) || le32(entry+48)!=512 || le32(entry+52)!=1 ||
       (start&4095) || start<4096 || start>bytes || size>bytes-start || size<4096 ||
       inner[i]>size-4096) return 5;
    const uint64_t block=uint64_t(actual.first)+(start+inner[i])/4096;
    if(block>actual.last) return 5;
    obs.apsbLba[i]=static_cast<uint32_t>(block);
  }
  for(unsigned i=0;i<2;++i) {
    if(!read(obs.apsbLba[i],buf)) return 6+i*3;
    obs.pagesRead++;
    memcpy(obs.uuid[i],buf+240,16);
    if(memcmp(buf+32,"APSB",4) || memcmp(obs.uuid[i],kVolumeUuid[i],16)) return 7+i*3;
    sha256(buf,4096,digest);
    if(memcmp(digest,kApsbDigest[i],32)) return 8+i*3;
  }
  return 0;
}
