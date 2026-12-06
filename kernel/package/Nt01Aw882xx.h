/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Awinic AW882xx SmartPA I2C register helpers for NT01 (qvanise): four amplifiers on i2c@98c000 at 0x34..0x37 over Primary I2S/TDM.
 * Pure register encoding/decoding and state classification; no I/O or OS dependencies. */
#ifndef NT01_AW882XX_H
#define NT01_AW882XX_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define AW_AMPS 4u

/* Register addresses shared across the AW882xx family (8-bit reg, 16-bit big-endian value). */
#define AW_REG_ID       0x00u
#define AW_REG_SYSST    0x01u
#define AW_REG_SYSINT   0x02u
#define AW_REG_SYSINTM  0x03u
#define AW_REG_SYSCTRL  0x04u
#define AW_REG_SYSCTRL2 0x05u
#define AW_REG_I2SCTRL1 0x06u
#define AW_REG_I2SCTRL2 0x07u
#define AW_REG_I2SCTRL3 0x08u
#define AW_REG_HAGCCFG4 0x0cu
#define AW_REG_I2SCFG1  0x13u
#define AW_REG_VBAT     0x21u
#define AW_REG_PVDD     0x23u
#define AW_REG_PLLCTRL1 0x54u

/* Known AW882xx family chip IDs (reg 0x00). */
#define AW_CHIP_ID_88261 0x2113u
#define AW_CHIP_ID_88166 0x2013u
#define AW_CHIP_ID_88264 0x2008u
#define AW_CHIP_ID_88230 0x1852u

/* SYSST (0x01) status bits. */
#define AW_SYSST_PLLS   (1u << 0)
#define AW_SYSST_OTHS   (1u << 1)
#define AW_SYSST_OCDS   (1u << 3)
#define AW_SYSST_CLKS   (1u << 4)
#define AW_SYSST_NOCLKS (1u << 5)
#define AW_SYSST_SWS    (1u << 8)
#define AW_SYSST_BSTS   (1u << 9)
#define AW_SYSST_BSTOCS (1u << 11)
#define AW_SYSST_UVLS   (1u << 14)
#define AW_SYSST_PLL_OK (AW_SYSST_PLLS | AW_SYSST_CLKS)
#define AW_SYSST_ERRORS (AW_SYSST_OTHS | AW_SYSST_OCDS | AW_SYSST_NOCLKS | AW_SYSST_BSTOCS | AW_SYSST_UVLS)

/* SYSCTRL (0x04) control bits. */
#define AW_SYSCTRL_PWDN      (1u << 0)
#define AW_SYSCTRL_AMPPD     (1u << 1)
#define AW_SYSCTRL_HMUTE     (1u << 8)
#define AW_SYSCTRL_ULS_HMUTE (1u << 14)

/* SYSCTRL2 (0x05) volume on 0x2113/0x2013: 0.125 dB/step below 6 dB, 6 dB/step in bits [9:6]; 720 (90 dB -> reg 0x03c0) = mute. */
#define AW_VOL_MASK 0x03ffu
#define AW_MUTE_VOL 720u

/* I2SCTRL1 (0x06): 48 kHz (8), 32fs (0 << 4), 16-bit (0 << 6), Philips I2S (0 << 8), CHSEL (bits 11:10). */
#define AW_I2SCTRL1_FMT_MASK   0x0fffu
#define AW_I2S_SR_48K          8u
#define AW_I2S_BCK_32FS        (0u << 4)
#define AW_I2S_FS_16BIT        (0u << 6)
#define AW_I2S_MD_PHILIPS      (0u << 8)
#define AW_I2S_CHSEL_LEFT      (1u << 10)
#define AW_I2S_CHSEL_RIGHT     (2u << 10)

/* I2SCTRL2 (0x07): I2S mode (SLOT_NUM=0 in 14:12), RXL=0, RXR=1. */
#define AW_I2SCTRL2_SLOT_MASK  0x70ffu
#define AW_I2SCTRL2_I2S_STEREO 0x0010u

uint8_t aw882xx_addr(unsigned index);
unsigned aw882xx_is_right(unsigned index);
uint32_t aw882xx_encode_write(uint8_t reg, uint16_t val, uint8_t out[3]);
uint16_t aw882xx_decode_read(uint32_t geni_rx_word);
uint16_t aw882xx_format_i2sctrl1(uint16_t cur, unsigned is_right);
uint16_t aw882xx_format_i2sctrl2(uint16_t cur);
uint16_t aw882xx_volume_reg(uint16_t chip_id, uint16_t cur_sysctrl2, unsigned atten_eighth_db);
uint16_t aw882xx_sysctrl_power_on(uint16_t cur, uint16_t chip_id, int unmute);
uint16_t aw882xx_sysctrl_power_down(uint16_t cur, uint16_t chip_id);
int aw882xx_pll_locked(uint16_t sysst);
int aw882xx_has_errors(uint16_t sysst);

#ifdef __cplusplus
}
#endif
#endif
