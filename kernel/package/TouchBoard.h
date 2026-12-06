// SPDX-License-Identifier: BSD-2-Clause-Patent
// qvanise (NT01 / SM8650 / pineapple) touch controller board facts and pure helpers. Every constant states its source.
// Nothing here touches hardware; TouchProbe.cpp owns the MMIO. Host-tested by TouchBoardTests.c.
#ifndef SHENG_TOUCH_BOARD_H
#define SHENG_TOUCH_BOARD_H
#include <stdint.h>

// NT01 active.dts: spi@a90000 under qcom,qupv3_1_geni_se@ac0000 (reg 0xac0000 size 0x2000; engine reg 0xa90000 size 0x4000).
#define TB_QUP_WRAPPER_BASE 0x00ac0000ULL
#define TB_SE_BASE 0x00a90000ULL
#define TB_SE_SIZE 0x4000ULL
// NT01 active.dts: qcom,qupv3_1_geni_se@ac0000 has iommus = <&apps_smmu 0xa3 0x00>; apps_smmu@15000000.
#define TB_QUP_SMMU_SID 0xa3
#define TB_APPS_SMMU_BASE 0x15000000ULL
#define TB_APPS_SMMU_SIZE 0xd0000ULL
// gcc-pineapple.ko (SM8650): GCC at 0x100000 per DT (clock-controller@100000).
#define TB_GCC_BASE 0x00100000ULL
#define TB_GCC_VOTE_ENABLE 0x52008            // enable_reg of every QUPv3 wrap1 branch below
#define TB_GCC_GPLL0_ENABLE 0x52020           // gcc-pineapple.ko: gcc_gpll0 enable_reg 0x52020, bit 0
#define TB_GCC_GPLL0_MODE 0x0
#define TB_VOTE_WRAP1_CORE_2X (1u<<18)        // gcc_qupv3_wrap1_core_2x_clk, halt 0x23154
#define TB_VOTE_WRAP1_CORE (1u<<19)           // gcc_qupv3_wrap1_core_clk, halt 0x23144
#define TB_VOTE_WRAP1_M_AHB (1u<<20)          // gcc_qupv3_wrap_1_m_ahb_clk, halt 0x2313c
#define TB_VOTE_WRAP1_S_AHB (1u<<21)          // gcc_qupv3_wrap_1_s_ahb_clk, halt 0x23140
#define TB_VOTE_WRAP1_S4 (1u<<26)             // gcc_qupv3_wrap1_s4_clk, halt 0x183bc
#define TB_VOTE_ALL (TB_VOTE_WRAP1_CORE_2X|TB_VOTE_WRAP1_CORE|TB_VOTE_WRAP1_M_AHB|TB_VOTE_WRAP1_S_AHB|TB_VOTE_WRAP1_S4)
#define TB_HALT_CORE_2X 0x23154
#define TB_HALT_CORE 0x23144
#define TB_HALT_M_AHB 0x2313c
#define TB_HALT_S_AHB 0x23140
#define TB_HALT_S4 0x183bc
#define TB_CBCR_CLK_OFF (1u<<31)
// gcc-pineapple.ko: gcc_qupv3_wrap1_s4_clk_src cmd_rcgr 0x183c8, DFS-managed (clk-rcg2.c SE_* macros).
#define TB_S4_RCG 0x183c8
#define TB_RCG_CMD 0x0
#define TB_RCG_CFG 0x4
#define TB_RCG_DFSR_CMD 0x14                  // bit0 DFS enable, bits 4:1 current level
#define TB_RCG_PERF_CFG(l) (0x1c+4*(l))
#define TB_RCG_PERF_M(l) (0x5c+4*(l))
#define TB_RCG_PERF_N(l) (0x9c+4*(l))
#define TB_DFS_LEVELS 8
// TLMM (pinctrl-pineapple.ko: pinctrl@f000000 + tile 0x100000 = 0x0f100000; ctl_reg = 0x1000*gpio, io_reg = +4).
#define TB_TLMM_BASE 0x0f100000ULL
#define TB_GPIO_STRIDE 0x1000
#define TB_GPIO_SPI_MISO 48                   // NT01 active.dts qup_spi4_data_clk: gpio48/49/50, qup_spi4_cs: gpio51
#define TB_GPIO_SPI_MOSI 49
#define TB_GPIO_SPI_CLK 50
#define TB_GPIO_SPI_CS 51
#define TB_GPIO_IRQ 162                       // NT01 active.dts novatek@0: novatek,irq-gpio = <&tlmm 0xa2 0x00> (gpio162)
// pinctrl-pineapple.ko pineapple_groups[162] (+0x40 = 0x024198e8):
// intr_wakeup_present_bit = 6 (0x40), intr_wakeup_enable_bit = 7 (0x80), intr_target_bit = 8 (kpss = 3).
// pinctrl-msm.ko msm_gpio_wakeirq sets bit 7 in TLMM GPIO_INTR_CFG (+0x8) to gate GPIO162 into PDC pin 86.
#define TB_TLMM_INTR_WAKEUP_PRESENT (1u << 6)
#define TB_TLMM_INTR_WAKEUP_EN      (1u << 7)
// pinctrl-pineapple.ko pineapple_pdc_map[64]: gpio162 -> pdc_pin 86 (0x56); active.dts pdc-ranges <0x00 0x1e0 0x5e> -> SPI 480+86 = 566.
// qcom-pdc.ko: PDC at 0xb220000, version at +0x1000, IRQ_i_CFG at +0x110 + 4*pin, PDC_EDGE_RISING = 6, v3.2+ enable = bit 3.
#define TB_PDC_BASE 0x0b220000ULL
#define TB_PDC_SIZE 0x2000ULL
#define TB_PDC_VERSION 0x1000u
#define TB_PDC_IRQ_CFG(pin) (0x110u + 4u * (unsigned)(pin))
#define TB_PDC_ENABLE_BANK(pin) (0x10u + 4u * ((unsigned)(pin) / 32u))
#define TB_PDC_EDGE_RISING 6u
#define TB_PDC_CFG_ENABLE (1u << 3)
#define TB_PDC_TOUCH_PIN 86u
#define TB_TOUCH_GIC_SPI (0x1e0u + TB_PDC_TOUCH_PIN)
#define TB_TOUCH_INTID (32u + TB_TOUCH_GIC_SPI)
// NT01 active.dts interrupt-controller@b220000 reg[1]: 0x174000f0 size 0x64 (APSS GIC SPI CFG, direct MMIO, no qcom,scm-spi-cfg).
// qcom-pdc.ko qcom_pdc_gic_set_type: reg = (gic_spi / 32) * 4, bit = 1u << (gic_spi % 32); 0 = edge, 1 = level.
#define TB_APSS_SPI_CFG_BASE 0x17400000ULL
#define TB_APSS_SPI_CFG_SIZE 0x1000ULL
#define TB_APSS_SPI_CFG_OFF  0x0f0u
#define TB_APSS_SPI_CFG_REG(spi) (TB_APSS_SPI_CFG_OFF + 4u * ((unsigned)(spi) / 32u))
#define TB_APSS_SPI_CFG_BIT(spi) (1u << ((unsigned)(spi) % 32u))
#define TB_FUNC_QUP1_SE4 1                    // pinctrl-pineapple.ko PINGROUP(48..51, qup1_se4, ...): function slot 1
#define TB_DRIVE_6MA 2                        // drive-strength = <6>: 2 mA steps encoded as (mA/2)-1
#define TB_PULL_DOWN 1u                       // NT01 active.dts qup_spi4_*: bias-pull-down (pull bits 1:0 = 1)
#define TB_SPI_MODE 0                         // NT01 active.dts novatek@0: spi-max-frequency 9600000 (0x927c00), mode 0
#define TB_SPI_DEFAULT_HZ 9600000u            // board DT: novatek@0 spi-max-frequency = <0x927c00>
#define TB_SPI_MAX_HZ 9600000u

