// Faster loading and menus with mods: for every file the game reads, it first looks for a loose copy in each of its
// search folders (the game's, the user's, every mod's), and nearly always the answer is "not there", because a whole
// folder is not there. Such a missing name is remembered, and a question about it or about anything below it gets the
// answer without asking Windows. The 32-bit fix's design (rewrite/enginefix32/src/attrcache.c; measured there in the
// game: 88.6 % of 474,460 checks answered, about 1.5 s a load, menus open in 19 ms, not 31).
//
// In the game (Feral's Linux build) and the loader (attila64.exe 1.3.37, read from its exe; notes/attrcache.md):
// - VFS_IMPL::latest_entry runs CA::open_file and CA::FileInf::stat on each search folder + name: the game's imports
//   open and __xstat. The loader's own for those two call its C library's _open and _stat64 with the Windows path
//   (its imports from api-ms-win-crt-stdio / -filesystem); these two imports are what is hooked here, both or none.
// - After a failed call the loader reads errno (its _errno import). For a missing file both give -1 with ENOENT and
//   Windows' last error, file not found for the name itself, path not found below it: the cache gives the same three.
//   Only paths that are plain ASCII are looked at (a narrow path with other bytes is the code page's to read).
//
// Never stale (the 32-bit rule): the folder a missing name would be in, and every folder above it up to the drive, is
// watched for names created, deleted or renamed (ReadDirectoryChangesW into one completion port) before Windows is
// asked once more that the name is missing; every question first looks whether a report is waiting, and one report
// forgets everything. Windows puts the report in the port inside the call that makes the change, whichever thread or
// program makes it (measured on Windows 11 for the 32-bit fix: rewrite/enginefix32/notes/attrcache.md).
#include "parts.h"

enum { MAXLEN = 247, NAMES = 16384, WATCHES = 256, ENOENT_ = 2 };   // longer paths Windows refuses itself, without looking
struct name { DWORD hash, len; wchar_t *text; };       // a path as plain() gives it, without a backslash at its end
struct watch { struct name dir; HANDLE h; OVERLAPPED io; DWORD none; };
static struct name *g_missing;   // NAMES slots by hash: names that are not there, in a folder that is; allocated at first use
static struct watch *g_watch;    // the folders Windows reports changes in
static unsigned g_names, g_watches;
static HANDLE g_port;            // where the reports arrive
static SRWLOCK g_lock = SRWLOCK_INIT;
static uint8_t g_drive[26];      // 1: a drive whose folders are watched; 2: a network drive, never cached (its reports come late)
static int g_deaf;               // a new, empty port does not answer "no report": this system cannot be asked, nothing is remembered

// what the loader's two imports pointed at before (its C library, or another hook), and that library's errno
typedef int(__cdecl *stat_fn)(const char *, void *);
typedef int(__cdecl *open_fn)(const char *, int, int);
static stat_fn crt_stat;
static open_fn crt_open;
static int *(__cdecl *crt_errno)(void);

// "x:\dir\nul", "con.txt", "COM1": the device, in any folder, and never a missing file
static int device(const wchar_t *c, unsigned n) {
    unsigned b = 0;
    while (b < n && c[b] != L'.' && c[b] != L' ') b++;
    if (b == 3) return !wcsncmp(c, L"con", 3) || !wcsncmp(c, L"prn", 3) || !wcsncmp(c, L"aux", 3) || !wcsncmp(c, L"nul", 3);
    if (b == 4) return (!wcsncmp(c, L"com", 3) || !wcsncmp(c, L"lpt", 3)) && c[3] >= L'0' && c[3] <= L'9';
    return (b == 6 && !wcsncmp(c, L"conin$", 6)) || (b == 7 && !wcsncmp(c, L"conout$", 7));
}

// The path in the one form the cache knows, "x:\dir\name" in lower case, and its length; a / is read as Windows reads
// it, a \. 0: any other form, and Windows is asked: doubled separators, wildcards, streams, names that end in a dot or a
// space ("." and ".." too), devices, bytes outside printable ASCII, and paths too long for Windows.
static unsigned plain(const char *p, wchar_t *q) {
    static const uint32_t odd[4] = {0xFFFFFFFF, 0xD4000404, 0, 0x90000000};   // below space and " * : < > ? | DEL
    if (!p || (unsigned)((p[0] | 0x20) - 'a') > 25 || p[1] != ':' || (p[2] != '\\' && p[2] != '/')) return 0;
    for (unsigned n = 0, from = 3;; n++) {
        unsigned c = (uint8_t)p[n];
        if (c == '/') c = '\\';
        if (!c || (c == '\\' && n > 2)) {   // the name [from, n) ends here; no name: only as the one separator at the end
            if (n == from ? c || n == 3 : q[n - 1] == L'.' || q[n - 1] == L' ' || device(q + from, n - from)) return 0;
            if (!c) return q[n] = 0, n;
            from = n + 1;
        }
        if (n >= MAXLEN || c >= 128 || (odd[c >> 5] >> (c & 31) & 1 && n != 1)) return 0;
        q[n] = (wchar_t)(c - 'A' < 26 ? c | 0x20 : c);
    }
}

