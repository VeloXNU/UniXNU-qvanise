#pragma once
#include "Nt01VrmRead.h"
namespace Nt01ColdCx {
using Nt01Vrm::Reg;
constexpr uint32_t msgid=0x10108;
struct Spec {unsigned address,selector,level;};
constexpr Spec permitted[]={{0x30000,9,480},{0x30080,6,384},{0x30010,9,480}};
constexpr Reg Data=static_cast<Reg>(0x3c),CmdStatus=static_cast<Reg>(0x40);
// Bound to the full same-board CMD DB row; a missing or shorter table must
// not turn a lower corner into an apparent pre-sync ceiling.
inline bool identity(unsigned i,uint32_t addr,const uint16_t *words,unsigned count) {
    constexpr uint16_t wide[]={0,16,64,128,192,256,320,384,416,480,0,0,0,0,0,0};
    constexpr uint16_t mm[]={0,56,64,128,192,256,384,0,0,0,0,0,0,0,0,0};
    if(i>=3||addr!=permitted[i].address||!words||count!=16)return false;
    for(unsigned j=0;j<count;++j)if(words[j]!=(i==1?mm[j]:wide[j]))return false;
    return true;
}
struct State{unsigned index=3;uint32_t oldId=0,oldAddress=0,oldData=0,rawStatus=0,restored=0;bool touched=false,triggered=false,retired=false;};
template<class Bus>bool restore(Bus &b,State &s){
    using namespace Nt01Vrm;
    bool ok=set(b,Control,0);
    ok=set(b,CmdEnable,0)&&ok;
    ok=set(b,Address,s.oldAddress)&&ok;
    ok=set(b,Data,s.oldData)&&ok;
    ok=set(b,MsgId,s.oldId)&&ok;
    s.restored=ok;return ok;
}
template<class Bus>Nt01Vrm::Result issue(Bus &b,State &s){
    using namespace Nt01Vrm;
    if(s.index>=3 || s.touched || b.read(IrqEnable)!=1 || b.read(IrqStatus) || b.read(Status)!=1 || b.read(CmdEnable) || b.read(Control))return Result::Refused;
    s.oldId=b.read(MsgId);s.oldAddress=b.read(Address);s.oldData=b.read(Data);s.touched=true;
    if(!set(b,MsgId,msgid)||!set(b,Address,permitted[s.index].address)||!set(b,Data,permitted[s.index].selector)||!set(b,CmdEnable,1)||!set(b,Control,Amc))
        return restore(b,s)?Result::Refused:Result::Quarantined;
    s.triggered=true;b.write(Control,Amc|Trigger);return Result::Triggered;
}
template<class Bus>bool retire(Bus &b,State &s){
    using namespace Nt01Vrm;
    if(!s.triggered||s.retired||!(b.read(IrqStatus)&1)||b.read(Status)!=1||b.read(CmdEnable)!=1||
        b.read(MsgId)!=msgid||b.read(Address)!=permitted[s.index].address||b.read(Data)!=permitted[s.index].selector)return false;
    s.rawStatus=b.read(CmdStatus);
    if(!set(b,Control,b.read(Control)&~Trigger)||!restore(b,s))return false;
    b.write(IrqClear,1);
    if(b.read(IrqStatus)&1)return false;
    s.retired=true;return true;
}
}
