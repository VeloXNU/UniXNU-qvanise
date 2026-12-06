// The source IOSurface owns its pitch. The display owns a separate linear target.
#pragma once
#include <stdint.h>
#include <stddef.h>
template<class Copier> bool nt01CopyVisibleBGRA(unsigned w,unsigned h,uint32_t format,unsigned planes,
    uint64_t sourcePitch,uint64_t sourceBytes,uint64_t targetPitch,uint64_t targetBytes,Copier copyRow){
    if(!w||!h||format!=0x42475241||planes)return false;
    const uint64_t row=uint64_t(w)*4;
    auto valid=[&](uint64_t pitch,uint64_t bytes){
        return pitch>=row && bytes>=row && uint64_t(h-1)<=(bytes-row)/pitch;
    };
    if(!valid(sourcePitch,sourceBytes)||!valid(targetPitch,targetBytes))return false;
    for(unsigned y=0;y<h;++y){
        if(!copyRow(uint64_t(y)*sourcePitch,uint64_t(y)*targetPitch,row))return false;
    }
    return true;
}
