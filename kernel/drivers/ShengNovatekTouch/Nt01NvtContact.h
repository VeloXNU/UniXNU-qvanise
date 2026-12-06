#pragma once
#include <stddef.h>
#include <stdint.h>
namespace nt01touch {
constexpr unsigned maxFingers=10,frameBytes=109;
struct RawPoint { uint16_t x,y; };
struct State { uint16_t mask=0;RawPoint slots[maxFingers]{}; };
enum class Status {ok,length,configuration,integrity,special,invalidId,duplicate,coordinates,publication};
struct Changes {uint16_t down=0,move=0,up=0;};
// Caller supplies a completed, successful normal-mode transfer (not a gesture/pen-only packet)
// and the driver's established slot count. Invalid frames leave both outputs unchanged.
Status decode(const uint8_t*,size_t,unsigned configuredSlots,State&,Changes&);
using Calibrate=bool(*)(void*,uint16_t rawX,uint16_t rawY,int *x,int *y);
using Sink=void(*)(void*);
// Pass the actual touch mailbox storage used by NativeHidInput. Caller serializes writers.
// A calibrated empty snapshot publishes an explicit release; failed mapping publishes nothing.
struct Mailbox {volatile uint32_t *sequence,*count;volatile int *ids,*xs,*ys;size_t capacity;Sink sink;void *cookie;};
bool publish(const State&,const Mailbox&,Calibrate,void *calibration);
Status consume(const uint8_t*,size_t,unsigned,State&,Changes&,const Mailbox&,Calibrate,void*);
}
