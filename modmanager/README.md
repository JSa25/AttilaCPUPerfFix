# Total War Mod Manager

Ships with the engine fix from 7.6 (Steam Workshop). It takes the place of CA's launcher at `launcher\launcher.exe`
(CA's is kept as `launcher_ca.exe`), so Steam's Play button opens it: one window for normal 32-bit Total War: ATTILA
and Sol Invictus's 64-bit Attila, with a mod list for each (or one for both), presets, search, drag to reorder, export
and import with Workshop links, a list code for multiplayer, and CA's launcher one click away.

## Files
- `launcher.c`: paths, mod lists, presets, Steam (through the game's own `steam_api.dll`), Workshop updates, Play.
- `host_ui.inc`: questions, installing 64-bit Attila, Play. `launcher_swap.inc`: install and uninstall (`--install`,
  `--uninstall`, used by the engine fix's `install.bat` / `uninstall.bat`).
- `picker_*.inc`: the window (drawing, lists, packs, input, background work, test hooks).
- `launcher.rc`, `launcher.manifest`, `launcher.ico` (a gold T, drawn for this program).
- The engine fix side is `launcher_check` in `32bit/src/update.c`: it puts the Mod Manager back after Steam's "Verify
  files" and reads `[mod] launcher=` in `heapfix.ini` (1 = Total War Mod Manager, 2 = CA's launcher).

## Building
With [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) 20261006 (UCRT, x86_64 host) on `PATH`, in this folder:

```
./build.sh
```

The exe lands in `build/TotalWarModManager.exe`, with `build/TotalWarModManager_syms.exe` beside it: the same build with
debug info (the exe is that file without it). `TotalWarModManager.exe.sha256` is the 1.01 release's exe (engine fix
7.6.1, unchanged in 7.7). It was built from `engine/update.c` and `engine/version.h`, the 7.6 engine fix's (the number
there only sets a marker string inside the exe; the update check reads the installed DLL's own version). The
exe keeps a few bytes that depend on the folder it is built in, so a build elsewhere differs from it there.

## Crash log (1.01)
A crash writes one `CRASH` line into `TotalWarModManager\launcher.log` in the game folder (`crashlog.inc`): the
exception, the module and offset, what each thread was doing (with the picture or pack being read), the Windows
version, and this exe's return addresses on the stack. With the `_syms.exe` of the same build:

```
llvm-addr2line -f -i -e build/TotalWarModManager_syms.exe 0x<0x400000 + offset>
```

After two starts in a row that ended by themselves in their first 10 seconds, the next start asks whether to go back to
CA's launcher (yes: `launcher=2` and CA's `launcher.exe` back where Steam looks, as `--uninstall` does).

## License
Covered by the [LICENSE](../LICENSE) at the top of this repository, except the portions listed in
[SOL_INVICTUS_MIT.txt](SOL_INVICTUS_MIT.txt), which come from Sol Invictus's 64-bit Attila and keep its MIT license.
