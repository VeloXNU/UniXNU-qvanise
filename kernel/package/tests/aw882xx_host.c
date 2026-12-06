/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdio.h>
#include <stdlib.h>
#include "../Nt01Aw882xx.h"

static unsigned checks;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } ++checks; } while (0)

int main(void)
{
    CHECK(aw882xx_addr(0) == 0x34);
    CHECK(aw882xx_addr(1) == 0x35);
    CHECK(aw882xx_addr(2) == 0x36);
    CHECK(aw882xx_addr(3) == 0x37);
    CHECK(aw882xx_addr(4) == 0);
    CHECK(aw882xx_is_right(0) == 0 && aw882xx_is_right(1) == 1 && aw882xx_is_right(2) == 0 && aw882xx_is_right(3) == 1);

    uint8_t buf[3] = {0};
    CHECK(aw882xx_encode_write(AW_REG_SYSCTRL, 0x2113u, buf) == 3);
    CHECK(buf[0] == 0x04 && buf[1] == 0x21 && buf[2] == 0x13);
    CHECK(aw882xx_decode_read(0x00001321u) == 0x2113u);

    CHECK(aw882xx_format_i2sctrl1(0xf000u, 0) == 0xf408u);
    CHECK(aw882xx_format_i2sctrl1(0xf000u, 1) == 0xf808u);
    CHECK(aw882xx_format_i2sctrl2(0x8000u) == 0x8010u);

    /* -12 dB = 96/8 dB -> two 6 dB steps (2 << 6) = 0x80 */
    CHECK(aw882xx_volume_reg(AW_CHIP_ID_88261, 0xfc00u, 96u) == 0xfc80u);
    CHECK(aw882xx_volume_reg(AW_CHIP_ID_88261, 0x0000u, 0u) == 0x0000u);
    CHECK(aw882xx_volume_reg(AW_CHIP_ID_88261, 0x0000u, 9999u) == (15u << 6)); /* 90 dB mute -> 0x3c0 */

    uint16_t sc = aw882xx_sysctrl_power_on(0x4103u, AW_CHIP_ID_88261, 1);
    CHECK((sc & (AW_SYSCTRL_PWDN | AW_SYSCTRL_AMPPD | AW_SYSCTRL_HMUTE | AW_SYSCTRL_ULS_HMUTE)) == 0);
    sc = aw882xx_sysctrl_power_down(sc, AW_CHIP_ID_88261);
    CHECK((sc & (AW_SYSCTRL_PWDN | AW_SYSCTRL_AMPPD | AW_SYSCTRL_HMUTE | AW_SYSCTRL_ULS_HMUTE)) ==
          (AW_SYSCTRL_PWDN | AW_SYSCTRL_AMPPD | AW_SYSCTRL_HMUTE | AW_SYSCTRL_ULS_HMUTE));

    CHECK(aw882xx_pll_locked(AW_SYSST_PLLS | AW_SYSST_CLKS) == 1);
    CHECK(aw882xx_pll_locked(AW_SYSST_PLLS) == 0);
    CHECK(aw882xx_has_errors(AW_SYSST_PLLS | AW_SYSST_CLKS | AW_SYSST_SWS | AW_SYSST_BSTS) == 0);
    CHECK(aw882xx_has_errors(AW_SYSST_NOCLKS) == 1);

    printf("PASS aw882xx_host (%u checks)\n", checks);
    return 0;
}
