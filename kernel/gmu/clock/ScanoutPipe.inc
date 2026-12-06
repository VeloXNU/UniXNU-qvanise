#include "DisplayDomain.inc"
namespace {
volatile uint32_t *pipeArchive=nullptr;
constexpr unsigned pipeBase[]={0x5000,0x7000,0x9000,0xb000,0x25000,0x27000,0x29000,0x2b000,0x2d000,0x2f000};
constexpr unsigned fetchBit[]={16,17,18,19,0,1,2,3,4,5};
struct Field { unsigned ext,pos,width,extra; };
constexpr Field mixRegular[]={{0,0,3,1},{0,3,3,4},{0,6,3,16},{0,26,3,64},{0,18,3,1<<16},{0,21,3,1<<18},{2,0,4,0},{2,4,4,0},{4,0,4,0},{4,4,4,0}};
constexpr Field mixSecond[]={{3,0,4,0},{3,4,4,0},{3,8,4,0},{3,12,4,0},{2,8,4,0},{2,12,4,0},{2,16,4,0},{2,20,4,0},{4,8,4,0},{4,12,4,0}};
bool staged(const uint32_t cfg[5],const Field &f){
    return (cfg[1]&f.extra) || ((cfg[f.ext]>>f.pos)&((1U<<f.width)-1));
}
void mixerSources(const ReadWindow &ctl, unsigned lm,uint32_t &first,uint32_t &second){
    uint32_t cfg[]={ctl.get(lm==5?0x24:lm*4),ctl.get(0x40+lm*4),ctl.get(0x70+lm*4),
                    ctl.get(0xa0+lm*4),ctl.get(0xb8+lm*4)};
    for(unsigned i=0;i<10;++i){
        if(staged(cfg,mixRegular[i]))first|=1U<<i;
        if(staged(cfg,mixSecond[i]))second|=1U<<i;
    }
}
}
extern "C" void nt01_arm_display_pipes(volatile uint32_t *r){__atomic_store_n(&pipeArchive,r,__ATOMIC_RELEASE);}
extern "C" __attribute__((noinline)) void nt01_observe_display_pipes(IOService *client,IODeviceMemory *mdp,const ReadWindow *dsi,volatile uint32_t *scan){
    auto invocation=currentPanelCall();
    auto r=invocation?invocation->pipes:__atomic_load_n(&pipeArchive,__ATOMIC_ACQUIRE);
    if(!r||r[1]!=scan[1]||r[2]!=~r[1]||scan[4]!=5||scan[12]!=0xa0000000||
       scan[26]!=3||scan[27]<3||scan[28]<3||!(scan[30]&(1U<<16))||!(scan[31]&1)||scan[31]>>31)return;
    scanPhase(r,1);
    ReadWindow ctl[6],pipe[10];
    uint32_t selected=0;
    for(unsigned i=0;i<6;++i){
        if(!ctl[i].attach(mdp,0xae00000,0x16000+i*0x1000,0x138))return;
        auto c=r+8+8*i;
        c[0]=ctl[i].get(0xf4);c[1]=ctl[i].get(0x134);c[2]=ctl[i].get(0xfc);c[3]=ctl[i].get(0x18);c[4]=ctl[i].get(0x14);
        if(c[0]&6){
            for(unsigned m=0;m<6;++m){
                uint32_t a=0,b=0;mixerSources(ctl[i],m,a,b);
                if(a||b)c[7]|=1U<<m;
                c[5]|=a;c[6]|=b;
            }
            selected|=c[5]|c[6];
            for(unsigned k=0;k<10;++k)if(c[2]&(1U<<fetchBit[k]))selected|=1U<<k;
        }
        r[5]=i+1;
    }
    r[6]=selected;scanPhase(r,2);
    unsigned count=0, ids[4]{};
    for(unsigned i=0;i<10;++i){
        if(!(selected&(1U<<i)))continue;
        if(count==4){r[111]=1;return;}
        if(!pipe[i].attach(mdp,0xae00000,pipeBase[i],0x180))return;
        auto p=r+56+13*count++;p[0]=i;p[1]=pipe[i].get(0x70);
        ids[count-1]=i;
        if(!(p[1]&15)){
            p[2]=pipe[i].get(0x14);p[3]=pipe[i].get(0x24);
            p[4]=pipe[i].get(0x00);p[5]=pipe[i].get(0x08);
            p[6]=pipe[i].get(0x0c);p[7]=pipe[i].get(0x10);
            p[8]=pipe[i].get(0x30);p[9]=pipe[i].get(0x34);p[10]=pipe[i].get(0x38);
            p[11]=pipe[i].get(0x170);
        }
        r[7]=count;
    }
    scanPhase(r,3);
    r[108]=dsi[0].get(0xac);
    for(unsigned wait=0;wait<160;++wait){r[109]=dsi[0].get(0xac);if(r[109]!=r[108])break;IODelay(100);}
    if(r[109]==r[108])return;
    uint32_t stable=0;
    for(unsigned i=0;i<6;++i){
        auto c=r+8+8*i;
        if(ctl[i].get(0xf4)==c[0]&&ctl[i].get(0x134)==c[1]&&ctl[i].get(0xfc)==c[2])stable|=1U<<i;
    }
    for(unsigned n=0;n<count;++n){
        auto p=r+56+13*n;auto &src=pipe[ids[n]];
        if(!(p[1]&15)&&!(src.get(0x70)&15))p[12]=src.get(0x14);
    }
    r[110]=stable;scanPhase(r,4);
    nt01_display_route_status(client,mdp,dsi,scan,r);
}
