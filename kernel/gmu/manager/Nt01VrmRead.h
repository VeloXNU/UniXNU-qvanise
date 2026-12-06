#pragma once
#include <stdint.h>
namespace Nt01Vrm {
enum Reg : unsigned {
    IrqEnable=0x00, IrqStatus=0x04, IrqClear=0x08, Control=0x24,
    Status=0x28, CmdEnable=0x2c, MsgId=0x34, Address=0x38,
    Response=0x44
};
constexpr uint32_t ReadId=0x108, Amc=1U<<16, Trigger=1U<<24;
enum class Result { Refused, Triggered, Quarantined };
struct State {
    uint32_t address, originalAddress, originalId, response;
    bool touched, triggered, consumed;
};
template<class Bus> bool set(Bus &b,Reg key,uint32_t value) {
    b.write(key,value);
    for (unsigned i=0;i<100;++i) if (b.read(key)==value) return true;
    return false;
}
// Only the inherited, enabled ACTIVE0 IRQ may be used. No IRQ_ENABLE or
// command-data writes, even on error. Read path never alters a resource vote.
template<class Bus> Result issueRead(Bus &b,State &s,uint32_t address) {
    if (s.touched || b.read(IrqEnable)!=1 || b.read(IrqStatus) ||
        b.read(Status)!=1 || b.read(CmdEnable) || b.read(Control)) return Result::Refused;
    s.address=address; s.originalAddress=b.read(Address);s.originalId=b.read(MsgId);
    s.touched=true;
    if (!set(b,MsgId,ReadId) || !set(b,Address,s.address) || !set(b,CmdEnable,1) || !set(b,Control,Amc)) {
        bool idle=set(b,Control,0);
        idle=set(b,CmdEnable,0)&&idle;
        idle=set(b,Address,s.originalAddress)&&idle;
        idle=set(b,MsgId,s.originalId)&&idle;
        return idle ? Result::Refused : Result::Quarantined;
    }
    s.triggered=true; b.write(Control,Amc|Trigger);
    return Result::Triggered;
}
template<class Bus> Result issue(Bus &b,State &s,uint32_t base) {
    if (!base || ((base>>16)&7)!=4 || (base&0xff) || base>UINT32_MAX-4) return Result::Refused;
    return issueRead(b,s,base+4);
}
template<class Bus> bool retire(Bus &b,State &s) {
    if (!s.triggered || s.consumed || !(b.read(IrqStatus)&1) || b.read(Status)!=1 ||
        b.read(CmdEnable)!=1 || b.read(Address)!=s.address || b.read(MsgId)!=ReadId) return false;
    s.response=b.read(Response);
    if (!set(b,Control,b.read(Control)&~Trigger) || !set(b,Control,0) ||
        !set(b,CmdEnable,0) || !set(b,Address,s.originalAddress) || !set(b,MsgId,s.originalId)) return false;
    b.write(IrqClear,1); // This owned single ticket only. Independent pending bits left untouched.
    if (b.read(IrqStatus)&1) return false;
    s.consumed=true;return true;
}
}
