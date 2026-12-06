#pragma once
#include "GmuStartReply.h"
namespace GmuStartPump {
enum class Stop {Timeout,Pending,Invalid,Transport,Started,Limit};
struct Packet {uint32_t words[16];unsigned size;};
struct Result {Stop stop;unsigned replies;uint32_t header;Packet last;uint32_t kinds[2];};
// Queue holds a 1s per-response deadline and checks producer/consumer indices.
// The caller retains every provider until both masters have stopped.
template<class Queue,class Resolve>
Result run(Queue &queue,uint32_t start,unsigned hostSeq,Resolve resolve){
    Result r{Stop::Timeout,0,0,{},{}};
    struct Key {unsigned kind=0,handle=0;GmuStartReply::DualScratch lease{};};
    Key prior[32]{};unsigned used=0;
    for(unsigned n=0;n<48;n++){
        Packet msg{};
        if(!queue.wait(msg))return r;
        if(!msg.size || msg.size>16 || ((msg.words[0]>>8)&255)!=msg.size){
            r.stop=Stop::Invalid;return r;
        }
        r.last=msg;const unsigned header=msg.words[0],id=header&255,type=(header>>16)&15;
        if(type==1){
            if(id!=10 || msg.size<3 || msg.words[1]!=start || msg.words[2]==0xffffffffu){r.stop=Stop::Invalid;return r;}
            r.stop=queue.retire()?Stop::Started:Stop::Transport;return r;
        }
        if(type!=0 || id!=20){r.stop=Stop::Pending;return r;}
        GmuStartReply::DualScratch lease{};
        if(!resolve(msg,lease)){r.stop=Stop::Pending;return r;}
        uint32_t reply[12]{};
        unsigned index=0;
        for(;index<used;index++)if(prior[index].kind==msg.words[5] && prior[index].handle==msg.words[7])break;
        bool valid=index<32 && GmuStartReply::encode(msg.words,msg.size,hostSeq,lease,reply);
        for(unsigned j=0;j<used;j++){
            const bool sameGpu=(lease.gpuVa!=0 && prior[j].lease.gpuVa==lease.gpuVa);
            const bool sameGmu=(lease.gmuVa!=0 && prior[j].lease.gmuVa==lease.gmuVa);
            const bool expectSame=((lease.gpuVa!=0)==(prior[j].lease.gpuVa!=0)) && (!lease.gpuVa || sameGpu) &&
                                  ((lease.gmuVa!=0)==(prior[j].lease.gmuVa!=0)) && (!lease.gmuVa || sameGmu);
            if(j==index?!expectSame:(sameGpu || sameGmu))valid=false;
        }
        if(!valid){r.stop=Stop::Invalid;return r;}
        if(!queue.retireAndSend(reply)){r.stop=Stop::Transport;return r;}
        if(index==used){prior[index]={msg.words[5],msg.words[7],lease};++used;}r.header=reply[0];if(r.replies<8)r.kinds[r.replies/4]|=(msg.words[5]&255)<<((r.replies%4)*8);++r.replies;
        if(++hostSeq>4095){r.stop=Stop::Limit;return r;}
    }
    r.stop=Stop::Limit;return r;
}
}
