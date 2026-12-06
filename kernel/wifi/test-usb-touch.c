#include "QcomUsbControl.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int parse(const char *token, struct sxnu_control_frame *frame)
{
    char line[128];
    int bytes = snprintf(line, sizeof(line), "SXNU1 0000000000000001 00000001 %s", token);
    assert(bytes > 0 && (size_t)bytes < sizeof(line) - 9);
    (void)snprintf(line + bytes, sizeof(line) - (size_t)bytes, " %08x",
                   sxnu_control_crc32(line, (size_t)bytes));
    return sxnu_control_parse(line, strlen(line), frame);
}

int main(void)
{
    struct sxnu_control_frame frame;
    struct sxnu_control_state state;
    sxnu_control_state_reset(&state, 1, 0);
    assert(parse("TOUCH:00000000770f4f5f0078", &frame));
    assert(frame.touch.x1 == 30479 && frame.touch.y1 == 20319 && frame.touch.frames == 120);
    assert(sxnu_control_accept(&state, &frame) == SXNU_CONTROL_VERB_TOUCH);
    assert(sxnu_control_commit(&state, &frame, SXNU_CONTROL_VERB_TOUCH));
    assert(sxnu_control_accept(&state, &frame) == SXNU_CONTROL_VERB_INVALID);
    assert(!parse("TOUCH:0000000077104f5f0078", &frame));
    assert(!parse("TOUCH:00000000770f4f600078", &frame));
    assert(!parse("TOUCH:00000000770f4f5f0000", &frame));
    assert(!parse("TOUCH:00000000770f4f5f0079", &frame));
    assert(!parse("TOUCH:00000000770f4f5f007g", &frame));
    assert(!parse("TOUCH:00000000770f4f5f007", &frame));
    assert(!parse("TOUCH:00000000770f4f5f00780", &frame));
}
