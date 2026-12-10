/* SPDX-License-Identifier: MIT */
#ifndef QUL_UCSI_H
#define QUL_UCSI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum qul_usb_role {
    QUL_ROLE_NONE = 0,
    QUL_ROLE_DEVICE = 1,
    QUL_ROLE_HOST = 2
};

enum qul_usb_orientation {
    QUL_ORIENT_NORMAL = 0,
    QUL_ORIENT_FLIPPED = 1
};

struct qul_ucsi_status {
    uint8_t connected;
    uint8_t role;
    uint8_t orientation;
    uint8_t partner_type;
    uint32_t generation;
    uint32_t raw_cci;
    uint64_t raw_status;
};

void qul_ucsi_init(struct qul_ucsi_status *st);

/*
 * Parse a UCSI GET_CONNECTOR_STATUS payload (up to 9 bytes, little-endian)
 * plus optional CCI dword from ADSP pmic_glink. Returns 1 if role/connection changed.
 */
int qul_ucsi_update_connector(struct qul_ucsi_status *st, uint32_t cci,
                              const uint8_t *msg, unsigned len,
                              int orientation_gpio_high);

#ifdef __cplusplus
}
#endif

#endif /* QUL_UCSI_H */
