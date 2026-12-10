/* SPDX-License-Identifier: MIT */
#include "qul_hal.h"

#define DWC3_GSNPSID    0xc120u
#define DWC3_GHWPARAMS0 0xc140u
#define DWC3_GHWPARAMS3 0xc14cu
#define DWC3_GHWPARAMS7 0xc15cu
#define DWC3_GCTL       0xc110u

#define DWC3_GCTL_PRTCAPDIR_MASK (3u << 12)
#define DWC3_GCTL_PRTCAP_HOST    (1u << 12)
#define DWC3_GCTL_PRTCAP_DEVICE  (2u << 12)

#define QSCRATCH_GENERAL_CFG   0x08u
#define QSCRATCH_HS_PHY_CTRL   0x10u
#define QSCRATCH_SS_PHY_CTRL   0x30u

#define REPEATER_STATUS_REG    0x08u
#define REPEATER_STATUS_OK     0x80u
#define REPEATER_ENABLE_REG    0x46u
#define REPEATER_ENABLE_BIT    0x80u
#define REPEATER_FORCE_EN5     0xe8u
#define REPEATER_FORCE_VAL5    0xedu

static const struct qul_masked_write16 kDefaultEusb2Init[] = {
    {0x94u, 0x02u, 0x02u},
    {0x50u, 0x02u, 0x02u},
    {0x54u, 0x09u, 0x09u},
    {0x130u, 0x04u, 0x04u},
    {0x98u, 0x40u, 0x00u},
    {0xb8u, 0x01u, 0x01u},
    {0x54u, 0x70u, 0x40u},
    {0x5cu, 0xffu, 0xc8u},
    {0x60u, 0x0fu, 0x00u},
    {0x60u, 0xf0u, 0x00u},
    {0x58u, 0xfeu, 0x00u},
    {0x68u, 0xfcu, 0x20u},
    {0x68u, 0x03u, 0x01u},
    {0x6cu, 0x1fu, 0x10u},
    {0x70u, 0x07u, 0x00u},
    {0x6cu, 0xc0u, 0x40u},
    {0x64u, 0x10u, 0x10u},
    {0x7cu, 0x07u, 0x00u},
    {0x7cu, 0x60u, 0x40u},
    {0x7cu, 0x18u, 0x08u},
    {0x78u, 0x38u, 0x18u},
    {0x78u, 0xc0u, 0x00u},
    {0x64u, 0x0cu, 0x0cu},
    {0x3cu, 0x01u, 0x01u},
    {0x54u, 0x02u, 0x02u},
    {0x54u, 0x04u, 0x00u},
    {0x50u, 0x02u, 0x00u},
    {0x64u, 0x08u, 0x00u},
    {0x94u, 0x02u, 0x00u}
};

const struct qul_masked_write16 *qul_hal_default_eusb2_table(size_t *count_out)
{
    if (count_out)
        *count_out = sizeof(kDefaultEusb2Init) / sizeof(kDefaultEusb2Init[0]);
    return kDefaultEusb2Init;
}

static inline uint32_t rd32(const struct qul_hal_state *hal, uint64_t addr)
{
    return hal->ops->read32(hal->ops->cookie, addr);
}

static inline void wr32(const struct qul_hal_state *hal, uint64_t addr, uint32_t val)
{
    hal->ops->write32(hal->ops->cookie, addr, val);
    if (hal->ops->barrier)
        hal->ops->barrier(hal->ops->cookie);
}

static inline void udelay(const struct qul_hal_state *hal, uint32_t us)
{
    if (hal->ops->delay_us)
        hal->ops->delay_us(hal->ops->cookie, us);
}

static int wait_bits(const struct qul_hal_state *hal, uint64_t addr,
                     uint32_t mask, uint32_t expected, unsigned max_polls)
{
    for (unsigned i = 0; i < max_polls; ++i) {
        if ((rd32(hal, addr) & mask) == expected)
            return 1;
        udelay(hal, 100u);
    }
    return (rd32(hal, addr) & mask) == expected;
}