static inline uint32_t tb_pin_cfg(unsigned func, unsigned drive_code) {return TB_PULL_DOWN|((func&15u)<<2)|((drive_code&7u)<<6);}
static inline uint32_t tb_tlmm_ctl(unsigned gpio) {return (uint32_t)gpio*TB_GPIO_STRIDE;}
static inline uint32_t tb_tlmm_io(unsigned gpio) {return (uint32_t)gpio*TB_GPIO_STRIDE+4;}

// Source clock rates by RCG source-select value (gcc_parent_map_0 in gcc-pineapple.ko: 0 = TCXO, 1 = GPLL0 main, 6 = GPLL0 even).
static inline uint64_t tb_src_hz(unsigned sel) {return sel==0?19200000ULL:sel==1?600000000ULL:sel==6?300000000ULL:0;}
// clk-rcg2.c calc_rate: half-integer divider, then M/N.
static inline uint64_t tb_calc_rate(uint64_t prate, uint32_t m, uint32_t n, unsigned mode, unsigned hid) {
    if (hid) {prate*=2;prate/=hid+1;}
    if (mode && n) {prate*=m;prate/=n;}
    return prate;
}
// Frequency of DFS level l from its CFG (src 10:8, mode 13:12, hid 4:0 on this 5-bit RCG), M register and N register
// (stored inverted: n = (~N & mask) + m, mnd_width 16).
static inline uint64_t tb_dfs_level_hz(uint32_t cfg, uint32_t mreg, uint32_t nreg) {
    unsigned src=(cfg>>8)&7,mode=(cfg>>12)&3,hid=cfg&0x1f;
    uint32_t m=0,n=0;
    if (mode) {m=mreg&0xffff;n=((~nreg)&0xffff)+m;}
    return tb_calc_rate(tb_src_hz(src),m,n,mode,hid);
}
struct tb_clock_choice {unsigned level, div;uint64_t sclk_hz, actual_hz;};
// Choose the DFS level that gives the highest SPI rate not above target with divider div = ceil(sclk / (os * target)).
// Returns 0 on success.
static inline int tb_choose_clock(const uint64_t *level_hz, unsigned n, unsigned os, unsigned target, struct tb_clock_choice *out) {
    int found=0;
    for (unsigned l=0;l<n;++l) {
        uint64_t f=level_hz[l];if (!f) continue;
        uint64_t d=((f+(uint64_t)os*target-1)/((uint64_t)os*target));if (d<1) d=1;if (d>0xfff) continue;
        uint64_t actual=f/(os*d);if (actual>target) continue;
        if (!found || actual>out->actual_hz || (actual==out->actual_hz && d<out->div)) {
            out->level=l;out->div=(unsigned)d;out->sclk_hz=f;out->actual_hz=actual;found=1;
        }
    }
    return found?0:-1;
}
#endif