// Is a report waiting? Asked of the port itself, so the report stays there for every thread until all is forgotten.
static int changed(void) { return g_port && WaitForSingleObject(g_port, 0) != WAIT_TIMEOUT; }

// Everything, the watches too: a watch stays with its folder when that is moved, not with the path. Lock held exclusively.
static void forget(void) {
    for (unsigned i = 0; i < NAMES && g_names; i++)
        if (g_missing[i].text) HeapFree(GetProcessHeap(), 0, g_missing[i].text), g_missing[i].text = NULL, g_names--;
    while (g_watches) CloseHandle(g_watch[--g_watches].h), HeapFree(GetProcessHeap(), 0, g_watch[g_watches].dir.text);
    if (g_port) CloseHandle(g_port);   // with the reports in it
    g_port = NULL;
}

static int missing(DWORD hash, const wchar_t *q, unsigned len) {
    for (unsigned i = hash & (NAMES - 1); g_missing[i].text; i = (i + 1) & (NAMES - 1))
        if (g_missing[i].hash == hash && g_missing[i].len == len && !memcmp(g_missing[i].text, q, len * sizeof *q)) return 1;
    return 0;
}

// Windows' error for q, when the cache knows it: a missing name itself is "file not found", anything below one "path
// not found". 0: not known.
static DWORD known(const wchar_t *q, unsigned n) {
    DWORD hash = 0x811C9DC5u, err = 0;
    unsigned len = q[n - 1] == L'\\' ? n - 1 : n;
    AcquireSRWLockShared(&g_lock);
    if (g_names && changed()) {
        ReleaseSRWLockShared(&g_lock);
        AcquireSRWLockExclusive(&g_lock);
        if (changed()) forget();
        ReleaseSRWLockExclusive(&g_lock);
        return 0;
    }
    for (unsigned i = 0; g_names && i < len && !err; i++) {
        if (q[i] == L'\\' && i > 2 && missing(hash, q, i)) err = ERROR_PATH_NOT_FOUND;
        hash = (hash ^ q[i]) * 0x01000193u;
    }
    if (g_names && !err && len == n && missing(hash, q, n)) err = ERROR_FILE_NOT_FOUND;
    ReleaseSRWLockShared(&g_lock);
    return err;
}

static wchar_t *part(const wchar_t *q, unsigned len, wchar_t *p) {   // q's first len characters; the drive alone as "x:\"
    memcpy(p, q, len * sizeof *q);
    if (len == 2) p[len++] = L'\\';
    p[len] = 0;
    return p;
}