static int enable_gdsc(const struct qul_hal_state *hal, uint32_t offset)
{
    if (!hal->cfg->gcc_base || !offset)
        return 1;
    uint64_t reg = hal->cfg->gcc_base + offset;
    uint32_t val = rd32(hal, reg);
    val = (val & ~1u) | (1u << 11); /* SW_COLLAPSE=0, RETAIN_FF_ENABLE=1 */
    wr32(hal, reg, val);
    return wait_bits(hal, reg, 0x80000000u, 0x80000000u, 1000u);
}

static void toggle_reset(const struct qul_hal_state *hal, uint64_t reg, uint32_t us_hold)
{
    uint32_t val = rd32(hal, reg);
    wr32(hal, reg, val | 1u);
    udelay(hal, us_hold);
    wr32(hal, reg, val & ~1u);
}

static int enable_branch(const struct qul_hal_state *hal, uint32_t offset)
{
    uint64_t reg = hal->cfg->gcc_base + offset;
    wr32(hal, reg, rd32(hal, reg) | 1u);
    return wait_bits(hal, reg, 0x80000000u, 0u, 1000u);
}

static int set_rcg(const struct qul_hal_state *hal, uint32_t cmd_off, uint32_t cfg_val)
{
    uint64_t cmd = hal->cfg->gcc_base + cmd_off;
    uint64_t cfg = cmd + 4u;
    uint32_t cur = rd32(hal, cfg);
    if ((cur & 0x71fu) == cfg_val)
        return 1;
    wr32(hal, cfg, (cur & ~0x71fu) | cfg_val);
    wr32(hal, cmd, rd32(hal, cmd) | 1u);
    return wait_bits(hal, cmd, 1u, 0u, 100u);
}

static int bring_up_repeater(const struct qul_hal_state *hal, int host_mode)
{
    static const struct {
        uint8_t offset;
        uint8_t value;
    } tune[] = {{0x51u, 0x08u}, {0x54u, 0x03u}, {0x57u, 0x05u}};

    if (!hal->ops->spmi_write8 || !hal->ops->spmi_read8)
        return 1; /* Optional on platforms without SPMI repeater callback */

    uint8_t sid = hal->cfg->repeater_spmi_sid;
    uint16_t base = (uint16_t)hal->cfg->repeater_spmi_periph << 8;

    if (!hal->ops->spmi_write8(hal->ops->cookie, sid, (uint16_t)(base + REPEATER_ENABLE_REG), REPEATER_ENABLE_BIT))
        return 0;
    for (size_t i = 0; i < sizeof(tune) / sizeof(tune[0]); ++i) {
        if (!hal->ops->spmi_write8(hal->ops->cookie, sid, (uint16_t)(base + tune[i].offset), tune[i].value))
            return 0;
    }
    uint8_t force = host_mode ? (1u << 6) : 0u;
    if (!hal->ops->spmi_write8(hal->ops->cookie, sid, (uint16_t)(base + REPEATER_FORCE_EN5), force))
        return 0;
    if (!hal->ops->spmi_write8(hal->ops->cookie, sid, (uint16_t)(base + REPEATER_FORCE_VAL5), force))
        return 0;

    udelay(hal, 50u);
    uint8_t status = 0u;
    if (!hal->ops->spmi_read8(hal->ops->cookie, sid, (uint16_t)(base + REPEATER_STATUS_REG), &status))
        return 0;
    return (status & REPEATER_STATUS_OK) != 0u;
}

static void init_hs_phy(const struct qul_hal_state *hal)
{
    if (hal->cfg->hs_phy_type == QUL_HS_PHY_EUSB2 && hal->cfg->hs_phy_base) {
        const struct qul_masked_write16 *tbl = hal->cfg->eusb2_init;
        size_t count = hal->cfg->eusb2_init_count;
        if (!tbl || !count)
            tbl = qul_hal_default_eusb2_table(&count);
        for (size_t i = 0; i < count; ++i) {
            uint64_t reg = hal->cfg->hs_phy_base + tbl[i].offset;
            uint32_t cur = rd32(hal, reg);
            wr32(hal, reg, (cur & ~(uint32_t)tbl[i].mask) | tbl[i].value);
        }
    } else if (hal->cfg->hs_phy_type == QUL_HS_PHY_QUSB2 && hal->cfg->hs_phy_base) {
        /* Generic QUSB2 power-up deassert */
        uint64_t ctrl = hal->cfg->hs_phy_base + 0x200u;
        wr32(hal, ctrl, rd32(hal, ctrl) & ~1u);
    }
}

