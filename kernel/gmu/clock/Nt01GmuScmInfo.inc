// Fixed KGSL service lookup through Qualcomm's ordinary documented INFO ABI.
#include "QcomScm.h"
static void normalGpuCall(uint32_t *s,bool initialize){
    constexpr uint32_t gpuInitIdentifier=(2u<<24)|(0x28u<<8)|1u;
    const uint64_t origFn=qcom_scm_fn(initialize?0x28:6,1);
    const uint64_t origArginfo=qcom_scm_args(1,0,0,0);
    const uint64_t origArg0=initialize?11u:gpuInitIdentifier;
    QcomScmCallResult r={};
    nt01_scm_call(origFn,origArginfo,origArg0,0,0,0,30u,5u,&r);
    s[23]=r.resumes+1u;
    s[24]=static_cast<uint32_t>(r.x0);
    s[25]=static_cast<uint32_t>(r.x1);
    s[26]=r.x0==0?1u:2u;
}

static bool initNormalGpuService(){
    uint32_t v[27]{};auto s=handshakeObservation;
    normalGpuCall(v,false);s[3]=v[24];s[4]=v[25];
    if(v[26]!=1 || v[24] || v[25]>1){
        IOLog("NT01_GPU_SCM_FAIL step=query x0=0x%x x1=0x%x st=%u\n",v[24],v[25],v[26]);
        return false;
    }
    if(v[25]){
        bool ok=false;
        for(unsigned attempt=0;attempt<3;++attempt){
            normalGpuCall(v,true);s[5]=v[24];s[33]=v[25];
            if(v[26]==1 && !v[24]){ok=true;break;}
            IOLog("NT01_GPU_SCM_RETRY attempt=%u/3 x0=0x%x x1=0x%x st=%u\n",attempt+1u,v[24],v[25],v[26]);
            if(attempt<2u)IOSleep(50);
        }
        if(!ok){
            IOLog("NT01_GPU_SCM_FAIL step=init x0=0x%x x1=0x%x st=%u\n",v[24],v[25],v[26]);
            return false;
        }
    }
    s[6]=1;return true;
}
