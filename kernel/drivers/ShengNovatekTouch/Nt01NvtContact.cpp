#include "Nt01NvtContact.h"
namespace nt01touch {
Status decode(const uint8_t *b,size_t length,unsigned count,State &state,Changes &changes) {
    if(!b || length!=frameBytes)return Status::length;
    if(!count || count>maxFingers || (state.mask>>count))return Status::configuration;
    bool recovery=true,handshake=true;
    for(unsigned i=1;i<=6;i++){
        recovery &= b[i]==0xfd || b[i]==0xfe;
        handshake &= b[i]==0x77;
    }
    if(recovery || handshake)return Status::special;
    unsigned checksum=0;
    for(unsigned i=1;i<=65;i++)checksum+=b[i];
    if(checksum&255)return Status::integrity;
    State next{};
    Changes change{};
    for(unsigned i=0;i<count;i++){
        const auto *r=b+1+6*i;
        const unsigned id=r[0]>>3;
        const unsigned status=r[0]&7;
        if(!id || id>count || (status!=1 && status!=2))continue;
        RawPoint point{static_cast<uint16_t>((unsigned(r[1])<<8)|r[2]),
                       static_cast<uint16_t>((unsigned(r[3])<<8)|r[4])};
        if((point.x>>4)>0x464 || (point.y>>7)>0xe0)continue;
        const unsigned slot=id-1;
        const auto bit=static_cast<uint16_t>(1u<<slot);
        if(next.mask&bit)return Status::duplicate;
        next.mask|=bit;next.slots[slot]=point;
        if(!(state.mask&bit))change.down|=bit;
        else if(point.x!=state.slots[slot].x || point.y!=state.slots[slot].y)change.move|=bit;
    }
    change.up=static_cast<uint16_t>(state.mask&~next.mask);
    changes=change;state=next;
    return Status::ok;
}
bool publish(const State &state,const Mailbox &box,Calibrate map,void *mapping) {
    if(!box.sequence || !box.count || !box.ids || !box.xs || !box.ys || !map ||
       (state.mask>>maxFingers))return false;
    int ids[maxFingers],xs[maxFingers],ys[maxFingers];
    unsigned count=0;
    for(unsigned i=0;i<maxFingers;i++){
        if(!(state.mask&(1u<<i)))continue;
        if(count==box.capacity || !map(mapping,state.slots[i].x,state.slots[i].y,&xs[count],&ys[count]))return false;
        ids[count++]=int(i+1);
    }
    const auto seq=__atomic_load_n(box.sequence,__ATOMIC_RELAXED);
    if(seq&1)return false;
    __atomic_store_n(box.sequence,seq+1,__ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for(unsigned i=0;i<count;i++){
        __atomic_store_n(box.ids+i,ids[i],__ATOMIC_RELAXED);
        __atomic_store_n(box.xs+i,xs[i],__ATOMIC_RELAXED);
        __atomic_store_n(box.ys+i,ys[i],__ATOMIC_RELAXED);
    }
    __atomic_store_n(box.count,count,__ATOMIC_RELAXED);
    __atomic_store_n(box.sequence,seq+2,__ATOMIC_RELEASE);
    if(box.sink)box.sink(box.cookie);
    return true;
}
Status consume(const uint8_t *bytes,size_t size,unsigned slots,State &state,Changes &changes,
               const Mailbox &box,Calibrate map,void *calibration){
    State pending=state;Changes delta{};
    const auto rc=decode(bytes,size,slots,pending,delta);
    if(rc!=Status::ok)return rc;
    if(!publish(pending,box,map,calibration))return Status::publication;
    state=pending;changes=delta;return Status::ok;
}

}