static void select_utmi_clock_fallback(const struct qul_hal_state *hal)
{
    if (!hal->cfg->qscratch_offset)
        return;
    uint64_t cfg = hal->cfg->dwc3_base + hal->cfg->qscratch_offset + QSCRATCH_GENERAL_CFG;
    wr32(hal, cfg, rd32(hal, cfg) | (1u << 8));
    udelay(hal, 1000u);
    wr32(hal, cfg, rd32(hal, cfg) | 1u | (1u << 3));
    udelay(hal, 1000u);
    wr32(hal, cfg, rd32(hal, cfg) & ~(1u << 8));
}

static int init_ss_phy(const struct qul_hal_state *hal, int reverse_orientation)
{
    if (hal->cfg->ss_phy_type == QUL_SS_PHY_NONE || !hal->cfg->ss_phy_base)
        return 0;

    uint64_t base = hal->cfg->ss_phy_base;
    /* Offsets follow qcom,qmp-phy-reg-offset order when present. */
    uint32_t off_status     = hal->cfg->qmp_reg_offsets[0] ? hal->cfg->qmp_reg_offsets[0] : 0x1c14u;
    uint32_t off_powerdown  = hal->cfg->qmp_reg_offsets[3] ? hal->cfg->qmp_reg_offsets[3] : 0x1c40u;
    uint32_t off_reset      = hal->cfg->qmp_reg_offsets[4] ? hal->cfg->qmp_reg_offsets[4] : 0x1c00u;
    uint32_t off_start      = hal->cfg->qmp_reg_offsets[5] ? hal->cfg->qmp_reg_offsets[5] : 0x1c44u;
    uint32_t off_com_reset  = hal->cfg->qmp_reg_offsets[8] ? hal->cfg->qmp_reg_offsets[8] : 0x04u;
    uint32_t off_com_ovrd   = hal->cfg->qmp_reg_offsets[9] ? hal->cfg->qmp_reg_offsets[9] : 0x1cu;
    uint32_t off_com_mode   = hal->cfg->qmp_reg_offsets[10] ? hal->cfg->qmp_reg_offsets[10] : 0x00u;
    uint32_t off_com_typec  = hal->cfg->qmp_reg_offsets[11] ? hal->cfg->qmp_reg_offsets[11] : 0x10u;
    uint32_t off_com_power  = hal->cfg->qmp_reg_offsets[7] ? hal->cfg->qmp_reg_offsets[7] : 0x08u;

    /* Release QMP combo PHY resets in GCC when SM8550/SM8650 layout is used */
    if (hal->cfg->gcc_base) {
        toggle_reset(hal, hal->cfg->gcc_base + 0x50000u, 20u);
        toggle_reset(hal, hal->cfg->gcc_base + 0x50008u, 20u);
        (void)set_rcg(hal, 0x39070u, 0u);
        (void)enable_branch(hal, 0x39060u);
        (void)enable_branch(hal, 0x39064u);
    }

    if (hal->cfg->ss_phy_type == QUL_SS_PHY_QMP_COMBO) {
        wr32(hal, base + off_com_power, rd32(hal, base + off_com_power) | 1u);
        wr32(hal, base + off_com_ovrd, rd32(hal, base + off_com_ovrd) | 0xfu);
        wr32(hal, base + off_com_typec, (1u << 1) | (reverse_orientation ? 1u : 0u));
        wr32(hal, base + off_com_mode, 1u); /* USB3_MODE */
        wr32(hal, base + off_com_ovrd, rd32(hal, base + off_com_ovrd) & ~0xcu);
        wr32(hal, base + off_com_reset, rd32(hal, base + off_com_reset) & ~1u);
    }

    wr32(hal, base + off_powerdown, rd32(hal, base + off_powerdown) | 1u);
    for (size_t i = 0; i < hal->cfg->qmp_init_count; ++i) {
        wr32(hal, base + hal->cfg->qmp_init[i].offset, hal->cfg->qmp_init[i].value);
    }
    wr32(hal, base + off_reset, rd32(hal, base + off_reset) & ~1u);
    wr32(hal, base + off_start, rd32(hal, base + off_start) | 3u);

    /* Wait for PCS PHYSTATUS bit 6 to clear */
    return wait_bits(hal, base + off_status, 1u << 6, 0u, 500u);
}

