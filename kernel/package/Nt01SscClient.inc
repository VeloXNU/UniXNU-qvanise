// QMI SSC client on a private QRTR port. All state belongs to the ADSP thread.
#include <string.h>
#include "Nt01SensorValue.h"
#if defined(__clang__)
#pragma clang attribute push (__attribute__((minsize)), apply_to=function)
#endif
enum {sensorPort = 32, lookupMessage = 512, suidEvent = 768, sampleEvent = 1025};
static const char *const sensorTypes[] = {"ambient_light", "accel", "gyro", "mag"};
enum {sensorCount = sizeof sensorTypes / sizeof sensorTypes[0]};
typedef struct { uint64_t low, high; } SensorUid;
static const SensorUid lookupUid = {UINT64_C(0xabababababababab), UINT64_C(0xabababababababab)};
static struct {
    SensorUid uid;
    unsigned lookupSent, subscribed, defaultOnly, attrSent;
} sensorStreams[sensorCount];
static int sensorEnabled;
// Updated on the router thread and printed there only when lifecycle state changes.
uint32_t native_ssc_diag[8], native_ssc_packets;

static uint32_t sensorNode, sensorEndpoint;
static uint16_t sensorTransaction;

// Published diagnostic snapshot. Values are IEEE-754 bit patterns from the DSP.
volatile uint32_t native_ssc_counts[sensorCount], native_ssc_values[sensorCount][3];
volatile uint64_t native_ssc_timestamps[sensorCount];

