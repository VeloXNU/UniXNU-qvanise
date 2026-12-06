// FastRPC listener next2 uses a length followed by 8-byte aligned data for
// each nonempty buffer. Each request is confined to the preloaded sensor tree.
struct SensorBuffer {
    uint8_t *data;
    uint32_t size;
    uint32_t word(unsigned offset=0) const {
        uint32_t value=0;
        if (offset<=size && size-offset>=4) memcpy(&value,data+offset,4);
        return value;
    }
    const char *string() const {
        if (!size || !data || data[size-1] || strnlen((const char *)data,size)!=size-1) return nullptr;
        return (const char *)data;
    }
};
#include "Nt01SensorRegistry.inc"
struct SensorReader {void *file; uint64_t size,position; RegistryFile *scratch; bool writable,append; RegistryFile *cursor;};
static SensorReader *readers;
static unsigned reverseCalls, fileAttempts;
static const char fileFormat[] __attribute__((section("__DATA_CONST,__const"))) =
    "NT01_SSC_FILE op=%u rc=%d path=%s\n";
static const char pathFormat[] __attribute__((section("__DATA_CONST,__const"))) =
    "NT01_SSC_PATH handle=%x sc=%x name=%s\n";
static const char assetsRoot[] __attribute__((section("__DATA_CONST,__const")))="/private/var/ngpu/sensors";
static bool allowedInput(const char *name) {
    if (!name || strlen(name)>160) return false;
    for (const char *p=name;*p;++p)
        if ((*p=='.' || *p=='/') && *p==p[1]) return false;
    return !strncmp(name,"/vendor/etc/sensors/",20) || !strncmp(name,"/sys/devices/soc0/",18);
}
static int openSensorInput(const char *name,const char *mode,uint8_t *result) {
    if (!readers) {
        readers=(SensorReader *)IOMallocData(16*sizeof(SensorReader));
        if (!readers) return 12;
        memset(readers,0,16*sizeof(SensorReader));
    }
    if (!name || !mode || !*mode) return 2;
    const bool scratch=registryPath(name);
    if (!scratch && (!allowedInput(name) || (strcmp(mode,"r") && strcmp(mode,"rb")))) return 2;
    if (*mode!='r' && *mode!='w' && *mode!='a') return 22;
    bool writable=*mode!='r';
    for (const char *m=mode+1;*m;++m) {
        if (*m=='+') writable=true;
        else if (*m!='b') return 22;
    }
    char path[200];
    for (unsigned i=0;i<16;++i) {
        auto &r=readers[i];
        if (r.file || r.scratch) continue;
        int rc=0;
        if (scratch) {
            r.scratch=registryFind(name,*mode!='r');
            if (!r.scratch) return 2;
            if (r.scratch->directory) {r={};return 21;}
            if (*mode=='w') r.scratch->size=0;
            r.size=r.scratch->size;
            r.writable=writable;r.append=*mode=='a';
        } else {
            snprintf(path,sizeof(path),"%s%s",assetsRoot,name);
            rc=sheng_fw_open(path,&r.file,&r.size);
        }
        if (!rc) {
            uint32_t handle=i+1;
            memcpy(result,&handle,4);
            r.position=r.append?r.size:0;

        }
        if (++fileAttempts<=8 || !(fileAttempts%64))
            IOLog(fileFormat,0,rc,name);
        return rc?2:0;
    }
    return 1;
}
static int sensorFileMethod(uint32_t handle,uint32_t sc,SensorBuffer *in,SensorBuffer *out) {
    constexpr unsigned stdHandle=0x535444;
    if (reverseCalls<12) {
        const char *name=in[sc==0x13050100?3:1].string();
        if (name && strlen(name)<160) IOLog(pathFormat,handle,sc,name);
    }
    if (!handle && sc==0x20200 && in[0].size>=8 && out[0].size>=8) {
        const char *module=in[1].string();
        if (!module || strcmp(module,"apps_std")) return 0x3e;
        memcpy(out[0].data,&stdHandle,4);
        return 0;
    }
    if (!handle && sc==0x01010200 && in[0].word()==stdHandle && out[0].size>=4) return 0;
    if (handle==stdHandle && sc==0x1d020000) {
        const char *path=in[1].string();
        if (registryFind(path,false)) return 17;
        auto *dir=registryFind(path,true);
        if (!dir) return 2;
        dir->directory=true;return 0;
    }
    if (handle==stdHandle && sc==0x1a020100 && out[0].size>=8) {
        auto *dir=registryFind(in[1].string(),false);
        if (!dir || !dir->directory || !readers) return 2;
        for (unsigned i=0;i<16;++i) {
            if (readers[i].file || readers[i].scratch) continue;
            readers[i].scratch=dir;readers[i].cursor=registryFiles;
            uint64_t id=i+1;memcpy(out[0].data,&id,8);return 0;
        }
        return 24;
    }
    if (handle==stdHandle && sc==0x18020000) {
        auto *file=registryFind(in[1].string(),false);
        if (!file || file->directory) return 2;
        file->name[0]=0;return 0;
    }
    if (handle==stdHandle && sc==0x1f030000 && in[0].word()==33) {
        auto *file=registryFind(in[1].string(),false);
        const char *dest=in[2].string();
        if (!file || file->directory || !registryPath(dest)) return 2;
        auto *old=registryFind(dest,false);
        if (old && old->directory) return 21;
        if (old) old->name[0]=0;
        memcpy(file->name,dest,strlen(dest)+1);return 0;
    }
    if (handle==stdHandle && sc==0x1f020100 && in[0].word()==31 && out[0].size>=96) {
        const char *name=in[1].string();
        auto *entry=registryFind(name,false);
        if (entry && entry->directory) {
            uint32_t mode=0040755,links=2;
            uint64_t ino=entry->inode;
            memcpy(out[0].data+16,&ino,8);memcpy(out[0].data+24,&mode,4);
            memcpy(out[0].data+28,&links,4);return 0;
        }
        uint32_t fd=0;
        int rc=openSensorInput(in[1].string(),"r",(uint8_t *)&fd);
        if (rc) return rc;
        auto &r=readers[fd-1];
        uint32_t mode=0100444;
        memcpy(out[0].data+24,&mode,4);
        memcpy(out[0].data+40,&r.size,8);
        if (r.file) sheng_fw_close(r.file);
        r={};
        return 0;
    }
    if (handle!=stdHandle || in[0].size<4) return 0x14;
    if (sc==0x30100 && out[0].size>=4)
        return openSensorInput(in[1].string(),in[2].string(),out[0].data);
    if (sc==0x13050100 && out[0].size>=4)
        return openSensorInput(in[3].string(),in[4].string(),out[0].data);
    unsigned fd=in[0].word();
    if (!readers || !fd || fd>16 || (!readers[fd-1].file && !readers[fd-1].scratch)) return 2;
    auto &r=readers[fd-1];
    if (r.scratch && r.scratch->directory) {
        if (sc==0x1b010000) {r={};return 0;}
        if (sc!=0x1c010100 || out[0].size<264) return 14;
        unsigned length=(unsigned)strlen(r.scratch->name);
        while (r.cursor) {
            auto *item=r.cursor;r.cursor=item->next;
            if (strncmp(r.scratch->name,item->name,length) || item->name[length]!='/') continue;
            const char *base=item->name+length+1;
            if (!*base || strchr(base,'/')) continue;
            memcpy(out[0].data,&item->inode,4);
            memcpy(out[0].data+4,base,strlen(base)+1);return 0;
        }
        uint32_t eof=1;memcpy(out[0].data+260,&eof,4);return 0;
    }
    if (r.scratch) r.size=r.scratch->size;
    switch (sc) {
    case 0x02010000:
    case 0x17010000:return 0;
    case 0x05020100: {
        unsigned n=in[0].word(4);
        if (!r.scratch || !r.writable || in[0].size<8 || n>in[1].size || out[0].size<8) return 14;
        if (r.append) r.position=r.size;
        if (!registryWrite(r.scratch,(unsigned)r.position,in[1].data,n)) return 28;
        r.position+=n;r.size=r.scratch->size;memcpy(out[0].data,&n,4);return 0;
    }
    case 0x03010000:
        if (r.file) sheng_fw_close(r.file);
        r={};return 0;
    case 0x0b010000:
        r.position=0;return 0;
    case 0x0a010100:
        if (out[0].size<8) return 14;
        memcpy(out[0].data,&r.size,8);return 0;
    case 0x08010100:
    case 0x0c010100:
    case 0x0d010100: {
        if (out[0].size<4) return 14;
        uint32_t value=sc==0x08010100?(uint32_t)r.position:(sc==0x0c010100 && r.position>=r.size);
        memcpy(out[0].data,&value,4);return 0;
    }
    case 0x09010000: {
        if (in[0].size<12) return 14;
        unsigned origin=in[0].word(8);
        if (origin>2) return 14;
        int64_t target=int64_t(origin==1?r.position:origin==2?r.size:0)+(int32_t)in[0].word(4);
        if (target<0 || (uint64_t)target>r.size) return 14;
        r.position=(uint64_t)target;return 0;
    }
    case 0x04010200:
    case 0x14010200: {
        bool line=sc==0x14010200;
        uint32_t requested=in[0].word(4);
        if (in[0].size<8 || requested>out[1].size || (line && !requested) ||
            out[0].size<(line?4u:8u)) return 14;
        uint32_t n=requested-(line?1:0);
        uint64_t left=r.position<r.size?r.size-r.position:0;
        if (n>left) n=(uint32_t)left;
        if (n && r.scratch) memcpy(out[1].data,r.scratch->bytes+r.position,n);
        else if (n && sheng_fw_read(r.file,r.position,out[1].data,n)) return 1;
        if (line) {
            for (unsigned j=0;j<n;++j) if (out[1].data[j]=='\n') {n=j+1;break;}
            memset(out[1].data+n,0,requested-n);
        }
        if (r.scratch) r.scratch->bytesRead+=n;
        r.position+=n;
        uint32_t eof=r.position>=r.size && (line?!n:n<requested);
        memcpy(out[0].data,line?&eof:&n,4);
        if (!line) memcpy(out[0].data+4,&eof,4);
        return 0;
    }
    default:return 0x14;
    }
}
static int dispatchSensorRequest(uint32_t handle,uint32_t sc,uint8_t *request,unsigned size,
                                 uint8_t *reply,unsigned cap,unsigned *used) {
    unsigned ni=(sc>>16)&255,no=(sc>>8)&255;
    if (!ni || ni>5 || no>2 || (sc&255)) return 14;
    SensorBuffer in[5]={},out[2]={};
    unsigned at=0,produced=0;
    for (unsigned i=0;i<ni+no;++i) {
        if (at>size || size-at<4) return 14;
        uint32_t n;memcpy(&n,request+at,4);at+=4;
        if (i<ni) {
            if (n) at=(at+7)&~7u;
            if (at>size || n>size-at) return 14;
            in[i]={request+at,n};at+=n;
        } else {
            if (produced>cap || cap-produced<4) return 14;
            memcpy(reply+produced,&n,4);produced+=4;
            if (n) produced=(produced+7)&~7u;
            if (produced>cap || n>cap-produced) return 14;
            out[i-ni]={reply+produced,n};produced+=n;
        }
    }
    int rc=sensorFileMethod(handle,sc,in,out);
    *used=rc?0:produced;
    return rc;
}
