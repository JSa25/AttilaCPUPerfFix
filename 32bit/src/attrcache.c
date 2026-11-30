// Faster loading and menus with mods: before it uses a file from the packs, the game asks whether a loose copy is in
// its data folder, in every mod's folder and in the user folder, hundreds of thousands of times a load. Nearly always
// the answer is "not there", because a whole folder is not there. Such a missing name is remembered, and a question
// about it or about anything below it gets Windows' answer without asking Windows (measured in the game with the fix
// this one replaces: 88.6 % of 474,460 checks and 85,871 of 86,329 opens, about 1.5 s a load; menus open in 19 ms, not 31).
//
// In the game (both builds, read from the code; notes/attrcache.md has the whole list):
//@ exists_wide  0x0EC960 0x1A   cdecl (wide path): GetFileAttributesW(path) != -1, else its GetLastError
//@ exists_utf8  0x0EC8D0 0x81   the same for a UTF-8 path; these two are the game's only GetFileAttributesW calls
// and its opens that fail on a missing file as the check does (OPEN_EXISTING, no template), which is all it has for
// reading: the file reader's (GENERIC_READ; flags 0x08000001, 0x68000001: fileio.c names that code), the pack mapping's
// (0x08000000), two plain ones (0x80) and its C library's stat (FILE_READ_ATTRIBUTES, FILE_FLAG_BACKUP_SEMANTICS).
//
// Never stale: the folder a missing name would be in, and every folder above it up to the drive, is watched for names
// created, deleted or renamed (ReadDirectoryChangesW into one completion port) before Windows is asked once more that
// the name is missing; every question first looks whether a report is waiting, and one report forgets everything.
// Windows puts the report in the port inside the call that makes the change, whichever thread or program makes it
// (measured on Windows 11; a wait on a FindFirstChangeNotification handle instead is only signalled when the thread
// that set the watch up next runs: up to 119 ms after the change with all cores busy).
#include "base.h"

enum { MAXLEN = 247, NAMES = 16384, WATCHES = 256 };   // longer paths Windows refuses itself, without looking
struct name { DWORD hash, len; wchar_t *text; };       // a path as plain() gives it, without a backslash at its end
struct watch { struct name dir; HANDLE h; OVERLAPPED io; DWORD none; };
static struct name *g_missing;   // NAMES slots by hash: names that are not there, in a folder that is; allocated at first use
static struct watch *g_watch;    // the folders Windows reports changes in
static unsigned g_names, g_watches;
static HANDLE g_port;            // where the reports arrive
static SRWLOCK g_lock = SRWLOCK_INIT;
static uint8_t g_drive[26];      // 1: a drive whose folders are watched; 2: a network drive, never cached (its reports come late)
static int g_deaf;               // a new, empty port does not answer "no report": this system cannot be asked, nothing is remembered

// What the game's two imports pointed at before: Windows, or another hook (fileio.c's CreateFileW, installed first).
static DWORD(WINAPI *win_attributes)(LPCWSTR) = GetFileAttributesW;
static HANDLE(WINAPI *win_open)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE) = CreateFileW;

// "x:\dir\nul", "con.txt", "COM1": the device, in any folder, and never a missing file
static int device(const wchar_t *c, unsigned n) {
    unsigned b = 0;
    while (b < n && c[b] != L'.' && c[b] != L' ') b++;
    if (b == 3) return !wcsncmp(c, L"con", 3) || !wcsncmp(c, L"prn", 3) || !wcsncmp(c, L"aux", 3) || !wcsncmp(c, L"nul", 3);
    if (b == 4) return (!wcsncmp(c, L"com", 3) || !wcsncmp(c, L"lpt", 3)) && ((c[3] >= L'0' && c[3] <= L'9') || c[3] == 0xB9 || c[3] == 0xB2 || c[3] == 0xB3);
    return (b == 6 && !wcsncmp(c, L"conin$", 6)) || (b == 7 && !wcsncmp(c, L"conout$", 7));
}

