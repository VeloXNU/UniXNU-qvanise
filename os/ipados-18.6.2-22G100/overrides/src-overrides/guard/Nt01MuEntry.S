/* Stock direct Image continuation: validate before touching firmware target RAM. */
#ifndef CHECKPOINT_BASE
#define CHECKPOINT_BASE 0xd7f80000
#endif
#ifndef NT01_RUN_TAG
#define NT01_RUN_TAG 0
#endif

.section .text.entry, "ax"
.global ProbeEntry
ProbeEntry:
#if defined(NT01_GUARD_CHECKPOINT)
    /* Observation infrastructure (v84+): zero the whole 2 MiB RAMCON window
     * (PA 0xD7E00000..0xD7FFFFFF) before writing any marker, so every marker
     * read back from a dump provably originates from this boot instead of a
     * stale value left by a previous run.  2 MiB of stp xzr,xzr at 16 B/iter
     * (131,072 iterations) costs well under 1 ms; the watchdog is untouched. */
    mov x9, #0xD7E00000
    mov x10, #0x200000
    add x10, x9, x10
1:
    stp xzr, xzr, [x9], #16
    cmp x9, x10
    b.lo 1b
    dsb sy
    /* Slot 0: entered the guard (RAMCON + 0x180000 + 0). */
    ldr x9, CheckpointBase
    mov w10, #0x3031
    movk w10, #0x4e54, lsl #16
    str w10, [x9]
