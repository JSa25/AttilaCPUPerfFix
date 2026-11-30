// Small memory copies. The game copies memory about 48,000 times a frame through one C library routine, and 86 % of
// those copies are of 64 bytes or less: for them the routine's overlap test, its size and alignment branches and its
// 4-byte and 1-byte loops cost more than the copying. Copies of up to 64 bytes are now done at once with SSE2 loads and
// stores; larger ones go on into the game's routine.
//
// In the game: the routine is the Visual C++ library's memcpy (cdecl: destination, source, bytes; returns the
// destination), which is a memmove: it copies overlapping blocks correctly in both directions. It keeps EBX, EBP, ESI
// and EDI, changes EAX, ECX, EDX and the flags on every path and XMM0-7 on its paths for larger blocks, and returns with
// the direction flag clear as it got it. 933 calls go to it; nothing else in the .text jumps to it, points at it or
// enters it past its start, and none of those calls reads ECX, EDX, an XMM register or a flag after it before writing
// it, as far as their code can be followed (both builds: build/copy/callers.py). The D3D code's motion pass tells the
// game's record copy by its call to this address, so the routine stays where it is and gets a detour over its first
// three instructions (push edi; push esi; mov esi,[esp+10h]: 6 bytes, none with a relative operand).
//@ memcpy 0x1A27CA0 0x580   the whole routine and its 12 bytes of padding (the second copy of this code, memmove at +0x1A28C90, has none)
#include "base.h"
#include "copy.sites.h"

void *g_copy_game;   // the three replaced instructions and a jump on into the game's routine: for copies of more than 64 bytes

// Every byte of the source is in a register before the first byte of the destination is written, so overlapping blocks
// come out as from the game's routine. No byte outside the two blocks is read or written. Aligned to 64: its three
// cache lines hold the same instructions in every build (with 16, one layout made the 8..16-byte path a cycle slower).
__attribute__((naked, aligned(64))) static void small_copy(void) {
    __asm__("movl 12(%esp), %ecx\n cmpl $64, %ecx\n ja 9f\n"
            "movl 8(%esp), %edx\n movl 4(%esp), %eax\n"   // the source; the destination, which is also what is returned
            "cmpl $16, %ecx\n jbe 2f\n"
            "cmpl $32, %ecx\n jbe 1f\n"
            // 33..64 bytes (two of three copies in the game are 17..64): the first 32 and the last 32
            "movups (%edx), %xmm0\n movups 16(%edx), %xmm1\n movups -32(%edx,%ecx), %xmm2\n movups -16(%edx,%ecx), %xmm3\n"
            "movups %xmm0, (%eax)\n movups %xmm1, 16(%eax)\n movups %xmm2, -32(%eax,%ecx)\n movups %xmm3, -16(%eax,%ecx)\n ret\n"
            // 17..32: the first 16 and the last 16
            "1: movups (%edx), %xmm0\n movups -16(%edx,%ecx), %xmm1\n movups %xmm0, (%eax)\n movups %xmm1, -16(%eax,%ecx)\n ret\n"
            "2: cmpl $8, %ecx\n jb 3f\n"                  // 8..16: the first 8 and the last 8
            "movq (%edx), %xmm0\n movq -8(%edx,%ecx), %xmm1\n movq %xmm0, (%eax)\n movq %xmm1, -8(%eax,%ecx)\n ret\n"
            "3: cmpl $4, %ecx\n jb 4f\n"                  // 4..7: the first 4 and the last 4
            "movd (%edx), %xmm0\n movd -4(%edx,%ecx), %xmm1\n movd %xmm0, (%eax)\n movd %xmm1, -4(%eax,%ecx)\n ret\n"
            "4: testl %ecx, %ecx\n jz 5f\n"               // 1..3: the first, the middle (at n / 2) and the last byte
            "pushl %ebx\n movb (%edx), %bl\n movb -1(%edx,%ecx), %bh\n shrl $1, %ecx\n movb (%edx,%ecx), %dl\n"
            "movb %dl, (%eax,%ecx)\n movl 16(%esp), %ecx\n movb %bl, (%eax)\n movb %bh, -1(%eax,%ecx)\n popl %ebx\n"
            "5: ret\n"
            "9: jmp *_g_copy_game\n");
}

int copy_install(void) {
    uint8_t *f = site(&S_memcpy), *t;
    if (!f) return 0;
    if (!(t = stub(f, 6 + 5))) return say("memcpy fast path: no memory for its detour - not installed"), 0;
    int32_t on = (int32_t)(f + 6 - (t + 6 + 5));
    t[6] = 0xE9;
    memcpy(t + 7, &on, 4);
    g_copy_game = t;   // before the jump is written: a copy of more than 64 bytes needs it from then on
    jump(f, small_copy, 6);
    say("memcpy fast path installed (copies of 64 bytes or less)");
    return 1;
}
