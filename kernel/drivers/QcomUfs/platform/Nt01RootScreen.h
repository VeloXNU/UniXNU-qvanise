// The NT01 BSD hook emits the actual ioctl result; it never changes the result.
#pragma once
extern "C" unsigned char iso_font[256 * 16];

namespace Nt01RootScreen {
constexpr unsigned Width=1800, Height=2880, Stride=7200, Top=1640, Rows=620;
constexpr uint64_t Physical=0xe3940000ULL;
constexpr unsigned Capacity=1744, Columns=53;

static bool geometry(uint64_t physical,uint64_t width,uint64_t height,uint64_t stride,
                     uint64_t depth,uint64_t rotate,uint64_t display)
{
    return physical==Physical && width==Width && height==Height && stride==Stride &&
           depth==32 && rotate==0 && display==1;
}

static unsigned char lower(unsigned char c)
{
    return c>='A' && c<='Z' ? c+('a'-'A') : c;
}
static bool contains(const volatile uint8_t *s,unsigned n,const char *needle)
{
    unsigned len=0;
    while(needle[len]) ++len;
    for(unsigned i=0;i+len<=n;++i) {
        unsigned j=0;
        while(j<len && lower(s[i+j])==static_cast<unsigned char>(needle[j])) ++j;
        if(j==len) return true;
    }
    return false;
}

struct Line {const volatile uint8_t *bytes; unsigned count;};
static Line selectLine(const volatile uint32_t *pre,const volatile uint32_t *post,uint32_t tag,int status)
{
    Line best={nullptr,0};
    if(!pre || !post) return best;
    if(pre[0]!=0x4c475335 || post[0]!=0x4c475335 || pre[1]!=tag || post[1]!=tag ||
       pre[2]!=~tag || post[2]!=~tag || pre[3]!=2 || post[3]!=4 || post[4]!=(uint32_t)status ||
       (pre[9]&3)!=3 || (post[9]&7)!=7 || pre[5]!=0x63061 || post[5]!=pre[5] ||
       pre[6]!=post[6] || post[6]==0 || post[6]>1024*1024 || pre[7]>=post[6] || post[7]>=post[6] ||
       pre[7]!=pre[11] || post[7]!=post[11]) return best;
    unsigned count=post[8],delta=post[10],ring=post[6];
    if(!delta || delta!=(post[7]+ring-pre[7])%ring || count>Capacity || count>ring) return best;
    const volatile uint8_t *p=reinterpret_cast<const volatile uint8_t *>(post+12);
    unsigned i=delta<count ? count-delta : 0;
    if(!i || (p[i-1]!='\n' && p[i-1]!=0))
        while(i<count && p[i++]!='\n') {}
    unsigned bestScore=0;
    while(i<count) {
        unsigned begin=i;
        while(i<count && p[i]!='\n') ++i;
        if(i==count) break; // A line in flight is not a complete message.
        unsigned len=i-begin;
        if(len && p[begin+len-1]=='\r') --len;
        ++i;
        const volatile uint8_t *line=p+begin;
        bool ascii=len>0;
        for(unsigned c=0;c<len;++c) if(line[c]<32 || line[c]>126) ascii=false;
        if(!ascii) continue;
        unsigned score=contains(line,len,"apfs") || contains(line,len,"root_hash") ||
                       contains(line,len,"arv") || contains(line,len,"seal") ? 1 : 0;
        if(contains(line,len,"root hash") || contains(line,len,"authentication")) score=2;
        if(score && (contains(line,len,"fail") || contains(line,len,"invalid") ||
                     contains(line,len,"broken") || contains(line,len,"mismatch"))) score=3;
        if(score && score>=bestScore) {bestScore=score; best={line,len};}
    }
    return best;
}

// Native XNU console font is LSB-left. Frame is an independently retained kernel
// mapping of exactly Rows scan lines. The renderer has no ownership of other rows.
static void text(volatile uint32_t *frame,unsigned y,unsigned scale,const volatile uint8_t *s,unsigned len)
{
    const unsigned left=40, glyph=8*scale;
    if(!frame || !s || scale==0 || scale>7 || y+16*scale>Rows) return;
    for(unsigned ch=0;ch<len && left+(ch+1)*glyph<=Width;++ch) {
        unsigned c=s[ch];
        if(c<32 || c>126) c='?';
        for(unsigned row=0;row<16;++row) {
            unsigned bits=iso_font[c*16+row];
            for(unsigned sy=0;sy<scale;++sy) {
                volatile uint32_t *out=frame+(y+row*scale+sy)*(Stride/4)+left+ch*glyph;
                for(unsigned bit=0;bit<8;++bit) {
                    uint32_t color=(bits&(1U<<bit)) ? 0x00ffffffU : 0;
                    for(unsigned sx=0;sx<scale;++sx) *out++=color;
                }
            }
        }
    }
}
static void label(volatile uint32_t *frame,unsigned y,unsigned scale,const char *str)
{
    unsigned n=0;while(str[n]) ++n;
    text(frame,y,scale,reinterpret_cast<const uint8_t *>(str),n);
}
static void draw(volatile uint32_t *frame,int status,Line line)
{
    if(!frame) return;
    for(unsigned i=0;i<Width*Rows;++i) frame[i]=0;
    label(frame,0,7,"XNU  ROOTAUTH RETURN");
    char error[32];
    snprintf(error,sizeof(error),"ERRNO %d",status);
    label(frame,112,7,error);
    if(!line.bytes || !line.count) {
        label(frame,258,4,"NO COMPLETE APFS LINE IN SAMPLE");
        return;
    }
    label(frame,234,3,"XNU MSGBUF");
    // Five rows. An overlong log shows its last four rows as an explicit excerpt.
    unsigned pos=0;
    if(line.count>Columns*5) {
        label(frame,292,4,"[... excerpt ...]");
        pos=line.count-Columns*4;
    }
    unsigned row=pos?1:0;
    while(pos<line.count && row<5) {
        unsigned n=line.count-pos<Columns?line.count-pos:Columns;
        if(pos+n<line.count) {
            for(unsigned i=n;i>Columns/2;--i) if(line.bytes[pos+i-1]==' ') {n=i;break;}
        }
        // For the last row use the entire remaining column capacity.
        if(row==4 && line.count-pos<=Columns) n=line.count-pos;
        text(frame,292+row*65,4,line.bytes+pos,n);
        pos+=n;++row;
    }
}
#ifndef NT01_ROOT_SCREEN_HOST
static OSSharedPtr<IOMemoryMap> retained;
static void prepare()
{
    if(retained) return;
    PE_Video v={};
    if(PE_current_console(&v) || !geometry(v.v_baseAddr,v.v_width,v.v_height,v.v_rowBytes,
                                           v.v_depth,v.v_rotate,v.v_display)) return;
    const uint64_t phys=Physical+uint64_t(Top)*Stride, bytes=uint64_t(Rows)*Stride;
    IODeviceMemory *mem=IODeviceMemory::withRange(phys,bytes);
    if(!mem) return;
    OSSharedPtr<IOMemoryMap> map(mem->map(kIOMapAnywhere|kIOMapInhibitCache),OSNoRetain);
    mem->release();
    if(!map || !map->getVirtualAddress() || map->getLength()!=bytes || map->getPhysicalAddress()!=phys) return;
    retained=map;
}
static void finish(const volatile uint32_t *pre,const volatile uint32_t *post,uint32_t tag,int status)
{
    if(!retained) return;
    auto frame=reinterpret_cast<volatile uint32_t *>(retained->getVirtualAddress());
    draw(frame,status,selectLine(pre,post,tag,status));
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif
}
