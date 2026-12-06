/* Capture the four physical Android SensorManager streams on qvanise.
 * Build with the Android NDK and link with -landroid. Output uses boottime ns
 * so samples can be aligned with other Android traces. */
#include <android/looper.h>
#include <android/sensor.h>
#include <inttypes.h>
#include <stdio.h>
#include <time.h>

static int64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int main(void)
{
    const int types[] = {ASENSOR_TYPE_ACCELEROMETER, ASENSOR_TYPE_GYROSCOPE,
                         ASENSOR_TYPE_MAGNETIC_FIELD, ASENSOR_TYPE_LIGHT};
    const size_t count = sizeof(types) / sizeof(types[0]);
    unsigned samples[sizeof(types) / sizeof(types[0])] = {0};
    ASensorManager *manager = ASensorManager_getInstanceForPackage("com.android.shell");
    ALooper *looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    if (!manager || !looper) return 1;
    ASensorEventQueue *queue = ASensorManager_createEventQueue(manager, looper, 1, NULL, NULL);
    if (!queue) return 1;
    for (size_t i = 0; i < count; ++i) {
        const ASensor *sensor = ASensorManager_getDefaultSensor(manager, types[i]);
        if (!sensor || ASensorEventQueue_registerSensor(queue, sensor, 100000, 0) < 0) {
            fprintf(stderr, "Unable to subscribe to type %d\n", types[i]);
            ASensorManager_destroyEventQueue(manager, queue);
            return 1;
        }
    }
    puts("boottime_ns,type,x,y,z");
    const int64_t deadline = monotonic_ms() + 15000;
    while (monotonic_ms() < deadline) {
        if (ALooper_pollOnce(250, NULL, NULL, NULL) == ALOOPER_POLL_ERROR) break;
        ASensorEvent event;
        while (ASensorEventQueue_getEvents(queue, &event, 1) == 1) {
            for (size_t i = 0; i < count; ++i) {
                if (event.type != types[i]) continue;
                ++samples[i];
                printf("%" PRId64 ",%d,%g", event.timestamp, event.type, event.data[0]);
                if (event.type == ASENSOR_TYPE_LIGHT) puts(",,");
                else printf(",%g,%g\n", event.data[1], event.data[2]);
            }
        }
    }
    ASensorManager_destroyEventQueue(manager, queue);
    for (size_t i = 0; i < count; ++i) {
        if (!samples[i]) {
            fprintf(stderr, "No events from type %d\n", types[i]);
            return 1;
        }
    }
    return 0;
}
