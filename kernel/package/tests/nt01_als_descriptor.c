// Decode the board descriptor as HID short items. Exercise the lux mapping
// and integrated-connection feature consumed by the Apple ALS plug-in.
#include <assert.h>
#include <stdint.h>
#include "../../drivers/ShengHidInput/Nt01AlsDescriptor.h"
#include "../Nt01SensorValue.h"

int main(void) {
    uint32_t globals[16]={0}, usage=0,inputs=0,features=0;
    unsigned depth=0,collections=0;
    for (unsigned i=0;i<sizeof nt01AlsDescriptor;) {
        unsigned key=nt01AlsDescriptor[i++],size=key&3;
        if (size==3) size=4;
        assert(size<=sizeof nt01AlsDescriptor-i);
        uint32_t value=0;
        for (unsigned j=0;j<size;++j) value|=(uint32_t)nt01AlsDescriptor[i++]<<(8*j);
        if ((key&12)==4) globals[key>>4]=value;
        if ((key&0xfc)==8) usage=value;
        if (key==0xa1) {
            if (!collections) assert(depth==0 && value==1 && globals[0]==0x20 && usage==0x41);
            else assert(collections==1 && depth==1 && value==0 && globals[0]==0xff00 && usage==4);
            ++depth;
            ++collections;
        }
        if (key==0xc0) { assert(depth); --depth; }
        if ((key&0xfc)==0x80) {
            assert(depth==2 && globals[8]==0);
            ++inputs;
            assert(globals[0]==0x20 && usage==0x4d1 && value==2);
            assert(globals[1]==0 && globals[3]==0 && globals[2]==INT32_MAX && globals[4]==INT32_MAX);
            assert(globals[5]==13 && globals[7]==32 && globals[9]==1);
            const uint32_t bits[]={0,0x432c0000}; // IEEE binary32 zero and 172 lux
            for (unsigned k=0;k<2;++k) {
                int32_t raw=nt01_sensor_scaled(bits[k],1000,1);
                assert(raw==(k?172000:0));
                double lux=globals[3]+(raw-globals[1])/
                    (((double)(globals[2]-globals[1])/(globals[4]-globals[3]))*1000);
                assert(lux==(k?172:0));
            }
        }
        if ((key&0xfc)==0xb0) {
            assert(depth==2 && globals[8]==0);
            static const unsigned expected[]={0x830,0x801,0x840,0x841};
            if (features<4) {
                assert(globals[0]==0x20 && usage==expected[features] && value==2);
                assert(globals[1]==0 && globals[2]==1 && globals[5]==0 && globals[7]==1 && globals[9]==1);
            } else if (features==4) assert(value==3 && globals[7]==4 && globals[9]==1);
            else assert(features==5 && usage==0x30e && value==2 && globals[0]==0x20 &&
                        globals[1]==0 && globals[2]==nt01AlsMaxIntervalMs && globals[4]==nt01AlsMaxIntervalMs &&
                        globals[5]==0 && globals[7]==16 && globals[9]==1);
            ++features;
        }
    }
    assert(inputs==1 && features==6 && depth==0 && collections==2);
    assert(nt01AlsEffectiveInterval(0)==100 && nt01AlsEffectiveInterval(250)==250);
    for (unsigned raw=0;raw<256;++raw) {
        int mode=nt01AlsReportingMode((uint8_t)raw);
        switch (raw&12) {
        case 4: assert(mode==0); break;
        case 8: assert(mode==1); break;
        default: assert(mode==-1); continue;
        }
        assert(nt01AlsFeature(0,mode)==(1|(raw&12)));
        assert(nt01AlsFeature(1,mode)==(3|(raw&12)));
    }
    return 0;
}
