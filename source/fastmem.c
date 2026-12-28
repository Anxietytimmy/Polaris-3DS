// memecpy/memmove/memset for A11
// normal ones yoink one word at a time, with one byte at a time if source/destination weren't aligned
// To no ones surprise, this was an issue with damn near everything this app does
// Instead this moves 32 bytes per ldm/stm
#if defined(__arm__) && !defined(__thumb__)

// Merge 8 words, a = 8 * (src & 3), b = 32 - a
#define SHIFT8(a, b) \
    "    pld   [r1, #96]\n" \
    "    mov   r3, lr, lsr #" #a "\n" \
    "    ldmia r1!, {r4-r11}\n" \
    "    subs  r2, r2, #32\n" \
    "    orr   r3, r3, r4, lsl #" #b "\n" \
    "    mov   r4, r4, lsr #" #a "\n" \
    "    orr   r4, r4, r5, lsl #" #b "\n" \
    "    mov   r5, r5, lsr #" #a "\n" \
    "    orr   r5, r5, r6, lsl #" #b "\n" \
    "    mov   r6, r6, lsr #" #a "\n" \
    "    orr   r6, r6, r7, lsl #" #b "\n" \
    "    mov   r7, r7, lsr #" #a "\n" \
    "    orr   r7, r7, r8, lsl #" #b "\n" \
    "    mov   r8, r8, lsr #" #a "\n" \
    "    orr   r8, r8, r9, lsl #" #b "\n" \
    "    mov   r9, r9, lsr #" #a "\n" \
    "    orr   r9, r9, r10, lsl #" #b "\n" \
    "    mov   r10, r10, lsr #" #a "\n" \
    "    orr   r10, r10, r11, lsl #" #b "\n" \
    "    mov   lr, r11\n" \
    "    stmia r0!, {r3-r10}\n"

// lr = last source word read, n >= 4 uncertain. k = src & 3
#define MISALIGNED(k, a, b) \
    "    subs  r2, r2, #32\n" \
    "    blo   3f\n" \
    "    push  {r5-r11}\n" \
    "2:\n" SHIFT8(a, b) \
    "    bhs   2b\n" \
    "    pop   {r5-r11}\n" \
    "3:  adds  r2, r2, #28\n" \
    "    blt   5f\n" \
    "4:  mov   r3, lr, lsr #" #a "\n" \
    "    ldr   lr, [r1], #4\n" \
    "    subs  r2, r2, #4\n" \
    "    orr   r3, r3, lr, lsl #" #b "\n" \
    "    str   r3, [r0], #4\n" \
    "    bge   4b\n" \
    "5:  sub   r1, r1, #(4 - " #k ")\n" \
    "    b     .Lcpy_bytes\n"

