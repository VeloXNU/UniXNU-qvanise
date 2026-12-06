// Feed wire-format SSC payloads to the board decoder. The ADSP transport is idle.
#include <assert.h>
#include <stdio.h>
#include "../ShengQrtr.c"

int sheng_adsp_send(ShengAdspChannel *channel, const void *payload, uint32_t length)
{
    (void)channel; (void)payload; (void)length;
    return -1;
}

ShengAdspChannel *sheng_adsp_channel(const char *name, uint32_t size, uint32_t count,
                                    int initiator, const ShengAdspClient *client, void *context)
{
    (void)name; (void)size; (void)count; (void)initiator; (void)client; (void)context;
    return NULL;
}

static SensorUid discover(uint8_t source)
{
    // data_type = "ambient_light", SUID = {source, 0}
    uint8_t bytes[]={10,13,'a','m','b','i','e','n','t','_','l','i','g','h','t',
                     18,18,9,source,0,0,0,0,0,0,0,17,0,0,0,0,0,0,0,0};
    sensorDiscovery((SensorBytes){bytes,sizeof bytes});
    return (SensorUid){source,0};
}

static void sample(SensorUid uid, uint64_t ticks, float lux, uint8_t accuracy)
{
    // fixed32 message ID 1025, fixed64 timestamp, embedded data and status.
    uint8_t bytes[]={13,1,4,0,0,17,0,0,0,0,0,0,0,0,26,7,13,0,0,0,0,16,accuracy};
    memcpy(bytes+6,&ticks,sizeof ticks);
    memcpy(bytes+17,&lux,sizeof lux);
    sensorEvent(uid,(SensorBytes){bytes,sizeof bytes});
}

static unsigned expectSample(uint64_t ticks, float lux)
{
    unsigned generation=0;
    uint64_t actual;
    uint32_t values[3];
    assert(nt01_sensor_snapshot(0,&generation,values,&actual));
    assert(actual==ticks && memcmp(values,&lux,sizeof lux)==0);
    return generation;
}

int main(void)
{
    SensorUid first=discover(1);
    sample(first,100,2,3);
    expectSample(100,2);
    sample(first,200,1000,3);
    unsigned generation=expectSample(200,1000);
    discover(1); // Re-announcing the same source preserves ordering.
    sample(first,150,2,3);
    sample(first,200,0,3);
    sample(first,240,2,0);
    assert(expectSample(200,1000)==generation && native_ssc_counts[0]==2);
    sample(first,240,0,3); // Rejected unreliable sample never reserved timestamp 240.
    expectSample(240,0);

    SensorUid second=discover(2);
    assert(!nt01_als_ready());
    sample(first,500,2,3);
    assert(!nt01_als_ready());
    sample(second,8,2,3);
    expectSample(8,2);
    resetSensorClient();
    assert(!nt01_als_ready());
    discover(2);
    sample(second,1,0,3);
    expectSample(1,0);
    puts("PASS ALS sample order, duplicate, zero lux, source and connection reset");
}
