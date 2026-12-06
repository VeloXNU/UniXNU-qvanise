/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Nt01Aw882xx.h"

uint8_t aw882xx_addr(unsigned index)
{
    return index < AW_AMPS ? (uint8_t)(0x34u + index) : 0u;
}

unsigned aw882xx_is_right(unsigned index)
{
    /* Even channels (0x34, 0x36) take Left; odd channels (0x35, 0x37) take Right in Phase 1 stereo-over-I2S bring-up. */
    return (index & 1u) != 0u;
}

uint32_t aw882xx_encode_write(uint8_t reg, uint16_t val, uint8_t out[3])
{
    out[0] = reg;
    out[1] = (uint8_t)(val >> 8);
    out[2] = (uint8_t)(val & 0xffu);
    return 3u;
}

uint16_t aw882xx_decode_read(uint32_t geni_rx_word)
{
    /* GeniI2c packs the first received byte (MSB on the wire) into bits [7:0] and the second (LSB) into bits [15:8]. */
    return (uint16_t)(((geni_rx_word & 0xffu) << 8) | ((geni_rx_word >> 8) & 0xffu));
}

uint16_t aw882xx_format_i2sctrl1(uint16_t cur, unsigned is_right)
{
    uint16_t v = (uint16_t)(cur & ~AW_I2SCTRL1_FMT_MASK);
    v |= (uint16_t)(AW_I2S_SR_48K | AW_I2S_BCK_32FS | AW_I2S_FS_16BIT | AW_I2S_MD_PHILIPS);
    v |= (uint16_t)(is_right ? AW_I2S_CHSEL_RIGHT : AW_I2S_CHSEL_LEFT);
    return v;
}

uint16_t aw882xx_format_i2sctrl2(uint16_t cur)
{
    return (uint16_t)((cur & ~AW_I2SCTRL2_SLOT_MASK) | AW_I2SCTRL2_I2S_STEREO);
}

uint16_t aw882xx_volume_reg(uint16_t chip_id, uint16_t cur_sysctrl2, unsigned atten_eighth_db)
{
    (void)chip_id;
    /* AW88261 / AW88166 SYSCTRL2[9:0]: 48 steps (6 dB) in bits [9:6], remainder in bits [5:0]; cap at mute (0x2d0). */
    if (atten_eighth_db > AW_MUTE_VOL)
        atten_eighth_db = AW_MUTE_VOL;
    uint16_t vol = (uint16_t)(((atten_eighth_db / 48u) << 6) | (atten_eighth_db % 48u));
    return (uint16_t)((cur_sysctrl2 & ~AW_VOL_MASK) | (vol & AW_VOL_MASK));
}

uint16_t aw882xx_sysctrl_power_on(uint16_t cur, uint16_t chip_id, int unmute)
{
    uint16_t v = (uint16_t)(cur & ~(AW_SYSCTRL_PWDN | AW_SYSCTRL_AMPPD));
    if (unmute) {
        v = (uint16_t)(v & ~AW_SYSCTRL_HMUTE);
        if (chip_id == AW_CHIP_ID_88261)
            v = (uint16_t)(v & ~AW_SYSCTRL_ULS_HMUTE);
    } else {
        v = (uint16_t)(v | AW_SYSCTRL_HMUTE);
    }
    return v;
}

uint16_t aw882xx_sysctrl_power_down(uint16_t cur, uint16_t chip_id)
{
    uint16_t v = (uint16_t)(cur | AW_SYSCTRL_HMUTE | AW_SYSCTRL_AMPPD | AW_SYSCTRL_PWDN);
    if (chip_id == AW_CHIP_ID_88261)
        v = (uint16_t)(v | AW_SYSCTRL_ULS_HMUTE);
    return v;
}

int aw882xx_pll_locked(uint16_t sysst)
{
    return (sysst & AW_SYSST_PLL_OK) == AW_SYSST_PLL_OK;
}

int aw882xx_has_errors(uint16_t sysst)
{
    return (sysst & AW_SYSST_ERRORS) != 0u;
}