// The path in the one form the cache knows, "x:\dir\name" in lower case, and its length. 0: any other form, and Windows
// is asked. Out are the forms Windows reads as something else than the letters say: / and doubled backslashes, wildcards,
// streams, names that end in a dot or a space ("." and ".." too), devices, and paths too long for it.
static unsigned plain(const wchar_t *p, wchar_t *q) {
    static const uint32_t odd[4] = {0xFFFFFFFF, 0xD4008404, 0, 0x10000000};   // below space and " * / : < > ? |
    if (!p || (unsigned)((p[0] | 0x20) - L'a') > 25 || p[1] != L':' || p[2] != L'\\') return 0;
    for (unsigned n = 0, from = 3;; n++) {
        wchar_t c = p[n];
        if (!c || (c == L'\\' && n > 2)) {   // the name [from, n) ends here; no name: only as the one backslash at the end
            if (n == from ? c || n == 3 : q[n - 1] == L'.' || q[n - 1] == L' ' || device(q + from, n - from)) return 0;
            if (!c) return q[n] = 0, n;
            from = n + 1;
        }
        if (n >= MAXLEN || (c < 128 && odd[c >> 5] >> (c & 31) & 1 && n != 1)) return 0;
        q[n] = (unsigned)(c - L'A') < 26 ? c | 0x20 : c;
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

// The error Windows gives for q, when the cache knows it: a missing name itself is "file not found", anything below one
// "path not found". 0: not known.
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
        DWORD a = win_attributes(part(q, sep[k], p));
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
    if (text && win_attributes(part(q, m, p)) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND && !changed()) {
        unsigned i = hash & (NAMES - 1);
        while (g_missing[i].text) i = (i + 1) & (NAMES - 1);
        memcpy(text, q, m * sizeof *q);
        g_missing[i] = (struct name){hash, m, text};
        g_names++;
    } else if (text)
        HeapFree(GetProcessHeap(), 0, text);
    ReleaseSRWLockExclusive(&g_lock);
}

static DWORD WINAPI my_GetFileAttributesW(LPCWSTR path) {
    wchar_t q[MAXLEN + 2];
    DWORD err = GetLastError(), found;
    unsigned n = plain(path, q);
    if (n && (found = known(q, n))) return SetLastError(found), INVALID_FILE_ATTRIBUTES;
    SetLastError(err);   // Windows leaves it as it was when the file is there
    DWORD a = win_attributes(path);
    if (n && a == INVALID_FILE_ATTRIBUTES) err = GetLastError(), learn(q, n, err), SetLastError(err);
    return a;
}

// the flag bits of the game's own opens for reading (see the top): with these, and no others, a missing file is the
// same failure as for the check
enum { PROBE = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED | FILE_FLAG_BACKUP_SEMANTICS };

static HANDLE WINAPI my_CreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD how, DWORD flags, HANDLE tmpl) {
    wchar_t q[MAXLEN + 2];
    DWORD err = GetLastError(), found;
    unsigned n = how == OPEN_EXISTING && (access == GENERIC_READ || access == FILE_READ_ATTRIBUTES) && !tmpl && !(flags & ~(DWORD)PROBE) ? plain(path, q) : 0;
    if (n && (found = known(q, n))) return SetLastError(found), INVALID_HANDLE_VALUE;
    SetLastError(err);
    HANDLE h = win_open(path, access, share, sa, how, flags, tmpl);
    if (n && h == INVALID_HANDLE_VALUE) err = GetLastError(), learn(q, n, err), SetLastError(err);
    return h;
}

int attrcache_install(void) {
    void *check = import_hook("GetFileAttributesW", my_GetFileAttributesW), *open_ = check ? import_hook("CreateFileW", my_CreateFileW) : NULL;
    if (!open_) {   // both or none
        if (check) import_hook("GetFileAttributesW", check);
        return say("attribute cache: import %s not found - not installed", check ? "CreateFileW" : "GetFileAttributesW"), 0;
    }
    win_attributes = check, win_open = open_;
    say("attribute cache installed: missing loose-file folders are remembered (cleared when a watched folder changes)");
    return 1;
}
