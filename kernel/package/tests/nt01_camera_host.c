/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../Nt01CameraTables.h"

int main(void) {
    /* Sensor 0: Rear OV13B10 */
    const Nt01CamSensorSpec *rear = &gNt01CamSensors[0];
    assert(strcmp(rear->name, "ov13b10_qvanise") == 0);
    assert(rear->sensor_index == 0);
    assert(rear->slave_8bit == 0x20);
    assert(rear->cci_master == 1 && rear->csiphy_index == 3 && rear->mclk_index == 1);
    assert(rear->gpio_mclk == 101 && rear->gpio_reset == 15 && rear->gpio_vana == 10);
    assert(rear->gpio_sda == 115 && rear->gpio_scl == 116);
    assert(rear->id_addr == 0x300a && rear->expected_id == 0x56);
    assert(rear->power_up_count == 6 && rear->power_down_count == 6);
    assert(rear->init_count == 128);
    assert(rear->mode_count == 4);
    assert(rear->modes[0].width == 4208 && rear->modes[0].height == 3120);
    assert(rear->modes[1].width == 2104 && rear->modes[1].height == 1560);
    assert(rear->modes[0].reg_count == 42);
    assert(rear->stream_on_count == 1 && rear->stream_on_regs[0].addr == 0x0100 && rear->stream_on_regs[0].value == 1);
    assert(rear->stream_off_count == 1 && rear->stream_off_regs[0].addr == 0x0100 && rear->stream_off_regs[0].value == 0);

    /* Sensor 1: Front OV20B40 */
    const Nt01CamSensorSpec *front = &gNt01CamSensors[1];
    assert(strcmp(front->name, "ov20b40_panax") == 0);
    assert(front->sensor_index == 1);
    assert(front->slave_8bit == 0x6c);
    assert(front->cci_master == 0 && front->csiphy_index == 1 && front->mclk_index == 4);
    assert(front->gpio_mclk == 104 && front->gpio_reset == 7 && front->gpio_vana == 58);
    assert(front->gpio_sda == 113 && front->gpio_scl == 114);
    assert(front->id_addr == 0x300a && front->expected_id == 0x5620);
    assert(front->power_up_count == 6 && front->power_down_count == 5);
    assert(front->init_count == 375);
    assert(front->mode_count == 2);
    assert(front->modes[0].width == 5184 && front->modes[0].height == 3888);
    assert(front->modes[1].width == 2592 && front->modes[1].height == 1944);
    assert(front->modes[0].reg_count == 171 && front->modes[1].reg_count == 171);

    assert(gNt01Csiphy2PhV220Count > 40);
    for (uint32_t i = 0; i < 2; ++i) {
        const Nt01CamSensorSpec *s = &gNt01CamSensors[i];
        assert(s->init_count > 0 && s->modes[0].reg_count > 0);
        for (uint32_t m = 0; m < s->mode_count; ++m) {
            assert(s->modes[m].bpp == 10 && s->modes[m].lanes == 4);
        }
    }
    printf("nt01_camera_host: PASS (rear=%s %ux%u, front=%s %ux%u, csiphy=%u)\n",
           rear->name, rear->modes[0].width, rear->modes[0].height,
           front->name, front->modes[0].width, front->modes[0].height,
           gNt01Csiphy2PhV220Count);
    return 0;
}