#endif
#if NT01_RUN_TAG != 0
    /* Per-build run tag so stale checkpoints from a previous boot can be
     * identified (0xd7f80000 + 0x1f0). */
    ldr x9, CheckpointBase
    ldr w10, RunTag
    str w10, [x9, #0x1f0]
#endif
#if defined(NT01_GUARD_CHECKPOINT_REGS)
    /* v13 entry register dump: x0 low/high, SP low.  W12/W13 are added after
     * the CurrentEL/SCTLR reads below, before the validation call. */
    ldr x9, CheckpointBase
    str w0, [x9, #0x50]
    lsr x10, x0, #32
    str w10, [x9, #0x5c]
    mov x10, sp
    str w10, [x9, #0x60]
#endif
    mrs x12, CurrentEL
#if defined(NT01_GUARD_CHECKPOINT_REGS)
    ldr x9, CheckpointBase
    str w12, [x9, #0x54]
#endif
    cmp x12, #EXPECTED_EL
    b.ne Stock
#if EXPECTED_EL == 4
    mrs x13, SCTLR_EL1
#elif EXPECTED_EL == 8
    mrs x13, SCTLR_EL2
#else
#error Unsupported AArch64 NT01 entry EL
#endif
#if defined(NT01_GUARD_CHECKPOINT_REGS)
    ldr x9, CheckpointBase
    str w13, [x9, #0x58]
#endif
    mov x14, #0x1005
    tst x13, x14
    b.ne Stock

    adr x10, ScratchStackEnd
    mov x11, sp
    mov sp, x10
    stp x0, x1, [sp, #-64]!
    stp x2, x3, [sp, #16]
    stp x18, x30, [sp, #32]
    str x11, [sp, #48]

#if defined(NT01_GUARD_CHECKPOINT_FDT)
    /* v14 FDT header dump before validation: magic, totalsize,
     * off_dt_struct, off_dt_strings, off_rsvmap, version. */
    ldr x9, CheckpointBase
    ldr w10, [x0, #0x00]
    rev w10, w10
    str w10, [x9, #0x70]
    ldr w10, [x0, #0x04]
    rev w10, w10
    str w10, [x9, #0x74]
    ldr w10, [x0, #0x08]
    rev w10, w10
    str w10, [x9, #0x78]
    ldr w10, [x0, #0x0c]
    rev w10, w10
    str w10, [x9, #0x7c]
    ldr w10, [x0, #0x10]
    rev w10, w10
    str w10, [x9, #0x80]
    ldr w10, [x0, #0x14]
    rev w10, w10
    str w10, [x9, #0x84]
#endif

#if defined(NT01_GUARD_SKIP_VALIDATION)
    /* v15: force the validation result to pass; do not read the FDT. */
    mov w15, #1
#if defined(NT01_GUARD_CHECKPOINT)
    ldr x9, CheckpointBase
    mov w10, #0x3032
    movk w10, #0x4e54, lsl #16
    str w10, [x9, #16]
#endif
#else
    mov x3, x12
    mov x4, x13
    mov x1, x0
    adr x2, ProbeEntry
    ldr x6, ProbeRva
    sub x2, x2, x6
    adr x5, Layout
#if defined(NT01_GUARD_NOOP_VALIDATION)
    /* v19 isolation: same call shape, no FDT access, always returns 1. */
    bl Nt01MuNoop
#else
    bl Nt01MuLayoutSafe
#endif
#if defined(NT01_GUARD_CHECKPOINT)
    /* Slot 1: validation accepted. */
    cbz w0, CheckpointNoValidation
    ldr x9, CheckpointBase
    mov w10, #0x3032
    movk w10, #0x4e54, lsl #16
    str w10, [x9, #16]
CheckpointNoValidation:
#endif
    mov w15, w0
#endif
    str w15, [sp, #56]
    cbz w15, 1f
#if !defined(NT01_GUARD_NO_DIAG)
    /* Green splash marker and Gunyah watchdog, still on the scratch stack. */
    bl Nt01MuDiagnostics
    str w0, [sp, #56] /* A rejected watchdog handoff follows Stock after restoring the ABI. */
#endif
1:
    ldp x0, x1, [sp]
    ldp x2, x3, [sp, #16]
    ldp x18, x30, [sp, #32]
    ldr x11, [sp, #48]
    ldr w15, [sp, #56]
    mov sp, x11
    cbz w15, Stock

#if defined(NT01_GUARD_SKIP_COPY)
    /* v11 self-check: validation only.  Do not copy the FD, do not run the
     * cache maintenance, and do not execute Mu; go straight to Stock with
     * the original registers/SP. */
    b Stock
#else
    adr x4, ProbeEntry
    ldr x5, SourceOffset
    add x4, x4, x5
    ldr x5, FdBase
    ldr x6, FdBytes
Copy:
    ldp x7, x8, [x4], #16
    stp x7, x8, [x5], #16
    subs x6, x6, #16
    b.ne Copy

    ldr x5, FdBase
    ldr x6, FdBytes
    add x6, x5, x6
    mrs x9, ctr_el0
    ubfx x9, x9, #16, #4
    mov x8, #4
    lsl x9, x8, x9
    mov x8, x5
Publish:
    dc cvac, x8
    add x8, x8, x9
    cmp x8, x6
    b.lo Publish
    dsb sy
    ic iallu
    dsb sy
    isb
#if defined(NT01_GUARD_CHECKPOINT)
    /* Slot 2: FD copy + cache maintenance completed. */
    ldr x9, CheckpointBase
    mov w10, #0x3033
    movk w10, #0x4e54, lsl #16
    str w10, [x9, #32]
#endif
#if defined(NT01_GUARD_RELOCATE_FDT)
    /* Relocate incoming FDT to hardcoded NT01_FDT_BASE (FDT_ADDRESS) if needed,
     * preserving x5 (FD_BASE), x1, x2, x3, x18, x30, sp. */
    ldr x6, FdtAddr
    cmp x0, x6
    b.eq FdtRelocDone
    ldr w7, [x0, #0]
    rev w7, w7
    mov w8, #0xfeed
    movk w8, #0xd00d, lsl #16
    cmp w7, w8
    b.ne FdtRelocDone
    ldr w7, [x0, #4]
    rev w7, w7
    cmp x7, #40
    b.lo FdtRelocDone
    ldr x8, FdtMaxBytes
    cmp x7, x8
    b.hi FdtRelocDone
    add x7, x7, #15
    bic x7, x7, #15
    mov x11, x7
    cmp x0, x6
    b.hi FdtCopyFwd
    add x8, x0, x7
    cmp x8, x6
    b.ls FdtCopyFwd
    add x4, x0, x11
    add x8, x6, x11
FdtCopyBackLoop:
    ldp x9, x10, [x4, #-16]!
    stp x9, x10, [x8, #-16]!
    subs x7, x7, #16
    b.ne FdtCopyBackLoop
    b FdtCacheClean
FdtCopyFwd:
    mov x4, x0
    mov x8, x6
FdtCopyFwdLoop:
    ldp x9, x10, [x4], #16
    stp x9, x10, [x8], #16
    subs x7, x7, #16
    b.ne FdtCopyFwdLoop
FdtCacheClean:
    add x7, x6, x11
    mrs x9, ctr_el0
    ubfx x9, x9, #16, #4
    mov x8, #4
    lsl x9, x8, x9
    mov x8, x6
FdtCleanLoop:
    dc cvac, x8
    add x8, x8, x9
    cmp x8, x7
    b.lo FdtCleanLoop
    dsb sy
    mov x0, x6
#if defined(NT01_GUARD_CHECKPOINT)
    ldr x9, CheckpointBase
    str w0, [x9, #0x88]
    str w11, [x9, #0x8c]
#endif
FdtRelocDone:
#endif
#if defined(NT01_GUARD_STOCK_AFTER_COPY)
    /* v10 self-check: the FD copy above happened, but do not execute it.
     * Reuse the existing Stock continuation (same registers/SP/state as a
     * guard rejection) so the stock Android kernel boots normally. */
    b Stock
#else
#if defined(NT01_GUARD_CHECKPOINT)
    /* Slot 3: about to execute the FD (Mu path). */
    ldr x9, CheckpointBase
    mov w10, #0x3034
    movk w10, #0x4e54, lsl #16
    str w10, [x9, #48]
#endif
    br x5
#endif
#endif /* NT01_GUARD_SKIP_COPY */

Stock:
#if defined(NT01_GUARD_CHECKPOINT)
    /* Slot 4: stock Android continuation. */
    ldr x9, CheckpointBase
    mov w10, #0x30ff
    movk w10, #0x4e54, lsl #16
    str w10, [x9, #64]
#endif
    adr x16, ProbeEntry
    ldr x17, StockDelta
    add x16, x16, x17
    br x16

.balign 8
ProbeRva:
    .quad STOCK_EXTENT
StockDelta:
    .quad STOCK_DELTA
SourceOffset:
    .quad GUARD_BYTES
FdBytes:
    .quad FD_SIZE
Layout:
    .quad IMAGE_BASE, IMAGE_END
FdBase:
    .quad FD_BASE, FD_END
    .quad STACK_BASE, STACK_END
    .quad HEAP_BASE, HEAP_END
    .quad FDT_ADDRESS, EXPECTED_EL, FDT_BYTES
CheckpointBase:
    .quad CHECKPOINT_BASE
FdtAddr:
    .quad FDT_ADDRESS
FdtMaxBytes:
    .quad FDT_BYTES
RunTag:
    .quad NT01_RUN_TAG

.balign 16
    .space 2048
ScratchStackEnd:
