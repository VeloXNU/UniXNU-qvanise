#pragma once
#include "GmuStartPump.h"
// Transport is tied to one in-flight START. Header and two rings are
// synchronized separately; do not clean firmware-owned message payloads.
template<typename Io,typename Memory>
struct Nt01StartQueue {
    Io &io; Memory &mem;
    volatile uint32_t *cmd,*msg,*tx,*rx;
    unsigned expectedTx,readAt=0,consumed=0;
    bool broken=false;
    Nt01StartQueue(Io &i,Memory &m,volatile uint32_t *w,unsigned sentAt)
        :io(i),mem(m),cmd(w+6),msg(w+18),tx(w+212),rx(w+1236),expectedTx(sentAt){}
    bool fail(){broken=true;return false;}
    bool wait(GmuStartPump::Packet &packet){
        const auto start=boardTicks();
        do {
            if(io.fatal())return fail();
            const auto interrupt=loadGpuClock(io.core+0x192);
            if(interrupt&1)write(io.core+0x191,1);
            if(mem.acquireDeviceWrites(0,12288))return fail();
            const unsigned r=msg[10],w=msg[11],c=cmd[10],p=cmd[11];
            if((r|w|c|p)>=1024 || ((r|w|c|p)&3) || p!=expectedTx)return fail();
            if(r!=w){
                const unsigned used=(w-r)&1023,sz=(rx[r]>>8)&255;
                if(!sz||sz>16||used<((sz+3)&~3u)||c!=p)return fail();
                packet.size=sz;
                for(unsigned j=0;j<sz;j++)packet.words[j]=rx[(r+j)&1023];
                readAt=r;consumed=(sz+3)&~3u;
                return true;
            }
            IODelay(10);
        }while(boardTicks()-start<19200000);
        return false;
    }
    bool retire(){
        if(!consumed||msg[10]!=readAt)return fail();
        __asm__ volatile("dmb oshst":::"memory");
        msg[10]=(readAt+consumed)&1023u;consumed=0;
        if(mem.publishForDevice(0,4096,true))return fail();
        return true;
    }
    bool retireAndSend(const uint32_t (&reply)[12]){
        if(!consumed || msg[10]!=readAt || cmd[10]!=expectedTx || cmd[11]!=expectedTx)return fail();
        for(unsigned j=0;j<12;j++)tx[(expectedTx+j)&1023]=reply[j];
        __asm__ volatile("dmb oshst":::"memory");
        expectedTx=(expectedTx+12)&1023u;
        cmd[11]=expectedTx;msg[10]=(readAt+consumed)&1023u;consumed=0;
        if(mem.publishForDevice(0,8192,true))return fail();
        __asm__ volatile("dsb sy":::"memory");write(io.core+0x194,1);
        return true;
    }
};

