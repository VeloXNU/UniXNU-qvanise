/* SPDX-License-Identifier: MIT */
#ifndef QUL_CONFIG_H
#define QUL_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum qul_hs_phy_type {
    QUL_HS_PHY_NONE = 0,
    QUL_HS_PHY_QUSB2 = 1,
    QUL_HS_PHY_EUSB2 = 2
};

enum qul_ss_phy_type {
    QUL_SS_PHY_NONE = 0,
    QUL_SS_PHY_QMP_COMBO = 1,
    QUL_SS_PHY_QMP_USB3 = 2
};

enum qul_usb_mode {
    QUL_MODE_OFF = 0,
    QUL_MODE_DEBUG = 1,
    QUL_MODE_HANDOFF = 2,
    QUL_MODE_IOS = 3
};

struct qul_reg_write16 {
    uint16_t offset;
    uint8_t value;
    uint8_t pad;
};

struct qul_masked_write16 {
    uint16_t offset;
    uint8_t mask;
    uint8_t value;
};

struct qul_rpmh_rail {
    const char *name;
    uint32_t mv;
};

struct qul_board_config {
    const char *soc_name;
    const char *board_name;

    uint64_t dwc3_base;
    uint64_t dwc3_size;
    uint64_t apple_window_offset;
    uint64_t qscratch_offset;
    uint64_t tcsr_base;
    uint64_t gcc_base;
    uint64_t smmu_base;
    uint64_t rsc_base;
    uint64_t cmd_db_base;
    uint64_t cmd_db_size;

    uint64_t spmi_core_base;
    uint64_t spmi_cnfg_base;
    uint64_t spmi_obs_base;
    uint64_t spmi_chn_base;

    uint32_t gic_intid;
    uint32_t smmu_sid;
    uint8_t dma_coherent;
    uint8_t hs_phy_type;
    uint8_t ss_phy_type;
    uint8_t reserved0;

    uint64_t hs_phy_base;
    uint64_t eud_enable_base;
    uint64_t eud_detect_base;
    uint8_t repeater_spmi_sid;
    uint8_t repeater_spmi_periph;
    uint16_t reserved1;
    const struct qul_masked_write16 *eusb2_init;
    size_t eusb2_init_count;

    uint64_t ss_phy_base;
    uint32_t qmp_reg_offsets[13];
    const struct qul_reg_write16 *qmp_init;
    size_t qmp_init_count;

    uint32_t gcc_usb_bcr;
    uint32_t gcc_phy_bcr;
    uint32_t gcc_gdsc_usb;
    uint32_t gcc_gdsc_phy;

    const struct qul_rpmh_rail *rails;
    size_t rail_count;
};

#ifdef __cplusplus
}
#endif

#endif /* QUL_CONFIG_H */