// Windows reports changes in the folder q[0..len) from now on. 0: it cannot be watched. Lock held exclusively.
static int watched(const wchar_t *q, unsigned len) {
    wchar_t p[MAXLEN + 2];
    struct watch *w = &g_watch[g_watches];
    for (unsigned i = 0; i < g_watches; i++)
        if (g_watch[i].dir.len == len && !memcmp(g_watch[i].dir.text, q, len * sizeof *q)) return 1;
    if (g_watches == WATCHES) return 0;
    w->h = CreateFileW(part(q, len, p), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    if (w->h == INVALID_HANDLE_VALUE) return 0;
    memset(&w->io, 0, sizeof w->io);
    w->dir = (struct name){0, len, HeapAlloc(GetProcessHeap(), 0, len * sizeof *q)};
    if (w->dir.text && CreateIoCompletionPort(w->h, g_port, 0, 0) &&
        ReadDirectoryChangesW(w->h, &w->none, 0, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME, NULL, &w->io, NULL)) {
        memcpy(w->dir.text, q, len * sizeof *q);
        g_watches++;
        return 1;
    }
    CloseHandle(w->h);
    if (w->dir.text) HeapFree(GetProcessHeap(), 0, w->dir.text);
    return 0;
}

// Windows has just said "not found" (err) for q. The first name on the path that is missing is remembered, once the
// folder it would be in and every folder above are watched and Windows has said, after that, that it is still missing.
static void learn(const wchar_t *q, unsigned n, DWORD err) {
    unsigned sep[MAXLEN / 2 + 1], seps = 0, k, drive = q[0] - L'a';
    wchar_t p[MAXLEN + 2];
    if (q[n - 1] == L'\\' || (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) || g_drive[drive] == 2 || g_deaf) return;
    for (unsigned i = 2; i < n; i++)
        if (q[i] == L'\\') sep[seps++] = i;
    // the deepest folder that is there, q[0..sep[k]): found without the lock; what counts is the question under the watches
    for (k = seps - 1; k; k--) {
        DWORD a = GetFileAttributesW(part(q, sep[k], p));
        if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) return;   // a file in the middle of the path
        if (a != INVALID_FILE_ATTRIBUTES) break;
    }
    unsigned m = k + 1 < seps ? sep[k + 1] : n;   // the missing name ends here
    if (err != (m == n ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND)) return;   // not the answer the cache would give
    DWORD hash = 0x811C9DC5u;
    for (unsigned i = 0; i < m; i++) hash = (hash ^ q[i]) * 0x01000193u;
    AcquireSRWLockExclusive(&g_lock);
    if (changed()) forget();
    if (!g_missing && (g_missing = VirtualAlloc(NULL, NAMES * sizeof *g_missing + WATCHES * sizeof *g_watch, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)))
        g_watch = (struct watch *)(g_missing + NAMES);
    if (!g_drive[drive]) g_drive[drive] = GetDriveTypeW(part(q, 2, p)) == DRIVE_REMOTE ? 2 : 1;
    if (!g_port && (g_port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0))) g_deaf = WaitForSingleObject(g_port, 0) != WAIT_TIMEOUT;
    int ok = g_port && !g_deaf && g_missing && g_drive[drive] == 1 && g_names < NAMES / 2 && !missing(hash, q, m);
    for (unsigned j = 0; ok && j <= k; j++) ok = watched(q, sep[j]);   // from the drive down: each is opened under the watch on its parent
    wchar_t *text = ok ? HeapAlloc(GetProcessHeap(), 0, m * sizeof *q) : NULL;
    if (text && GetFileAttributesW(part(q, m, p)) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND && !changed()) {
        unsigned i = hash & (NAMES - 1);
        while (g_missing[i].text) i = (i + 1) & (NAMES - 1);
        memcpy(text, q, m * sizeof *q);
        g_missing[i] = (struct name){hash, m, text};
        g_names++;
    } else if (text)
        HeapFree(GetProcessHeap(), 0, text);
    ReleaseSRWLockExclusive(&g_lock);
}

// -1 with ENOENT and Windows' last error when q is known to be missing; else the C library's answer, and a missing
// name learnt from it
static int answered(const wchar_t *q, unsigned n) {
    DWORD err = n ? known(q, n) : 0;
    if (!err) return 0;
    *crt_errno() = ENOENT_;
    SetLastError(err);
    return 1;
}
static void after(int r, const wchar_t *q, unsigned n) {
    if (r != -1 || !n || *crt_errno() != ENOENT_) return;
    int e = *crt_errno();
    DWORD err = GetLastError();
    learn(q, n, err);
    *crt_errno() = e, SetLastError(err);
}
static int __cdecl my_stat(const char *path, void *out) {
    wchar_t q[MAXLEN + 2];
    unsigned n = plain(path, q);
    if (answered(q, n)) return -1;
    int r = crt_stat(path, out);
    after(r, q, n);
    return r;
}
// the C library's open flags with which a missing file is the same failure as for the check: read only, no create
enum { O_ANY_READ = 0x8000 | 0x4000 | 0x80 | 0x20 | 0x10 };   // _O_BINARY, _O_TEXT, _O_NOINHERIT, _O_SEQUENTIAL, _O_RANDOM
static int __cdecl my_open(const char *path, int flags, int mode) {
    wchar_t q[MAXLEN + 2];
    unsigned n = flags & ~O_ANY_READ ? 0 : plain(path, q);
    if (answered(q, n)) return -1;
    int r = crt_open(path, flags, mode);
    after(r, q, n);
    return r;
}

int attrcache_install(void) {
    HMODULE exe = GetModuleHandleW(NULL), crt = GetModuleHandleW(L"ucrtbase.dll");
    if (!crt || !(crt_errno = (void *)GetProcAddress(crt, "_errno"))) return say("missing-file cache: no C library errno (ucrtbase.dll) - not installed"), 0;
    void *s = import_hook(exe, "_stat64", (void *)my_stat), *o = s ? import_hook(exe, "_open", (void *)my_open) : NULL;
    if (!o) {   // both or none
        if (s) import_hook(exe, "_stat64", s);
        return say("missing-file cache: attila64.exe does not import %s - not installed", s ? "_open" : "_stat64"), 0;
    }
    crt_stat = (stat_fn)s, crt_open = (open_fn)o;
    say("missing-file cache installed: missing loose-file folders are remembered (cleared when a watched folder changes)");
    return 1;
}
