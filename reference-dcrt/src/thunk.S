/* SPDX-License-Identifier: GPL-3.0-or-later
 * Common entry for unimplemented imports. Each per-import thunk loads its
 * import index into r12 and jumps here. We save r0-r3 so the dispatcher can
 * log the first four arguments, call it, and return its r0 to the game.
 */
    .syntax unified
    .arm
    .text
    .global dc_import_trampoline
    .type dc_import_trampoline, %function
dc_import_trampoline:
    push    {r0-r3}
    push    {r4, lr}
    mov     r0, r12
    add     r1, sp, #8
    bl      dc_import_dispatch
    pop     {r4, lr}
    add     sp, sp, #16
    bx      lr
    .size dc_import_trampoline, .-dc_import_trampoline

/* Tracing entry for bound imports (DCRT_TRACE_HLE). Saves the integer and
 * VFP argument registers, logs the call, then tail-jumps to the real
 * implementation with the game's lr and stack untouched, so stack-passed
 * and floating-point arguments still arrive. regs[] seen by the dispatcher:
 * r0 r1 r2 r3 r12 lr. */
    .global dc_trace_trampoline
    .type dc_trace_trampoline, %function
dc_trace_trampoline:
    push    {r0-r3, r12, lr}
    vpush   {d0-d7}
    mov     r0, r12
    add     r1, sp, #64
    bl      dc_trace_dispatch
    mov     r12, r0
    vpop    {d0-d7}
    pop     {r0-r3}
    add     sp, sp, #4
    pop     {lr}
    bx      r12
    .size dc_trace_trampoline, .-dc_trace_trampoline
    .section .note.GNU-stack,"",%progbits

/* Entry hook for the title menu's Store row handler (guest 0x812f839c in
 * PCSE00019, see guest_patch.c). Logs or acts through dc_store_row_hit(regs),
 * regs = r0-r3 r12 lr, then replays the 8 bytes the patch replaced (Thumb
 * push.w {r4-r10,lr}; adds r7,r0,#0; mov r8,r1, the same in every release)
 * and continues after them in Thumb state (dc_store_row_cont). */
    .text
    .arm
    .global dc_store_row_tramp
    .type dc_store_row_tramp, %function
dc_store_row_tramp:
    push    {r0-r3, r12, lr}
    mov     r0, sp
    bl      dc_store_row_hit
    pop     {r0-r3, r12, lr}
    push    {r4-r10, lr}
    adds    r7, r0, #0
    mov     r8, r1
    ldr     r12, =dc_store_row_cont
    ldr     r12, [r12]
    bx      r12
    .ltorg
    .size dc_store_row_tramp, .-dc_store_row_tramp

/* Title menu Download Save Data row handler (shown as Import Save): the
 * menu's call to it is redirected here through a stub (guest_patch.c).
 * Notes the row, then runs the game's handler unchanged, returning
 * straight to the menu code (lr untouched). */
    .text
    .arm
    .global dc_download_row_tramp
    .type dc_download_row_tramp, %function
dc_download_row_tramp:
    push    {r0-r3, r12, lr}
    mov     r0, #2
    bl      dc_menu_row_hit
    pop     {r0-r3, r12, lr}
    ldr     r12, =dc_download_fn_cont
    ldr     r12, [r12]
    bx      r12
    .ltorg
    .size dc_download_row_tramp, .-dc_download_row_tramp

/* The Store row handler reached through the menu's redirected call (when
 * its entry can't be hooked, guest_patch.c): same as dc_store_row_tramp,
 * then runs the game's handler unchanged (dc_store_fn_cont). */
    .text
    .arm
    .global dc_store_bl_tramp
    .type dc_store_bl_tramp, %function
dc_store_bl_tramp:
    push    {r0-r3, r12, lr}
    mov     r0, sp
    bl      dc_store_row_hit
    pop     {r0-r3, r12, lr}
    ldr     r12, =dc_store_fn_cont
    ldr     r12, [r12]
    bx      r12
    .ltorg
    .size dc_store_bl_tramp, .-dc_store_bl_tramp
    .section .note.GNU-stack,"",%progbits