int qul_hal_bring_up(struct qul_hal_state *hal,
                     const struct qul_board_config *cfg,
                     const struct qul_platform_ops *ops)
{
    if (!hal || !cfg || !ops || !ops->read32 || !ops->write32 || !cfg->dwc3_base) {
        if (hal) hal->last_stage = -(int)QUL_STAGE_VALIDATE;
        return 0;
    }

    hal->cfg = cfg;
    hal->ops = ops;
    hal->initialized = 0u;
    hal->superspeed_ready = 0u;
    hal->vbus_on = 0u;
    hal->role_host = 0u;

    hal->last_stage = QUL_STAGE_VALIDATE;

    /* Stage 2: RPMh rails & XO */
    hal->last_stage = QUL_STAGE_RAILS;
    if (ops->rpmh_vote_rail) {
        for (size_t i = 0; i < cfg->rail_count; ++i) {
            if (!ops->rpmh_vote_rail(ops->cookie, cfg->rails[i].name, cfg->rails[i].mv)) {
                hal->last_stage = -(int)QUL_STAGE_RAILS;
                return 0;
            }
        }
    }
    if (ops->rpmh_vote_xo && !ops->rpmh_vote_xo(ops->cookie, 3u)) {
        hal->last_stage = -(int)QUL_STAGE_RAILS;
        return 0;
    }

    /* Stage 3: GDSCs */
    hal->last_stage = QUL_STAGE_GDSC;
    if (!enable_gdsc(hal, cfg->gcc_gdsc_phy) || !enable_gdsc(hal, cfg->gcc_gdsc_usb)) {
        hal->last_stage = -(int)QUL_STAGE_GDSC;
        return 0;
    }

    /* Stage 4: Clocks & Resets */
    hal->last_stage = QUL_STAGE_CLOCKS_RESETS;
    if (cfg->gcc_base) {
        if (cfg->gcc_usb_bcr)
            toggle_reset(hal, cfg->gcc_base + cfg->gcc_usb_bcr, 20u);
        if (!set_rcg(hal, 0x3902cu, (1u << 8) | 5u) || !set_rcg(hal, 0x39044u, 0u)) {
            hal->last_stage = -(int)QUL_STAGE_CLOCKS_RESETS;
            return 0;
        }
        if (!enable_branch(hal, 0x39088u) || !enable_branch(hal, 0x39018u) ||
            !enable_branch(hal, 0x3908cu) || !enable_branch(hal, 0x39024u) ||
            !enable_branch(hal, 0x39028u)) {
            hal->last_stage = -(int)QUL_STAGE_CLOCKS_RESETS;
            return 0;
        }
        if (cfg->gcc_phy_bcr)
            toggle_reset(hal, cfg->gcc_base + cfg->gcc_phy_bcr, 150u);
    }

    /* Stage 5: SMMU Coherent WB-ISH identity context */
    hal->last_stage = QUL_STAGE_SMMU;
    if (ops->smmu_map_wb_ish && cfg->smmu_base) {
        if (!ops->smmu_map_wb_ish(ops->cookie, cfg->smmu_base, cfg->smmu_sid)) {
            hal->last_stage = -(int)QUL_STAGE_SMMU;
            return 0;
        }
    }

    /* Stage 6: HS PHY + Repeater */
    hal->last_stage = QUL_STAGE_HS_PHY;
    if (cfg->hs_phy_type == QUL_HS_PHY_EUSB2) {
        if (!bring_up_repeater(hal, 0)) {
            hal->last_stage = -(int)QUL_STAGE_HS_PHY;
            return 0;
        }
    }
    init_hs_phy(hal);
    udelay(hal, 2000u);

    /* Stage 7: SS PHY (with UTMI fallback if cable/PHY does not train) */
    hal->last_stage = QUL_STAGE_SS_PHY;
    hal->superspeed_ready = (uint8_t)init_ss_phy(hal, 0);
    if (!hal->superspeed_ready)
        select_utmi_clock_fallback(hal);

    /* Stage 8: Verify DWC3 core ID */
    hal->last_stage = QUL_STAGE_CORE_ID;
    uint32_t id = rd32(hal, cfg->dwc3_base + DWC3_GSNPSID);
    hal->gsnpsid = id;
    if ((id & 0xffff0000u) != 0x55330000u &&
        (id & 0xffff0000u) != 0x33310000u &&
        (id & 0xffff0000u) != 0x33320000u) {
        hal->last_stage = -(int)QUL_STAGE_CORE_ID;
        return 0;
    }
    hal->ghwparams0 = rd32(hal, cfg->dwc3_base + DWC3_GHWPARAMS0);
    hal->ghwparams3 = rd32(hal, cfg->dwc3_base + DWC3_GHWPARAMS3);
    hal->ghwparams7 = rd32(hal, cfg->dwc3_base + DWC3_GHWPARAMS7);

    hal->last_stage = QUL_STAGE_READY;
    hal->initialized = 1u;
    return 1;
}

