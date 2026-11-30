// What mimalloc 3.5.3 still asks of a C runtime once the plugin is linked without one (--gc-sections leaves only
// these: notes/heap.md). The plugin's own C functions come from ntdll.dll (src/ntdll_crt.def). In the tests the C
// runtime has its own, so this file is the plugin's only.
#include <windows.h>

__attribute__((noreturn)) void abort(void) {   // mimalloc's fatal error: the process ends, as the C runtime's would
    TerminateProcess(GetCurrentProcess(), 3);
    for (;;) {}
}
int atexit(void (*f)(void)) { (void)f; return 0; }       // mimalloc's statistics at exit: never asked for here
char *getenv(const char *name) { (void)name; return NULL; }   // no MIMALLOC_* options from the environment
static int *my_errno(void) { static int e; return &e; }   // mimalloc sets ENOMEM on a failed allocation
int *(*__imp__errno)(void) = my_errno;
static void *no_iob(unsigned i) { (void)i; return NULL; }   // mimalloc's message output: none
void *(*__imp___acrt_iob_func)(unsigned) = no_iob;
static wchar_t *no_wenv(const wchar_t *n) { (void)n; return NULL; }
wchar_t *(*__imp__wgetenv)(const wchar_t *) = no_wenv;
