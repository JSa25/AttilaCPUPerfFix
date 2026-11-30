// Faster campaign loading: the unpacked save is read through a 64 KB read-ahead buffer. A load asks Windows for the save
// a few bytes at a time (about 435,000 ReadFile and 735,000 SetFilePointer calls, measured); nearly all of them are now
// answered from the buffer, with the bytes, counts, positions and error codes Windows would have given.
//
// In the game (both builds, read from the code; notes/fileio.md has the whole list):
//  - its file reader opens with one argument set that nothing else in the game uses, and every file it reads from the
//    user folder (the save, the save unpacked into temp\) is opened this way:
//@ file_open    0x0F27D0 0x2B   cdecl (wide path, char unbuffered): CreateFileW(path, GENERIC_READ, 3, 0, OPEN_EXISTING, unbuffered ? 0x68000001 : 0x08000001, 0)
//@ file_open8   0x0F27A0 0x2A   the same for a UTF-8 path, through the game's converting CreateFile
//  - what it then does with the handle (the reader's own 1 MB buffer switches itself off at the first seek outside it):
//@ file_read    0x0D7AB10 0x165 thiscall (to, size, count): ReadFile(h, to, size * count, &got, NULL)
//@ file_read32  0x0D7AD00 0x72  thiscall (): ReadFile(h, &value, 4, &got, NULL)
//@ file_seek    0x102C00 0x3F   thiscall (to): SetFilePointer(h, to, NULL, to < 0 ? FILE_END : FILE_BEGIN)
//@ file_tell    0x1041D0 0x30   thiscall (): SetFilePointer(h, 0, NULL, FILE_CURRENT)
//@ file_close   0x0E4D10 0x40   fastcall (file): CloseHandle(h)
//  - the game writes user-folder files through its C library (CreateFileW with CREATE_ALWAYS, WriteFile, SetEndOfFile),
//    and the reader opens with write sharing: a write to, a cut of or a re-creation of a file empties that file's buffers.
// Seven imports of the game are hooked, all or none; kernel32 itself is untouched, other DLLs are not affected. The
// game's three DuplicateHandle calls take an event, a thread and a pipe (never a file): not hooked.
#include "base.h"

enum { FILES = 16, BUF = 64 << 10 };
struct file {
    SRWLOCK lock;          // one call at a time for a handle
    LONGLONG pos, start;   // the file position the game sees; the file offset of buf[0]
    DWORD len;             // valid bytes in buf
    uint8_t *buf;          // BUF bytes, allocated at the slot's first use and kept
    DWORD id[3];           // which file it is: a write through any other handle to it empties the buffer
};
static struct files { HANDLE volatile h[FILES]; struct file f[FILES]; } *g;   // allocated when the fix goes in
static volatile LONG g_open;       // handles being buffered; 0: every hook passes straight on
static wchar_t g_user[MAX_PATH];   // the game's user folder, with the backslash
static size_t g_user_len;

