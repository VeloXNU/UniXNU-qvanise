#pragma once
#include "Nt01VrmRead.h"
namespace Nt01Acv {
using namespace Nt01Vrm;
constexpr uint32_t addr=0x50068, inherited=0x20000008, covered=0x20000009;
constexpr Reg Wait=static_cast<Reg>(0x20), Data=static_cast<Reg>(0x3c), CmdStatus=static_cast<Reg>(0x40);
struct Tx {uint32_t prevID,prevAddr,prevData,prevWait,word,rawStatus;bool touched,triggered,retired;};
template<class B>bool restore(B &b,Tx &t){
    bool ok=set(b,Control,0);
    ok=set(b,CmdEnable,0)&&ok;ok=set(b,Wait,t.prevWait)&&ok;
    ok=set(b,Data,t.prevData)&&ok;ok=set(b,Address,t.prevAddr)&&ok;ok=set(b,MsgId,t.prevID)&&ok;
    return ok;
}
template<class B>Result issue(B &b, Tx &t,uint32_t word){
    if((word!=(covered|0x40000000u)&&word!=(inherited|0x40000000u)) || t.touched ||
       b.read(IrqEnable)!=1 || b.read(IrqStatus) || b.read(Status)!=1 || b.read(CmdEnable) || b.read(Control))return Result::Refused;
    t.prevID=b.read(MsgId);t.prevAddr=b.read(Address);t.prevData=b.read(Data);t.prevWait=b.read(Wait);t.word=word;t.touched=true;
    if(!set(b,MsgId,0x10108)||!set(b,Address,addr)||!set(b,Data,word)||!set(b,Wait,t.prevWait|1)||
       !set(b,CmdEnable,1)||!set(b,Control,Amc))return restore(b,t)?Result::Refused:Result::Quarantined;
    t.triggered=true;b.write(Control,Amc|Trigger);return Result::Triggered;
}
template<class B>bool retire(B &b,Tx &t){
    if(!t.triggered||t.retired||!(b.read(IrqStatus)&1)||b.read(Status)!=1||b.read(CmdEnable)!=1||
       b.read(MsgId)!=0x10108||b.read(Address)!=addr||b.read(Data)!=t.word||b.read(Wait)!=(t.prevWait|1))return false;
    t.rawStatus=b.read(CmdStatus);
    if(!set(b,Control,b.read(Control)&~Trigger)||!restore(b,t))return false;
    b.write(IrqClear,1);if(b.read(IrqStatus)&1)return false;
    t.retired=true;return true;
}
}
