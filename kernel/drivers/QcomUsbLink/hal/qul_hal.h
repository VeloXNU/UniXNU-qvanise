/* SPDX-License-Identifier: MIT */
#ifndef QUL_HAL_H
#define QUL_HAL_H

#include "qul/config.h"
#include "qul_mmio.h"

#ifdef __cplusplus
extern "C" {
#endif

enum qul_hal_stage {
    QUL_STAGE_INIT = 0,
    QUL_STAGE_VALIDATE = 1,
    QUL_STAGE_RAILS = 2,
    QUL_STAGE_GDSC = 3,
    QUL_STAGE_CLOCKS_RESETS = 4,
    QUL_STAGE_SMMU = 5,
    QUL_STAGE_HS_PHY = 6,
    QUL_STAGE_SS_PHY = 7,
    QUL_STAGE_CORE_ID = 8,
    QUL_STAGE_READY = 9
};

struct qul_hal_state {
    const struct qul_board_config *cfg;
    const struct qul_platform_ops *ops;
    int last_stage;
    uint32_t gsnpsid;
    uint32_t ghwparams0;
    uint32_t ghwparams3;
    uint32_t ghwparams7;
    uint8_t superspeed_ready;
    uint8_t vbus_on;
    uint8_t role_host;
    uint8_t initialized;
};

int qul_hal_bring_up(struct qul_hal_state *hal,
                     const struct qul_board_config *cfg,
                     const struct qul_platform_ops *ops);

int qul_hal_set_vbus(struct qul_hal_state *hal, int on);

int qul_hal_set_role(struct qul_hal_state *hal, int host_mode, int reverse_orientation);

int qul_hal_quiesce(struct qul_hal_state *hal);

const struct qul_masked_write16 *qul_hal_default_eusb2_table(size_t *count_out);

#ifdef __cplusplus
}
#endif

#endif /* QUL_HAL_H */