// What the game's imports pointed at before: Windows, or another hook. Windows' own until the hooks are in, so a call
// that comes through a hook while they go in finds its way.
static struct {
    HANDLE(WINAPI *CreateFileW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
    BOOL(WINAPI *ReadFile)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
    DWORD(WINAPI *SetFilePointer)(HANDLE, LONG, PLONG, DWORD);
    BOOL(WINAPI *SetFilePointerEx)(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD);
    BOOL(WINAPI *CloseHandle)(HANDLE);
    BOOL(WINAPI *WriteFile)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
    BOOL(WINAPI *SetEndOfFile)(HANDLE);
} win = {CreateFileW, ReadFile, SetFilePointer, SetFilePointerEx, CloseHandle, WriteFile, SetEndOfFile};

// The buffered file behind h, locked; NULL when h is not one (nearly every call: one read of g_open).
static struct file *held(HANDLE h) {
    if (!g_open || !h) return NULL;
    for (int i = 0; i < FILES; i++)
        if (g->h[i] == h) {
            AcquireSRWLockExclusive(&g->f[i].lock);
            if (g->h[i] == h) return &g->f[i];
            ReleaseSRWLockExclusive(&g->f[i].lock);   // closed meanwhile
            break;
        }
    return NULL;
}
static void forget(struct file *f) {   // the handle is the game's alone again; f is locked
    g->h[f - g->f] = NULL;
    InterlockedDecrement(&g_open);
    ReleaseSRWLockExclusive(&f->lock);
}

// Windows' own file position stays wherever the last real read left it. It is put where the game has it only when
// Windows is asked: before a read into the buffer and before a call that is passed on. After such a call the game's
// position is read back from Windows, so whatever the call did is what the game gets.
static void sync(struct file *f, HANDLE h) {
    win.SetFilePointerEx(h, (LARGE_INTEGER){.QuadPart = f->pos}, NULL, FILE_BEGIN);
}
static void passed(struct file *f, HANDLE h) {
    DWORD err = GetLastError();
    LARGE_INTEGER at;
    if (win.SetFilePointerEx(h, (LARGE_INTEGER){.QuadPart = 0}, &at, FILE_CURRENT)) f->pos = at.QuadPart;
    SetLastError(err);
    ReleaseSRWLockExclusive(&f->lock);
}

static BOOL WINAPI my_ReadFile(HANDLE h, LPVOID to, DWORD n, LPDWORD got, LPOVERLAPPED ov) {
    struct file *f = held(h);
    if (!f) return win.ReadFile(h, to, n, got, ov);
    DWORD err = GetLastError(), filled = 0;
    LONGLONG at = f->pos - f->start;
    // Windows' own to answer: a read at a given offset, one without a count, an empty one, a large one
    int direct = ov || !got || !n || n >= BUF;
    if (!direct && (at < 0 || at > f->len || n > f->len - at)) {   // not all in the buffer: 64 KB are read from the position on
        sync(f, h);
        f->len = 0;
        if (win.ReadFile(h, f->buf, BUF, &filled, NULL)) f->start = f->pos, f->len = filled, at = 0;
        else direct = 1;   // Windows cannot read here: the game's own read gets that answer
    }
    if (direct) {
        sync(f, h);
        SetLastError(err);
        BOOL ok = win.ReadFile(h, to, n, got, ov);
        passed(f, h);
        return ok;
    }
    if (n > f->len - at) n = (DWORD)(f->len - at);   // the file ends inside the read: the bytes there are, as Windows
    memcpy(to, f->buf + at, n);
    *got = n;
    f->pos += n;
    SetLastError(err);   // a read that succeeds leaves it alone
    ReleaseSRWLockExclusive(&f->lock);
    return TRUE;
}

// Where a seek from the start or from the position lands, when that is a place Windows accepts (0: Windows is asked,
// also for a seek from the end, an unknown method and a target below zero or past what the caller can be told).
static int target(const struct file *f, ULONGLONG by, DWORD how, int wide, LONGLONG *to) {
    *to = (LONGLONG)((how == FILE_CURRENT ? (ULONGLONG)f->pos : 0) + by);
    return how <= FILE_CURRENT && *to >= 0 && (wide || !(*to >> 32));
}

static DWORD WINAPI my_SetFilePointer(HANDLE h, LONG lo, PLONG hi, DWORD how) {
    struct file *f = held(h);
    if (!f) return win.SetFilePointer(h, lo, hi, how);
    LONGLONG to;
    if (!target(f, hi ? (ULONGLONG)(DWORD)*hi << 32 | (DWORD)lo : (ULONGLONG)(LONGLONG)lo, how, hi != NULL, &to)) {
        DWORD err = GetLastError();
        sync(f, h);
        SetLastError(err);
        DWORD r = win.SetFilePointer(h, lo, hi, how);
        passed(f, h);
        return r;
    }
    f->pos = to;
    if (hi) *hi = (LONG)(to >> 32);
    if ((DWORD)to == INVALID_SET_FILE_POINTER) SetLastError(NO_ERROR);   // as Windows: this low half is not a failure
    ReleaseSRWLockExclusive(&f->lock);
    return (DWORD)to;
}

static BOOL WINAPI my_SetFilePointerEx(HANDLE h, LARGE_INTEGER by, PLARGE_INTEGER now, DWORD how) {
    struct file *f = held(h);
    if (!f) return win.SetFilePointerEx(h, by, now, how);
    LONGLONG to;
    if (!target(f, (ULONGLONG)by.QuadPart, how, 1, &to)) {
        DWORD err = GetLastError();
        sync(f, h);
        SetLastError(err);
        BOOL ok = win.SetFilePointerEx(h, by, now, how);
        passed(f, h);
        return ok;
    }
    f->pos = to;
    if (now) now->QuadPart = to;
    ReleaseSRWLockExclusive(&f->lock);
    return TRUE;
}

static BOOL WINAPI my_CloseHandle(HANDLE h) {
    struct file *f = held(h);
    if (f) forget(f);
    return win.CloseHandle(h);
}

// Which file a handle is: the volume's serial number and the file's index on it (0: not a file on a disk).
static int identity(HANDLE h, DWORD id[3]) {
    BY_HANDLE_FILE_INFORMATION i;
    if (!GetFileInformationByHandle(h, &i)) return 0;
    id[0] = i.dwVolumeSerialNumber, id[1] = i.nFileIndexHigh, id[2] = i.nFileIndexLow;
    return 1;
}

// The game changed the file behind h: that file's buffers are not believed any more. Called after the change, so a read
// that starts once the changing call has returned finds its buffer empty (it waits for the lock a read in progress holds).
static void changed(HANDLE h) {
    DWORD id[3], err;
    if (!g_open) return;
    err = GetLastError();
    for (int i = 0, is_file = identity(h, id); is_file && i < FILES; i++) {
        AcquireSRWLockExclusive(&g->f[i].lock);
        if (!memcmp(g->f[i].id, id, sizeof id)) g->f[i].len = 0;
        ReleaseSRWLockExclusive(&g->f[i].lock);
    }
    SetLastError(err);
}

static BOOL WINAPI my_WriteFile(HANDLE h, LPCVOID from, DWORD n, LPDWORD done, LPOVERLAPPED ov) {
    BOOL ok = win.WriteFile(h, from, n, done, ov);
    changed(h);
    return ok;
}

static BOOL WINAPI my_SetEndOfFile(HANDLE h) {
    BOOL ok = win.SetEndOfFile(h);
    changed(h);
    return ok;
}

static HANDLE WINAPI my_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD how, DWORD flags, HANDLE tmpl) {
    HANDLE h = win.CreateFileW(name, access, share, sa, how, flags, tmpl);
    if (h == INVALID_HANDLE_VALUE || !g) return h;
    DWORD err = GetLastError();
    struct file *f = held(h);
    if (f) forget(f);   // Windows gave the value out again: the old handle was closed without the game's CloseHandle
    DWORD id[3];
    if (how == CREATE_ALWAYS || how == TRUNCATE_EXISTING)
        changed(h);   // the file is empty now
    else if (access == GENERIC_READ && share == (FILE_SHARE_READ | FILE_SHARE_WRITE) && how == OPEN_EXISTING &&
             flags == (FILE_FLAG_SEQUENTIAL_SCAN | FILE_ATTRIBUTE_READONLY) && !tmpl &&   // the game's file reader, and only it
             !_wcsnicmp(name, g_user, g_user_len) && GetFileType(h) == FILE_TYPE_DISK && identity(h, id))
        for (int i = 0; i < FILES; i++) {   // a free slot; none: this file is read as before
            f = &g->f[i];
            if (g->h[i] || !TryAcquireSRWLockExclusive(&f->lock)) continue;
            int free_ = !g->h[i] && (f->buf || (f->buf = VirtualAlloc(NULL, BUF, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
            if (free_) {
                f->pos = f->len = 0;   // a new handle is at the start of its file
                memcpy(f->id, id, sizeof id);
                g->h[i] = h;
                InterlockedIncrement(&g_open);
            }
            ReleaseSRWLockExclusive(&f->lock);
            if (free_) break;
        }
    SetLastError(err);
    return h;
}

int fileio_install(void) {
    static const char *const name[7] = {"CreateFileW", "ReadFile", "SetFilePointer", "SetFilePointerEx", "CloseHandle", "WriteFile", "SetEndOfFile"};
    void *const mine[7] = {my_CreateFileW, my_ReadFile, my_SetFilePointer, my_SetFilePointerEx, my_CloseHandle, my_WriteFile, my_SetEndOfFile};
    void **was = (void **)&win, *old;
    // where the game's own path (the shell's AppData folder, "The Creative Assembly\", "Attila\") normally is; with its
    // registry value HomePath or its appdata_folder switch the folder is another one and nothing is buffered
    DWORD n = GetEnvironmentVariableW(L"APPDATA", g_user, MAX_PATH);
    if (!n || n >= MAX_PATH - 40) return say("file I/O fix: APPDATA not found - not installed"), 0;
    struct files *files = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *files);
    if (!files) return say("file I/O fix: no memory - not installed"), 0;
    wcscat(g_user, L"\\The Creative Assembly\\Attila\\");
    g_user_len = wcslen(g_user);
    for (int i = 0; i < 7; i++) {
        if ((old = import_hook(name[i], mine[i]))) { was[i] = old; continue; }
        say("file I/O fix: import %s not found - not installed", name[i]);
        while (i--) import_hook(name[i], was[i]);   // all or none: with a part of them the position would be lost
        HeapFree(GetProcessHeap(), 0, files);
        return 0;
    }
    g = files;   // from here on files are buffered
    say("file I/O fix installed: small reads of save/temp files are buffered");
    return 1;
}
