// The game's strlen and memcmp: under Sol's loader each is a loop over one byte at a time (attila64.exe 1.3.33: its shims
// call such loops at RVA 0x65C00 / 0x65C50, tools/heap_loader.py); here they are Windows' own (ntdll's), which take 8 or
// 16 bytes a step. strlen gives the same number; memcmp the same sign, which is all the game's 110 calls look at (every
// result goes to a test of zero or of the sign, or is returned to callers that do: notes/strings.md).
// In the game: each is reached through its PLT entry only (jmp [rip+slot]; no other reference to either slot). The file
// has the entry's own push (entry + 6) in the slot; the loader fills it before plugins load. The slot is read from the
// verified entry's operand.
//@ strlen_plt 0x4096F0 0x6   jmp [rip+slot]: the game's one way to its strlen
//@ memcmp_plt 0x408EA0 0x6   jmp [rip+slot]: the game's one way to its memcmp
#include "parts.h"
#include "strings.sites.h"

GAME_CALL static size_t game_strlen(const char *s) { return strlen(s); }
GAME_CALL static int game_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }

int strings_install(void) {
    uint8_t *e[2] = {site(&S_strlen_plt), site(&S_memcmp_plt)};
    void *to[2] = {(void *)game_strlen, (void *)game_memcmp}, **slot[2];
    for (int i = 0; i < 2; i++) {
        int32_t d;
        if (!e[i]) return 0;
        memcpy(&d, e[i] + 2, 4);
        slot[i] = (void **)(e[i] + 6 + d);
        if (!*slot[i] || *slot[i] == e[i] + 6) return say("string functions: the loader has not filled the game's slots - not replaced"), 0;
    }
    for (int i = 0; i < 2; i++) poke(slot[i], &to[i], sizeof to[i]);
    say("string functions: the game's strlen and memcmp go to Windows' own");
    return 1;
}
