// The DSP generates registry files in volatile memory. Only the sensor
// namespace is accepted. Factory calibration is never supplied by this store.
struct RegistryFile {
    RegistryFile *next;
    char name[192];
    uint8_t *bytes;
    uint32_t size,capacity,inode,bytesRead;
    bool directory;
};
static RegistryFile *registryFiles;
static unsigned registryCount,registryBytes;
static const char registryRoot[] __attribute__((section("__DATA_CONST,__const"))) =
    "/mnt/vendor/persist/sensors";
static bool registryDirectory(const char *s) {
    if (!s || strncmp(s,registryRoot,sizeof(registryRoot)-1)) return false;
    const char *suffix=s+sizeof(registryRoot)-1;
    static const char nested[] __attribute__((section("__DATA_CONST,__const")))="/registry/registry";
    return !*suffix || !strcmp(suffix,nested) || !strcmp(suffix,nested+sizeof("/registry")-1);
}
static bool registryPath(const char *s) {
    static const char prefix[] __attribute__((section("__DATA_CONST,__const")))="/mnt/vendor/persist/sensors/";
    if (!s || strncmp(s,prefix,sizeof(prefix)-1) || !s[sizeof(prefix)-1] || strlen(s)>=192) return false;
    for (const char *p=s;*p;++p)
        if ((*p=='/' || *p=='.') && p[1]==*p) return false;
    return true;
}
static RegistryFile *registryFind(const char *name,bool create) {
    bool baseDir=registryDirectory(name);
    if (!baseDir && !registryPath(name)) return nullptr;
    for (auto *f=registryFiles;f;f=f->next) if (!strcmp(f->name,name)) return f;
    if ((!create && !baseDir) || registryCount>=1024) return nullptr;
    auto *f=(RegistryFile *)IOMallocData(sizeof(RegistryFile));
    if (!f) return nullptr;
    memset(f,0,sizeof(*f));memcpy(f->name,name,strlen(name)+1);
    f->next=registryFiles;registryFiles=f;f->inode=++registryCount;f->directory=baseDir;
    return f;
}
static bool registryWrite(RegistryFile *f,unsigned pos,const uint8_t *src,unsigned n) {
    if (pos>65536 || n>65536-pos) return false;
    if (!n) return true;
    unsigned end=pos+n;
    if (end>f->capacity) {
        unsigned cap=(end+255)&~255u;
        if (registryBytes+cap-f->capacity>2*1024*1024) return false;
        auto *v=(uint8_t *)IOMallocData(cap);
        if (!v) return false;
        memset(v,0,cap);
        if (f->bytes) {memcpy(v,f->bytes,f->size);IOFreeData(f->bytes,f->capacity);}
        registryBytes+=cap-f->capacity;f->bytes=v;f->capacity=cap;
    }
    // A second handle can truncate the file while this handle retains its offset.
    if (pos>f->size) memset(f->bytes+f->size,0,pos-f->size);
    memcpy(f->bytes+pos,src,n);
    if (end>f->size) f->size=end;
    return true;
}
// Preload a complete capture of defaults that this device's DSP generated
// from stock config in a cold run. Only the volatile registry is populated.
static bool preloadRegistry(const uint8_t *input,unsigned length) {
    if (registryFiles || length<4 || memcmp(input,"NSR1",4)) return false;
    unsigned at=4;
    while (at<length) {
        uint32_t pathSize,size;
        if (length-at<8) return false;
        memcpy(&pathSize,input+at,4);memcpy(&size,input+at+4,4);at+=8;
        if (!pathSize || pathSize>192 || pathSize>length-at) return false;
        const char *name=(const char *)input+at;
        if (strnlen(name,pathSize)!=pathSize-1 || !registryPath(name) || registryDirectory(name)) return false;
        at+=pathSize;
        if (size>65536 || size>length-at || registryFind(name,false)) return false;
        auto *file=registryFind(name,true);
        if (!file || !registryWrite(file,0,input+at,size)) return false;
        at+=size;
    }
    return registryCount>0;
}
static bool loadRegistryDefaults() {
    static const char name[] __attribute__((section("__DATA_CONST,__const"))) =
        "/private/var/ngpu/sensors/registry-defaults.bin";
    void *handle=nullptr;
    uint64_t size=0;
    int rc=sheng_fw_open(name,&handle,&size);
    if (rc) return false;
    uint8_t *bytes=nullptr;
    bool ok=false;
    if (size>4 && size<=2*1024*1024) {
        bytes=(uint8_t *)IOMallocData((size_t)size);
        if (bytes && !sheng_fw_read(handle,0,bytes,(size_t)size))
            ok=preloadRegistry(bytes,(unsigned)size);
    }
    if (bytes) IOFreeData(bytes,(size_t)size);
    sheng_fw_close(handle);
    if (!ok) {
        while (registryFiles) {
            auto *file=registryFiles;registryFiles=file->next;
            if (file->bytes) IOFreeData(file->bytes,file->capacity);
            IOFreeData(file,sizeof(*file));
        }
        registryCount=registryBytes=0;
    }
    static const char format[] __attribute__((section("__DATA_CONST,__const"))) =
        "NT01_REG_LOAD ok=%u files=%u bytes=%u\n";
    IOLog(format,(unsigned)ok,registryCount,(unsigned)size);
    return ok;
}
