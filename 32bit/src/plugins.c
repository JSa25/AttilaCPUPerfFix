// Other mods' DLLs without a hook slot: every <game>\plugins\*.dll is loaded, in name order, once all fixes are in. That
// is the same point of the game's start as a DLL in a hook slot such as xinput1_3.dll (loaded with the game DLL's
// imports, before any of its code runs), so a mod can be plugins\smoke.dll instead of taking a slot another mod needs.
// heapfix.ini [mod] plugins=0 switches all of them off (the loader reads it); renaming one's extension switches that one off.
//
// Nothing of the game is read or changed. The loader must not call this from a DLL-load notification: Windows refuses
// LoadLibrary there (error 1168).
#include "base.h"
#include <stdio.h>

// The plugin that follows `name` by name (the first one after ""), or 0. FindFirstFile's order is the file system's, and
// "*.dll" also matches "x.dll_old" through its 8.3 short name: only a file whose name really ends in .dll is a plugin.
static int next_plugin(const wchar_t *pattern, wchar_t *name) {
    WIN32_FIND_DATAW fd;
    wchar_t best[MAX_PATH] = L"";
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        const wchar_t *ext = wcsrchr(fd.cFileName, L'.');
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && ext && !_wcsicmp(ext, L".dll") && _wcsicmp(fd.cFileName, name) > 0 &&
            (!best[0] || _wcsicmp(fd.cFileName, best) < 0))
            wcscpy(best, fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    wcscpy(name, best);
    return best[0] != 0;
}

// Nothing is logged when there is no plugins folder or no DLL in it.
void plugins_load(void) {
    wchar_t pattern[MAX_PATH], path[MAX_PATH], name[MAX_PATH] = L"";
    char shown[MAX_PATH * 3];   // the name in the log, as UTF-8
    int ok = 0, n = 0, len = _snwprintf(pattern, MAX_PATH, L"%ls\\plugins\\*.dll", g_dir);
    if (len < 0 || len >= MAX_PATH) return;
    for (; next_plugin(pattern, name); n++) {
        WideCharToMultiByte(CP_UTF8, 0, name, -1, shown, sizeof shown, NULL, NULL);
        len = _snwprintf(path, MAX_PATH, L"%ls\\plugins\\%ls", g_dir, name);
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        // with this flag the plugin's own DLLs are found next to it
        if (len > 0 && len < MAX_PATH && LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH)) ok++, say("plugin loaded: plugins\\%s", shown);
        else say("plugin NOT loaded: plugins\\%s (Windows error %lu)", shown, GetLastError());
    }
    if (n) say("plugins: %d of %d loaded (heapfix.ini [mod] plugins=0 switches them off)", ok, n);
}