int qul_hal_set_vbus(struct qul_hal_state *hal, int on)
{
    if (!hal || !hal->initialized || !hal->cfg->qscratch_offset)
        return 0;
    uint64_t ss = hal->cfg->dwc3_base + hal->cfg->qscratch_offset + QSCRATCH_SS_PHY_CTRL;
    uint64_t hs = hal->cfg->dwc3_base + hal->cfg->qscratch_offset + QSCRATCH_HS_PHY_CTRL;
    const uint32_t ss_bits = (1u << 24);
    const uint32_t hs_bits = (1u << 20) | (1u << 28);
    uint32_t ssv = rd32(hal, ss);
    uint32_t hsv = rd32(hal, hs);
    if (on) {
        wr32(hal, ss, ssv | ss_bits);
        wr32(hal, hs, hsv | hs_bits);
    } else {
        wr32(hal, ss, ssv & ~ss_bits);
        wr32(hal, hs, hsv & ~hs_bits);
    }
    hal->vbus_on = on ? 1u : 0u;
    return 1;
}

int qul_hal_set_role(struct qul_hal_state *hal, int host_mode, int reverse_orientation)
{
    if (!hal || !hal->initialized)
        return 0;

    if (hal->cfg->hs_phy_type == QUL_HS_PHY_EUSB2) {
        if (!bring_up_repeater(hal, host_mode))
            return 0;
    }

    if (hal->cfg->ss_phy_type != QUL_SS_PHY_NONE && hal->cfg->ss_phy_base) {
        hal->superspeed_ready = (uint8_t)init_ss_phy(hal, reverse_orientation);
        if (!hal->superspeed_ready)
            select_utmi_clock_fallback(hal);
    }

    uint32_t gctl = rd32(hal, hal->cfg->dwc3_base + DWC3_GCTL);
    gctl = (gctl & ~DWC3_GCTL_PRTCAPDIR_MASK) |
           (host_mode ? DWC3_GCTL_PRTCAP_HOST : DWC3_GCTL_PRTCAP_DEVICE);
    wr32(hal, hal->cfg->dwc3_base + DWC3_GCTL, gctl);
    hal->role_host = host_mode ? 1u : 0u;
    return 1;
}

int qul_hal_quiesce(struct qul_hal_state *hal)
{
    if (!hal || !hal->initialized)
        return 0;
    (void)qul_hal_set_vbus(hal, 0);
    hal->initialized = 0u;
    return 1;
}
