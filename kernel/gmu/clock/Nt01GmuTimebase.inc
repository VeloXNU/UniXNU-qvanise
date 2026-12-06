#include "Nt01GmuScmInfo.inc"
// Gen7.9.x has separate seed registers and a coherent GMU-readable timer.
static inline uint64_t boardTicks(){
    uint64_t ticks;__asm__ volatile("isb\n\tmrs %0,cntpct_el0":"=r"(ticks)::"memory");return ticks;
}
static uint64_t readGmuAo(volatile uint32_t *p){
    auto hi=loadGpuClock(p+1),lo=loadGpuClock(p),last=loadGpuClock(p+1);
    if(hi!=last){lo=loadGpuClock(p);hi=last;}
    return (uint64_t(hi)<<32)|lo;
}
static void seedGmuAo(volatile uint32_t *p,uint64_t t){
    write(p,static_cast<uint32_t>(t));write(p+1,static_cast<uint32_t>(t>>32));
}
static void savePair(uint32_t *s,uint64_t t){s[0]=t;s[1]=t>>32;}
#include "Nt01GmuIrqs.inc"
#include "Nt01GmuRoleAudit.inc"
#include "Nt01GmuHandshake.inc"
template<class Ready> static void withTimebase(volatile uint32_t *seed,volatile uint32_t *counter,Ready ready){
    auto s=boardClockObservation;s[0]=0x544d5231;s[1]=1;
    auto sys0=boardTicks(),old=readGmuAo(counter);
    IODelay(50);auto old2=readGmuAo(counter),sys1=boardTicks();
    savePair(s+2,sys0);savePair(s+4,old);savePair(s+6,old2);
    if(sys1<=sys0 || old2<old)return;
    uint64_t total=0;
    auto prior=ml_set_interrupts_enabled(false);
    for(unsigned i=0;i<16;++i){
        auto t1=boardTicks(),t2=boardTicks();seedGmuAo(seed,t2);
        auto t3=boardTicks();
        if(t3>=t2 && t2>=t1 && (t3-t2)>=(t2-t1))total+=(t3-t2)-(t2-t1);
        ++s[8];
    }
    const auto skew=(total+8)/16;savePair(s+9,skew);
    auto now=boardTicks();seedGmuAo(seed,now+skew);
    IODelay(2); // Wait >=1 19.2MHz AO clock edge (52ns) so seed latches into counter before readback
    auto real=readGmuAo(counter),after=boardTicks();
    ml_set_interrupts_enabled(prior);
    savePair(s+11,now);savePair(s+13,real);savePair(s+15,after);
    IODelay(100);auto later=readGmuAo(counter);savePair(s+17,later);
    if(skew<19200 && real>=now-19200 && real<=after+19200 && later>real){
        handshakeObservation[2]=1;ready();
    }
    // Return the clock's original epoch, allowing the time spent in this lease.
    auto back=boardTicks();seedGmuAo(seed,old2==old?old:old+(back-sys0));
    auto restored=readGmuAo(counter);savePair(s+19,restored);savePair(s+21,back);
    s[1]=2;
}