__asm__(
    "    .arm\n"
    "    .section .text.memmove, \"ax\", %progbits\n"
    "    .align 5\n"
    "    .global memmove\n"
    "    .type memmove, %function\n"
    "memmove:\n"
    // Forward is safe unless dst sits inside (src, src + n)
    "    sub   r3, r0, r1\n"
    "    cmp   r3, r2\n"
    "    bhs   memcpy\n"
    "    push  {r0, r4, lr}\n"
    "    add   r0, r0, r2\n"
    "    add   r1, r1, r2\n"
    "    tst   r3, #3\n"
    "    bne   4f\n"
    "0:  tst   r0, #3\n"
    "    beq   1f\n"
    "    subs  r2, r2, #1\n"
    "    ldrhsb r3, [r1, #-1]!\n"
    "    strhsb r3, [r0, #-1]!\n"
    "    bhi   0b\n"
    "    pop   {r0, r4, pc}\n"
    "1:  subs  r2, r2, #32\n"
    "    blo   3f\n"
    "    push  {r5-r10}\n"
    "2:  pld   [r1, #-128]\n"
    "    ldmdb r1!, {r3-r10}\n"
    "    subs  r2, r2, #32\n"
    "    stmdb r0!, {r3-r10}\n"
    "    bhs   2b\n"
    "    pop   {r5-r10}\n"
    "3:  adds  r2, r2, #28\n"
    "    blt   6f\n"
    "5:  ldr   r3, [r1, #-4]!\n"
    "    subs  r2, r2, #4\n"
    "    str   r3, [r0, #-4]!\n"
    "    bge   5b\n"
    "6:  add   r2, r2, #4\n"
    "4:  subs  r2, r2, #1\n"
    "    ldrhsb r3, [r1, #-1]!\n"
    "    strhsb r3, [r0, #-1]!\n"
    "    bhi   4b\n"
    "    pop   {r0, r4, pc}\n"
    "    .size memmove, .-memmove\n"

    "    .section .text.memcpy, \"ax\", %progbits\n"
    "    .align 5\n"
    "    .global memcpy\n"
    "    .type memcpy, %function\n"
    "memcpy:\n"
    "    pld   [r1]\n"
    "    push  {r0, r4, lr}\n"
    "    cmp   r2, #16\n"
    "    blo   .Lcpy_small\n"
    // Align dst
    "    ands  r3, r0, #3\n"
    "    beq   1f\n"
    "    rsb   r3, r3, #4\n"
    "    sub   r2, r2, r3\n"
    "0:  ldrb  ip, [r1], #1\n"
    "    subs  r3, r3, #1\n"
    "    strb  ip, [r0], #1\n"
    "    bne   0b\n"
    "1:  ands  r3, r1, #3\n"
    "    bne   .Lcpy_mis\n"
    "    subs  r2, r2, #32\n"
    "    blo   3f\n"
    "    push  {r5-r10}\n"
    "2:  pld   [r1, #96]\n"
    "    ldmia r1!, {r3-r10}\n"
    "    subs  r2, r2, #32\n"
    "    stmia r0!, {r3-r10}\n"
    "    bhs   2b\n"
    "    pop   {r5-r10}\n"
    "3:  add   r2, r2, #32\n"
    ".Lcpy_words:\n"
    "    subs  r2, r2, #4\n"
    "    blt   5f\n"
    "4:  ldr   r3, [r1], #4\n"
    "    subs  r2, r2, #4\n"
    "    str   r3, [r0], #4\n"
    "    bge   4b\n"
    "5:\n"
    // r2 = bytes left - 4
    ".Lcpy_bytes:\n"
    "    adds  r2, r2, #4\n"
    "    popeq {r0, r4, pc}\n"
    "6:  ldrb  r3, [r1], #1\n"
    "    subs  r2, r2, #1\n"
    "    strb  r3, [r0], #1\n"
    "    bne   6b\n"
    "    pop   {r0, r4, pc}\n"
    ".Lcpy_small:\n"
    "    orr   r3, r0, r1\n"
    "    tst   r3, #3\n"
    "    beq   .Lcpy_words\n"
    "    sub   r2, r2, #4\n"
    "    b     .Lcpy_bytes\n"
    ".Lcpy_mis:\n"
    "    bic   r1, r1, #3\n"
    "    ldr   lr, [r1], #4\n"
    "    cmp   r3, #2\n"
    "    beq   .Lcpy_mis2\n"
    "    bhi   .Lcpy_mis3\n"
    MISALIGNED(1, 8, 24)
    ".Lcpy_mis2:\n"
    MISALIGNED(2, 16, 16)
    ".Lcpy_mis3:\n"
    MISALIGNED(3, 24, 8)
    "    .size memcpy, .-memcpy\n"

    "    .section .text.memset, \"ax\", %progbits\n"
    "    .align 5\n"
    "    .global memset\n"
    "    .type memset, %function\n"
    "memset:\n"
    "    mov   r3, r0\n"
    "    cmp   r2, #8\n"
    "    blo   4f\n"
    "0:  tst   r3, #3\n"
    "    strneb r1, [r3], #1\n"
    "    subne r2, r2, #1\n"
    "    bne   0b\n"
    "    and   r1, r1, #255\n"
    "    orr   r1, r1, r1, lsl #8\n"
    "    orr   r1, r1, r1, lsl #16\n"
    "    subs  r2, r2, #32\n"
    "    blo   2f\n"
    "    push  {r4-r9}\n"
    "    mov   r4, r1\n"
    "    mov   r5, r1\n"
    "    mov   r6, r1\n"
    "    mov   r7, r1\n"
    "    mov   r8, r1\n"
    "    mov   r9, r1\n"
    "    mov   ip, r1\n"
    "1:  subs  r2, r2, #32\n"
    "    stmia r3!, {r1, r4-r9, ip}\n"
    "    bhs   1b\n"
    "    pop   {r4-r9}\n"
    "2:  adds  r2, r2, #28\n"
    "    blt   3f\n"
    "5:  subs  r2, r2, #4\n"
    "    str   r1, [r3], #4\n"
    "    bge   5b\n"
    "3:  add   r2, r2, #4\n"
    "4:  subs  r2, r2, #1\n"
    "    strhsb r1, [r3], #1\n"
    "    bhi   4b\n"
    "    bx    lr\n"
    "    .size memset, .-memset\n"
    "    .text\n");
#endif
