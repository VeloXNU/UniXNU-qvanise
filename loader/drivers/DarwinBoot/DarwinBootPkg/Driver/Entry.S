// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <AsmMacroLib.h>

ASM_FUNC(DarwinCurrentEl)
  mrs x0, CurrentEL
  ret

// x0=PA, x1=size: write back and drop the data cache lines of a mapped range.
ASM_FUNC(DarwinFlush)
  cbz x1, 2f
  add x1, x0, x1
  mrs x2, ctr_el0
  ubfx x2, x2, #16, #4
  mov x3, #4
  lsl x2, x3, x2
  sub x3, x2, #1
  bic x0, x0, x3
1:
  dc civac, x0
  add x0, x0, x2
  cmp x0, x1
  b.lo 1b
  dsb sy
2:
  ret

// x0=boot_args PA, x1=entry PA, x2=owned PA, x3=owned size, x4=frame buffer
// PA (0 for none), x5=its size in bytes. EL1 only.
ASM_FUNC(DarwinEnter)
  msr daifset, #15
  movz x9, #0xd7f8, lsl #16
  movz w10, #0x30e1
  movk w10, #0x4e54, lsl #16
  add x11, x9, #0x2c4
  str w10, [x11]
  dc civac, x11
  dsb sy
  add x5, x2, x3
  mrs x6, ctr_el0
  ubfx x6, x6, #16, #4
  mov x7, #4
  lsl x6, x7, x6
  sub x7, x6, #1
  bic x4, x2, x7
  dsb sy
1:
  dc civac, x4
  add x4, x4, x6
  cmp x4, x5
  b.lo 1b
  dsb sy
  ic iallu
  dsb sy
  isb
  movz x9, #0xd7f8, lsl #16
  movz w10, #0x30e2
  movk w10, #0x4e54, lsl #16
  add x11, x9, #0x2c8
  str w10, [x11]
  dc civac, x11
  dsb sy
  mrs x4, sctlr_el1
  bic x4, x4, #1
  bic x4, x4, #4
  bic x4, x4, #0x1000
  movz x9, #0xd7f8, lsl #16
  movz w10, #0x30e3
  movk w10, #0x4e54, lsl #16
  add x11, x9, #0x2cc
  str w10, [x11]
  dc civac, x11
  dsb sy
  msr sctlr_el1, x4
  isb
  tlbi vmalle1
  dsb sy
  isb
  movz x9, #0xd7f8, lsl #16
  movz w10, #0x30e4
  movk w10, #0x4e54, lsl #16
  add x11, x9, #0x2d0
  str w10, [x11]
  dc civac, x11
  dsb sy
  movz x9, #0xd7f8, lsl #16
  add x11, x9, #0x2d4
  str w1, [x11]
  dc civac, x11
  dsb sy
  br x1
