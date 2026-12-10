/* SPDX-License-Identifier: MIT */
#include "qul_ucsi.h"

void qul_ucsi_init(struct qul_ucsi_status *st)
{
    if (!st) return;
    st->connected = 0u;
    st->role = QUL_ROLE_NONE;
    st->orientation = QUL_ORIENT_NORMAL;
    st->partner_type = 0u;
    st->generation = 0u;
    st->raw_cci = 0u;
    st->raw_status = 0u;
}

int qul_ucsi_update_connector(struct qul_ucsi_status *st, uint32_t cci,
                              const uint8_t *msg, unsigned len,
                              int orientation_gpio_high)
{
    uint64_t status = 0u;
    uint8_t prev_conn, prev_role, prev_orient;

    if (!st || !msg || len < 4u)
        return 0;

    unsigned take = len > 8u ? 8u : len;
    for (unsigned i = 0; i < take; ++i)
        status |= ((uint64_t)msg[i]) << (8u * i);

    prev_conn = st->connected;
    prev_role = st->role;
    prev_orient = st->orientation;

    st->raw_cci = cci;
    st->raw_status = status;

    /* UCSI spec Table 4-62 GET_CONNECTOR_STATUS:
     * Bit 1: Connect Status
     * Bits 21..23: Partner Type (1=DFP, 2=UFP, 3=Powered Cable+UFP, 4=Powered Cable, 5=Debug, 6=Audio)
     * Bit 17: Power Direction (0=Consumer, 1=Provider)
     */
    uint8_t connected = (uint8_t)((status >> 1) & 1u);
    uint8_t ptype = (uint8_t)((status >> 21) & 7u);
    uint8_t role = QUL_ROLE_NONE;

    if (connected) {
        if (ptype == 1u) {
            /* Partner is DFP (host PC/Mac) -> we act as Device */
            role = QUL_ROLE_DEVICE;
        } else if (ptype == 2u || ptype == 3u) {
            /* Partner is UFP (peripheral/storage/HID) -> we act as Host */
            role = QUL_ROLE_HOST;
        } else {
            /* Fallback via power direction */
            uint8_t pwr_provider = (uint8_t)((status >> 17) & 1u);
            role = pwr_provider ? QUL_ROLE_HOST : QUL_ROLE_DEVICE;
        }
    }

    st->connected = connected;
    st->partner_type = ptype;
    st->role = role;
    st->orientation = orientation_gpio_high ? QUL_ORIENT_FLIPPED : QUL_ORIENT_NORMAL;

    int changed = (connected != prev_conn) || (role != prev_role) ||
                  (st->orientation != prev_orient) || ((cci & (1u << 26)) != 0u);
    if (changed)
        st->generation++;
    return changed;
}
