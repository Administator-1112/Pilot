.syntax unified
.thumb
.text
.balign 4

/*
 * Pilot General Still Hook — CP Thumb-2 Stub (Sony ILCE-6700 FW 2.00)
 *
 * Hooks 3 identical `bl #0x00481aa8` sites with ONE shared handler (r3 = enc_kind):
 *   - 0x004823b0 (Stage_MainEnc,        r3=0): MainYc @ r4[+0x5b04]
 *   - 0x004817fa (Stage_EncodeJpeg_SCN, r3=1): ScrYc  @ r4[+0x5b0c]
 *   - 0x0048207c (Stage_EncodeJpeg_THM, r3=2): ThmYc  @ r4[+0x5b14]
 *
 * Shared CP/AP memory layout (256 bytes, 64-byte aligned by AP):
 *   Line 0 (+0x00, 64B — AP->CP control):
 *     +0x00: active_event_mask (bit0=Main, bit1=SCN, bit2=THM; 0 = zero-overhead bypass)
 *     +0x04: planned_bitmap    (bit0=any planned; bit k = planned==k for 1..31)
 *     +0x08: ap_hub_ptr_lo
 *     +0x0c: ap_hub_ptr_hi
 *     +0x10: timeout_ms        (0 -> default 3000 ms)
 *     +0x14: magic             (0x53485542 "SHUB")
 *
 *   Line 1..3 (+0x40 / +0x80 / +0xc0, 64B per slot — Slot 0=Main, 1=SCN, 2=THM):
 *     +0x00: ready             (u32, CP sets 1, clears 0 on exit)
 *     +0x04: ap_done           (u32, CP clears 0, AP sets 1 to release CP)
 *     +0x08: seq_id            (r4[+0x5c0c])
 *     +0x0c: frame_idx         (r4[+0x210])
 *     +0x10: planned           (r4[+0x5c10])
 *     +0x14: sub_type          (r4[+0x218])
 *     +0x18: enc_kind          (0=Main, 1=SCN, 2=THM)
 *     +0x1c: yc_handle         (r4[+0x5b04 + enc_kind*8])
 *     +0x20: desc_5f88         (r4[+0x5f88])
 *     +0x24: canvas_wh         ([r1+0x10])
 *     +0x28: valid_wh          ([r1+0x14])
 *     +0x2c: fmt_word          ([r1+0x18])
 *     +0x30: param_ptr         (r4 = ImageParam_Capture*)
 *     +0x34: run_count         (u32, bumped by CP)
 *     +0x38: hold_ms           (u32, wait duration in ms)
 *     +0x3c: pad
 */

.global pilot_still_hook_entry
.thumb_func
pilot_still_hook_entry:
    push.w {r0-r7, r12, lr}
    mrs r7, apsr

    ldr r5, pilot_still_state_addr
    cmp r5, #0
    beq 9f

    /* r3 = enc_kind (0=Main, 1=SCN, 2=THM) */
    cmp r3, #3
    bhs 9f

    /* Refresh Line 0 (AP->CP control cache line, 64B aligned) */
    dsb sy
    mcr p15, 0, r5, c7, c14, 1
    dsb sy

    /* Fast bypass #1: event mask */
    ldr r0, [r5, #0x00]          /* active_event_mask */
    movs r2, #1
    lsls r2, r2, r3              /* 1 << enc_kind */
    tst r0, r2
    beq 9f

    /* Fast bypass #2: planned_bitmap */
    ldr r6, [r5, #0x04]          /* planned_bitmap */
    movw r2, #0x5c10
    ldr r0, [r4, r2]             /* r0 = planned */
    tst r6, #1                   /* bit 0 = wildcard (any planned) */
    bne 1f
    cmp r0, #32
    bhs 9f
    movs r2, #1
    lsls r2, r2, r0              /* 1 << planned */
    tst r6, r2
    beq 9f

1:
    /* Load timeout_ms from Line 0 (fallback 3000 ms if 0) */
    ldr r6, [r5, #0x10]
    cmp r6, #0
    bne 2f
    movw r6, #3000
2:
    /* r5 = state_addr + (enc_kind + 1) * 64 */
    adds r2, r3, #1
    add.w r5, r5, r2, lsl #6

    /* Clean+invalidate this 64B slot cache line */
    dsb sy
    mcr p15, 0, r5, c7, c14, 1
    dsb sy

    str r0, [r5, #0x10]          /* planned */
    str r3, [r5, #0x18]          /* enc_kind */
    str r4, [r5, #0x30]          /* param_ptr */

    movw r2, #0x5c0c
    ldr r0, [r4, r2]
    str r0, [r5, #0x08]          /* seq_id */

    ldr.w r0, [r4, #0x210]
    str r0, [r5, #0x0c]          /* frame_idx */

    ldr.w r0, [r4, #0x218]
    str r0, [r5, #0x14]          /* sub_type */

    /* yc_handle = r4[0x5b04 + enc_kind * 8] */
    movw r2, #0x5b04
    add.w r2, r2, r3, lsl #3
    ldr r0, [r4, r2]
    str r0, [r5, #0x1c]          /* yc_handle */

    movw r2, #0x5f88
    ldr r0, [r4, r2]
    str r0, [r5, #0x20]          /* desc_5f88 */

    /* MainEncParam* in r1 (still intact) */
    ldr r0, [r1, #0x10]
    str r0, [r5, #0x24]          /* canvas_wh */
    ldr r0, [r1, #0x14]
    str r0, [r5, #0x28]          /* valid_wh */
    ldr r0, [r1, #0x18]
    str r0, [r5, #0x2c]          /* fmt_word */

    movs r0, #0
    str r0, [r5, #0x04]          /* ap_done = 0 */

    ldr r0, [r5, #0x34]
    adds r0, r0, #1
    str r0, [r5, #0x34]          /* run_count++ */

    dmb sy
    movs r0, #1
    str r0, [r5, #0x00]          /* ready = 1 */
    dsb sy
    mcr p15, 0, r5, c7, c10, 1   /* clean slot to PoC */
    dsb sy

    /* Wait for AP handshake (busy-spin — MUST NOT call dly_tsk, otherwise CP RTOS
     * preempts Stage_MainEnc during 3-frame brackets and recycles MainYc -> irc=6!).
     * ~131,072 iters/ms (timeout_ms << 17): 3000ms ~= 3.2s, 11000ms ~= 11.8s. */
    lsls r6, r6, #17
    movs r4, #0                  /* r4 = spin_count */
4:
    adds r4, r4, #1
    lsls r0, r4, #20             /* check AP every 4096 iters */
    bne 5f
    dsb sy
    mcr p15, 0, r5, c7, c14, 1
    dsb sy
    ldr r0, [r5, #0x04]          /* ap_done */
    cbnz r0, 6f
5:
    subs r6, r6, #1
    bne 4b
6:
    str r4, [r5, #0x38]          /* hold_spins */
    movs r0, #0
    str r0, [r5, #0x00]          /* ready = 0 */
    dsb sy
    mcr p15, 0, r5, c7, c10, 1
    dsb sy

9:
    msr APSR_nzcvqg, r7
    pop.w {r0-r7, r12, lr}
    ldr.w pc, stock_encoder

.balign 4
.global pilot_still_state_addr
pilot_still_state_addr: .word 0x00000000
stock_encoder:          .word 0x00481aa9
