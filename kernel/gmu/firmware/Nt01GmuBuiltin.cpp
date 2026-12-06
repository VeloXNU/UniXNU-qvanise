// Source, copyright and firmware notices travel with the boot-image build.
#include "Nt01GmuRelease.h"
#include <IOKit/IOLib.h>
extern "C" size_t lz4raw_decode_buffer(uint8_t *,size_t,const uint8_t *,size_t,void *);
#include "FirmwareBytes.inc"

namespace Nt01GmuRelease {
static Prepared imagePlan{};
static unsigned state=0;
const Prepared *published() {
    return __atomic_load_n(&state,__ATOMIC_ACQUIRE)==2?&imagePlan:nullptr;
}
unsigned prepareBuiltin(uint32_t chip) {
    unsigned idle=0;
    if (__atomic_compare_exchange_n(&state,&idle,1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        // The XNU data heap keeps the validated images alive for all future consumers.
        constexpr unsigned total=GmuBytes+SqeBytes+AqeBytes;
        uint8_t *raw=static_cast<uint8_t *>(IOMallocData(total));
        Status status=Status::InvalidInput;
        if (raw) {
            Images images={{raw,GmuBytes},{raw+GmuBytes,SqeBytes},{raw+GmuBytes+SqeBytes,AqeBytes}};
            if (lz4raw_decode_buffer(raw,GmuBytes,Gmu,sizeof(Gmu),nullptr)==GmuBytes &&
                lz4raw_decode_buffer(raw+GmuBytes,SqeBytes,Sqe,sizeof(Sqe),nullptr)==SqeBytes &&
                lz4raw_decode_buffer(raw+GmuBytes+SqeBytes,AqeBytes,Aqe,sizeof(Aqe),nullptr)==AqeBytes)
                status=prepare(chip,images,imagePlan);
            if (status!=Status::Ok) IOFreeData(raw,total);
        }
        __atomic_store_n(&state,status==Status::Ok?2:3+static_cast<unsigned>(status),__ATOMIC_RELEASE);
    }
    return __atomic_load_n(&state,__ATOMIC_ACQUIRE);
}
}