static unsigned sensorSequence[sensorCount];
int nt01_sensor_snapshot(unsigned stream, unsigned *generation, uint32_t values[3], uint64_t *timestamp)
{
    if (stream>=sensorCount) return 0;
    unsigned before=__atomic_load_n(&sensorSequence[stream],__ATOMIC_ACQUIRE);
    if (!before || (before&1) || before==*generation) return 0;
    for (unsigned j=0;j<3;++j) values[j]=__atomic_load_n(&native_ssc_values[stream][j],__ATOMIC_RELAXED);
    *timestamp=__atomic_load_n(&native_ssc_timestamps[stream],__ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (!*timestamp || __atomic_load_n(&sensorSequence[stream],__ATOMIC_RELAXED)!=before) return 0;
    *generation=before;
    return 1;
}

// One SSC writer. Preserve the generation across reconnects, and prevent an
// old ALS sample from satisfying a read after its source disappears.
static void invalidateAlsSample(void)
{
    __atomic_store_n(&native_ssc_timestamps[0],0,__ATOMIC_RELEASE);
}

int nt01_als_ready(void)
{
    return __atomic_load_n(&native_ssc_timestamps[0],__ATOMIC_ACQUIRE)!=0;
}

static void resetSensorClient(void)
{
    invalidateAlsSample();
    sensorNode = sensorEndpoint = 0;
    memset(sensorStreams, 0, sizeof sensorStreams);
}

static int sensorRequest(SensorUid uid, uint32_t id, const uint8_t *payload, unsigned size)
{
    uint8_t qmi[112] = {0};
    uint8_t *p = qmi + 12;
    if (size > 48) return -1;
    *p++ = 0x0a; *p++ = 18; *p++ = 9;
    memcpy(p, &uid.low, 8); p += 8;
    *p++ = 17; memcpy(p, &uid.high, 8); p += 8;
    *p++ = 21; memcpy(p, &id, 4); p += 4;
    // APSS, wakeup delivery. Empty standard request for on-change streams.
    const uint8_t config[] = {26, 4, 8, 1, 16, 0};
    memcpy(p, config, sizeof config); p += sizeof config;
    *p++ = 34; *p++ = size ? size + 2 : 0;
    if (size) { *p++ = 18; *p++ = size; memcpy(p, payload, size); p += size; }
    unsigned protobufSize = p - (qmi + 12);
    qmi[7] = 1; qmi[8] = protobufSize + 2; qmi[10] = protobufSize;
    // Small indication reports.
    *p++ = 16; *p++ = 1; *p++ = 0; *p++ = 0;
    unsigned length = p - qmi;
    uint16_t txn = ++sensorTransaction;
    memcpy(qmi + 1, &txn, 2); qmi[3] = 32; qmi[5] = length - 7;
    int rc=qcom_qrtr_send_data(&gQrtr, sensorPort, sensorNode, sensorEndpoint, qmi, length);
    if (!rc && id!=1) ++native_ssc_diag[id==lookupMessage?0:1];
    return rc;
}

static void updateSensorClient(void)
{
    if (!sensorEnabled) return;
    int i = qcom_qrtr_find_remote(&gQrtr, 0x190);
    if (i < 0) { if (sensorEndpoint) resetSensorClient(); return; }
    if (sensorNode != gQrtr.remote[i].node || sensorEndpoint != gQrtr.remote[i].port) {
        resetSensorClient();
        sensorNode = gQrtr.remote[i].node;
        sensorEndpoint = gQrtr.remote[i].port;
    }
    for (unsigned n = 0; n < sensorCount; ++n) {
        if (!sensorStreams[n].lookupSent) {
            uint8_t data[32] = {10};
            unsigned len = strlen(sensorTypes[n]);
            data[1] = len; memcpy(data + 2, sensorTypes[n], len);
            data[len+2] = 16; data[len+3] = 1; // update when the sensor registers
            data[len+4] = 24; data[len+5] = sensorStreams[n].defaultOnly;
            sensorStreams[n].lookupSent = !sensorRequest(lookupUid, lookupMessage, data, len+6);
        } else if (!sensorStreams[n].subscribed && (sensorStreams[n].uid.low || sensorStreams[n].uid.high)) {
            if (!sensorStreams[n].attrSent) {
                const uint8_t attr[]={16,0};
                sensorStreams[n].attrSent=!sensorRequest(sensorStreams[n].uid,1,attr,sizeof attr);
            }
            const uint8_t rate[] = {13, 0, 0, 0xa0, 0x41}; // 20 Hz, fixed32 float
            sensorStreams[n].subscribed = !sensorRequest(sensorStreams[n].uid, n ? 513 : 514, rate, n ? sizeof rate : 0);
        }
    }
}

typedef struct { const uint8_t *data; unsigned size; } SensorBytes;
typedef struct { unsigned tag, wire, value; SensorBytes bytes; } SensorField;
static int sensorVarint(SensorBytes *b, unsigned *out)
{
    *out = 0;
    for (unsigned shift=0; shift<=28 && b->size; shift+=7) {
        unsigned v=*b->data++; --b->size;
        if (shift==28 && v>15) return 0;
        *out |= (v & 127) << shift;
        if (v<128) return 1;
    }
    return 0;
}
static int nextSensorField(SensorBytes *b, SensorField *f)
{
    unsigned key, len;
    if (!sensorVarint(b,&key) || !(f->tag = key >> 3)) return 0;
    f->wire = key & 7;
    if (f->wire==2) { if (!sensorVarint(b,&len)) return 0; }
    else if (f->wire==1) len=8;
    else if (f->wire==5) len=4;
    else if (!f->wire) {
        f->bytes = (SensorBytes){NULL,0};
        return sensorVarint(b,&f->value);
    } else return 0;
    if (len>b->size) return 0;
    f->bytes=(SensorBytes){b->data,len};
    b->data+=len; b->size-=len;
    return 1;
}
static int sensorUid(SensorBytes b, SensorUid *uid)
{
    unsigned fields=0;
    while (b.size) {
        SensorField f;
        if (!nextSensorField(&b,&f)) return 0;
        if (f.wire==1 && (f.tag==1 || f.tag==2)) {
            memcpy(f.tag==1? &uid->low : &uid->high,f.bytes.data,8);
            fields |= f.tag;
        }
    }
    return fields==3;
}
static void sensorDiscovery(SensorBytes b)
{
    int stream=-1;
    unsigned candidates=0;
    SensorUid uid={0};
    while (b.size) {
        SensorField f;
        if (!nextSensorField(&b,&f)) return;
        if (f.tag==1 && f.wire==2) {
            unsigned len=f.bytes.size;
            if (len && !f.bytes.data[len-1]) --len;
            for (unsigned i=0;i<sensorCount;++i)
                if (strlen(sensorTypes[i])==len && !memcmp(sensorTypes[i],f.bytes.data,len)) stream=i;
        }
        if (f.tag==2 && f.wire==2) {
            if (!sensorUid(f.bytes,&uid)) return;
            ++candidates;
        }
    }
    if (stream>=0) {
        if (candidates>1) {
            if (!sensorStreams[stream].defaultOnly) {
                sensorStreams[stream].defaultOnly=1;
                sensorStreams[stream].lookupSent=0;
            }
            return;
        }
        native_ssc_diag[4] |= 1u<<stream;
        if (uid.low || uid.high) native_ssc_diag[5] |= 1u<<stream;
    }
    if (stream>=0 && memcmp(&uid,&sensorStreams[stream].uid,sizeof uid)) {
        if (stream==0) invalidateAlsSample();
        sensorStreams[stream].uid=uid;
        sensorStreams[stream].subscribed=0;
        sensorStreams[stream].attrSent=0;
    }
}
static void sensorEvent(SensorUid uid, SensorBytes b)
{
    uint32_t id=0;
    uint64_t timestamp=0;
    SensorBytes data={0};
    while (b.size) {
        SensorField f;
        if (!nextSensorField(&b,&f)) return;
        if (f.tag==1 && f.wire==5) memcpy(&id,f.bytes.data,4);
        if (f.tag==2 && f.wire==1) memcpy(&timestamp,f.bytes.data,8);
        if (f.tag==3 && f.wire==2) data=f.bytes;
    }
    if (id!=sampleEvent) native_ssc_diag[7]=id;
    if (id==suidEvent && !memcmp(&uid,&lookupUid,sizeof uid)) {sensorDiscovery(data); return;}
    if (id!=sampleEvent || !timestamp || (!uid.low && !uid.high)) return;
    unsigned stream=0;
    while (stream<sensorCount && memcmp(&uid,&sensorStreams[stream].uid,sizeof uid)) ++stream;
    if (stream==sensorCount) return;
    // One writer. Within this ALS source, the first reliable sample at a
    // timestamp wins. Discovery and disconnect clear the timestamp.
    if (!stream && timestamp<=__atomic_load_n(&native_ssc_timestamps[0],__ATOMIC_RELAXED)) return;
    uint32_t values[3]={0};
    unsigned used=0,needed=stream?3:1,accuracy=0;
    while (data.size) {
        SensorField f;
        if (!nextSensorField(&data,&f)) return;
        if (f.tag==2 && !f.wire) accuracy=f.value;
        if (f.tag!=1 || (f.wire!=2 && f.wire!=5)) continue;
        if (f.bytes.size%4) return;
        for (unsigned j=0;j<f.bytes.size && used<needed;j+=4) {
            uint32_t bits;
            memcpy(&bits,f.bytes.data+j,4);
            if ((bits & 0x7f800000)==0x7f800000 || (!stream && bits>>31)) return;
            values[used++]=bits;
        }
    }
    if (used!=needed || (!stream && (!accuracy || accuracy>3))) return;
    __atomic_add_fetch(&sensorSequence[stream],1,__ATOMIC_ACQ_REL);
    for (unsigned j=0;j<needed;++j) __atomic_store_n(&native_ssc_values[stream][j],values[j],__ATOMIC_RELAXED);
    __atomic_store_n(&native_ssc_timestamps[stream],timestamp,__ATOMIC_RELAXED);
    __atomic_add_fetch(&sensorSequence[stream],1,__ATOMIC_RELEASE);
    ++native_ssc_counts[stream];
}
static void sensorReceive(void *context,QcomQrtr *q,uint32_t port,uint32_t node,uint32_t from,const uint8_t *data,uint32_t len)
{
    (void)context; (void)q; (void)port;
    QcomQmiMessage m;
    if (node!=sensorNode || from!=sensorEndpoint || qcom_qmi_parse(data,len,&m)) return;
    ++native_ssc_packets;
    if (m.type==QCOM_QMI_RESPONSE && m.message==0x20) {
        uint32_t size=0;
        const uint8_t *status=qcom_qmi_tlv(&m,2,&size);
        if (status && size==4) {
            ++native_ssc_diag[2];
            memcpy(&native_ssc_diag[3],status,4);
            const uint8_t *reason=qcom_qmi_tlv(&m,0x11,&size);
            if (reason && size==4) memcpy(&native_ssc_diag[6],reason,4);
        }
        return;
    }
    if (m.type!=QCOM_QMI_INDICATION || (m.message!=0x21 && m.message!=0x22)) return;
    uint32_t size=0;
    const uint8_t *p=qcom_qmi_tlv(&m,2,&size);
    if (!p || size<2 || (unsigned)(p[0] | p[1]<<8)!=size-2) return;
    SensorBytes body={p+2,size-2}, fields=body;
    SensorUid uid={0};
    while (fields.size) {
        SensorField f;
        if (!nextSensorField(&fields,&f)) return;
        if (f.tag==1 && f.wire==2 && !sensorUid(f.bytes,&uid)) return;
    }
    while (body.size) {
        SensorField f;
        if (!nextSensorField(&body,&f)) return;
        if (f.tag==2 && f.wire==2) sensorEvent(uid,f.bytes);
    }
}

#if defined(__clang__)
#pragma clang attribute pop
#endif
