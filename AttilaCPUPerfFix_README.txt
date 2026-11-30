Total War: ATTILA - Engine Performance Fix (dinput8.dll)
========================================================

A drop-in DLL that fixes CPU bottlenecks in Attila's engine. It changes no game
files and no saves, so you can remove it at any time.

Created with the help of AI.

Source code: https://github.com/JSa25/AttilaCPUPerfFix

Game version: Attila 1.6.0 (current Steam build). Every patch first checks the
exact game bytes it replaces. If they don't match (a different game version or
another engine mod), that patch turns itself off and the game runs unmodified.


What it fixes
-------------
- Multithreading (the big one): almost every memory allocation in the game goes
  through one shared heap with a single lock. With many threads, they spend
  most of their time waiting on that lock instead of working. In profiling,
  about 85% of the game's CPU time was threads spinning on it, keeping around
  19 cores busy for nothing. Small blocks now go to 8 separate heaps of the
  game's own kind (same settings, each with its own lock, so memory is used
  just like in the unmodded game), plus a fast small-block pool: the game
  drops to about 3.5 busy cores and FPS more than doubles from this fix alone.
  It also removes the stutter that builds up over a long session.
- Thread count: after the lock fix, waking 31 worker threads every frame cost
  the main thread about a third of its time. That's why 8 threads is
  recommended below.
- Render-list sorts (two of them, the second new in version 4): the main
  thread sat idle waiting for worker threads to sort the draw lists. Both sorts
  are now about 11 times faster, with the same result.
- Battle draw batching: the game split identical materials into separate draw
  batches. In big melees this cut batches per frame from about 18,000 to 2,900.
- x87 rounding: about 1,280 slow float-to-int conversions across the engine are
  replaced with modern instructions that give identical results.
- Campaign map: fog tests, terrain height lookups and a curve table are made
  cheaper. Repeated terrain height queries are cached.
- Small memory copies take a fast path.
- Battle render loops (new in version 5): six of the loops that hand units and
  objects to the graphics card now tell the CPU to fetch the next items' data
  ahead of time, so they wait less on memory. About 1.5-3% more fps in big
  battles on the test PC; CPUs with smaller caches may gain more.
- Loading (new in version 6.1): before using a file from the packs, the game
  checks every mod folder for a loose copy of it. With big mods that's
  hundreds of thousands of failed checks per load (1.4 million for a MK1212
  siege). The mod now remembers which folders don't exist and answers those
  checks itself. It watches those folders, and if anything in them changes it
  forgets everything and asks Windows again, so new loose files are still
  found. The unpacked save is also read through a small buffer instead of
  hundreds of thousands of tiny reads.
- Battle loading (new in version 6.1): while a battle loads, the game
  compresses the pictures it uses for distant units on the CPU. That
  compressor is replaced with one that is about 14 times faster and gives
  byte-identical textures.
- Menus (new in version 6.2): opening a province, army or other panel froze
  the game for about a tenth of a second, even without any mods. Each time a
  panel closed, the game threw its pictures away, and the next open loaded the
  same files from disk again (3,000 loads of only about 600 different files in
  45 seconds of clicking through provinces with MK1212). The mod now keeps up
  to 1,024 recently used menu pictures loaded, and also answers the menus'
  checks for loose files that don't exist. Opening a menu now takes about
  19 ms instead of about 100 ms. The first time you open each kind of menu
  after starting the game it still stutters like before, because its
  pictures have to be loaded once. Every open after that is fast.

Every code patch produces bit-identical results to the original code. They
were tested against the game's own code on millions of inputs. (The menu fix
only keeps pictures in memory longer; what you see is the same.)


Measured results (Ryzen 9 9950X3D, RTX 5090, 4K)
-------------------------------------------------
Same save, same camera views, same custom battle. Battle = heaviest 30 s.

                          Campaign view 1  Campaign view 2  End turn  Battle
  Vanilla, 32 threads         16-18 fps        13-15 fps      ~32 s   50.7 fps
  Vanilla, 8 threads             47 fps           41 fps       28 s   54.6 fps
  Mod,     32 threads           130 fps          104 fps       25 s   84.0 fps
  Mod,      8 threads           120 fps*         117 fps       24 s   89.8 fps

  * capped by vsync

Loading, MK1212 with about 25 submods (stopwatch, same save / same siege):

                                    6.0      6.1
  Campaign save, second load        14 s     11-12 s
  Campaign save, first load         17 s     16 s
  Siege battle                      1:17     1:12

Opening a menu, MK1212 campaign (time of the frame the menu opens in,
median of about 50-70 opens of provinces and armies):

  6.1                               about 100 ms
  6.2                               about 19 ms

Your numbers will differ, but the gains come from CPU time saved per frame, so
CPU-bound systems benefit the most. If your battles run at 4K and the graphics
card is at 95-100% load, the card is the limit and the battle fps gain will be
small; the campaign map usually still gains.


Install
-------
1. Copy dinput8.dll into the game folder, next to Attila.exe, for example:
   ...\steamapps\common\Total War Attila\
2. Start the game. A heapfix.log file appears in the same folder and lists
   which fixes are active, plus your game build, system and settings.

Uninstall: delete dinput8.dll (and heapfix.log).

64-bit Attila (by Sol Invictus): copy perffix64.dll into attila64\plugins in
the game folder. It needs DirectX 11; with OpenGL it stays off and says so.
Uninstall: delete attila64\plugins\perffix64.dll.


It doesn't show up in the launcher's mod list
---------------------------------------------
That's normal. This mod is a DLL in the game folder, not a .pack mod, so
CA's launcher doesn't know about it (Total War Mod Manager lists it under
Add-ons). It's active as long as
dinput8.dll is in the game folder. To check, start the game and open
heapfix.log in the game folder: the STATUS block lists which fixes are on.


Total War Mod Manager (new in 7.6)
----------------------------------
On Steam, install.bat sets it up, and players who already have this mod get
it with the update. Steam's Play button then opens it instead of CA's
launcher.
- Normal and 64-bit Attila in one window: a mod list for each, or one list
  for both.
- Presets, search and drag to reorder, with a note when two mods change the
  same files.
- Export copies your mod list with Workshop links; Import subscribes to the
  mods you don't have yet.
- The list code: friends with the same code have the same mods, order and
  versions.
- Game files: your preferences file, scripts folder and save folder.
- 64-bit Attila not installed: it offers to subscribe and run its installer.
- CA's launcher is one click away, for one start or from now on. To switch
  back, hold Shift while pressing Play, or set launcher=1 in heapfix.ini
  ([mod]; launcher=2 = CA's launcher).
- uninstall.bat removes it and puts CA's launcher back.
- Settings (bottom left): interface size, for bigger text and buttons, and
  the theme.
- If it closes by itself twice in a row, the next start asks whether to go
  back to CA's launcher.
- use_CA_launcher.bat (in this mod's folder) puts CA's launcher back on
  Steam's Play button without starting the game.


Recommended settings
--------------------
Set both of these in this file (back it up first):
  %APPDATA%\The Creative Assembly\Attila\scripts\preferences.script.txt

  number_of_threads 8;
      Use 8 (or your CPU's thread count, if it has fewer). Waking more worker
      threads every frame costs the main thread time, and with this mod 8 is as
      fast as 32 and steadier.

  gfx_video_memory -4000;
      Must be a negative number. This is the community-recommended VRAM setting
      for stability on cards with 4 GB or more.


Settings (heapfix.ini)
----------------------
The first time the game starts with this version, the mod creates heapfix.ini
in the game folder, next to heapfix.log. Open it with Notepad, change a number,
save, and restart the game.

  [fixes]   one line per fix, 1 = on, 0 = off (useful if you suspect one of
            them)
  [mod]     self_update=0: no automatic updates from the Steam Workshop (the
            mod and the add-on stay as you installed them)
            crash_logging=0: no EXCEPTION lines in heapfix.log
  [tuning]  menu_textures_kept: how many closed menus keep their textures
            (1-1024, fewer uses less memory)

The mod never changes your heapfix.ini. Delete it to get the defaults back.
The old *_off.txt files (heapfix_off.txt, uikeep_off.txt, update_off.txt, ...)
still work. The DLSS add-on keeps its own settings in FrameBridge\settings.txt
(F8 in game).

The STATUS lines in heapfix.log show which fixes are on, and why one is off.


Reporting a problem
-------------------
If the mod doesn't seem to work, or the game crashes, please send heapfix.log
from the game folder (it's a small text file). It shows:
- whether the game loaded the mod at all, and from which folder
- your game build, Windows version, CPU, RAM and the settings above
- other DLLs in the game folder that hook the game (ReShade, DXVK, other mods)
- a STATUS block: which fixes are on, and why one is off
- for a crash: where it happened (EXCEPTION lines), so it can be traced, with a
  plain line saying whether it was in the game's own code or in this mod,
  and another one if it happened while the menu fix was working
Once the log passes 1 MB, the oldest game sessions are removed at the next
start, so it stays small enough to post.
The log only records; it never changes how the game handles a crash. It shows
your Windows user name in folder paths, so blank that out before posting it
publicly if you like.
If Total War Mod Manager closes by itself, please also send
TotalWarModManager\launcher.log from the game folder: it notes where it
crashed.


Compatibility and notes
-----------------------
- Needs a CPU with SSE4.1 (any CPU from roughly 2008 onward).
- NOT compatible with "Attila 32bit Engine Improver" or any other dinput8.dll
  mod. Only one dinput8.dll can be loaded.
- Works with UI mods and normal pack mods.
- If you use "Attila 4K UI Scale": on its version 2.0 or newer, keep the
  "Vanilla" preset in its F10 menu (the default). On older versions, use its
  "Basic" file, not "All features on". Its heavier settings turn on bigger
  shadows and more 3D units, which cost back much of the FPS this mod gains.
- The fixes watch the game's floating-point mode at runtime. If the game ever
  switches it, the affected patches restore the original code automatically.
- Not fixed: the short freeze during autosave (save compression) and end-turn
  AI time, which is only slightly faster.
- Optional add-on (new in 6.3): "Upscaling and Framegen for Attila" adds NVIDIA
  DLSS upscaling and frame generation on GeForce RTX cards, and since 6.10.0
  (add-on version 8) AMD FSR upscaling and frame generation on other cards. It
  is a separate download and needs this mod 6.3 or newer (6.10.0 for AMD FSR).
  Without it, nothing of it is active.


Changelog
---------
Version 7.7.1:
-Fixed a crash at start for some players.
-Small fixes.

Version 7.7:
-Rebuilt from scratch.
-Works with the newest 64-bit Attila.
-64-bit: faster loading and menus with many mods.
-Closed menus keep their pictures without crowding out new ones.
-32-bit: the F8 panel holds no memory while it is closed.
-32-bit: culling keeps working for units more than 250 m away.

Version 7.6.1:
-Total War Mod Manager: if it closes by itself twice in a row, the next start
 asks whether to go back to CA's launcher.
-New use_CA_launcher.bat in this mod's folder: puts CA's launcher back on
 Steam's Play button without starting the game.
-The Mod Manager notes in its log where a crash happened.
-New Settings menu: interface size (bigger text and buttons) and theme.
-Fixed mod pictures that could stay empty after scrolling through a long
 list.

Version 7.6:
-New: Total War Mod Manager. Steam's Play button opens it: normal and 64-bit
 Attila in one window.
-Mod lists for each version, presets, and sharing with Workshop links. Import
 subscribes to the mods you don't have.
-The list code shows when friends have the same mods, order and versions.
-CA's launcher stays one click away.
-Fixed a 32-bit crash with the Steam overlay on.

Version 7.5:
-64-bit: waving banners work when the Upscaling and Framegen add-on is
 loaded. They stood still before.

Version 7.4:
-Now also works with 64-bit Attila by Sol Invictus.
-64-bit: the same fixes, F8 panel, waving banners and main menu label as the
 normal game.
-64-bit: needs DirectX 11; if 64-bit Attila starts with OpenGL, the engine
 fix stays off and says so.
-Better performance in big battles.

Version 7.3:
-Banner waving no longer touches other mods' models. Some mods' spears,
 swords and shields were being treated as cloth and moved with it; only the
 waved banner meshes are affected now.
-Banners are lit the same on both sides. One side used to go dark or washed
 out depending on where you stood.
-Smoother cloth: the banner surface no longer shows the pattern of the
 simulation behind it.
-More banners wave, where a pack has the meshes for them.

Version 7.2:
-Waving banners: flags wave in battle where a pack with waved banner
 meshes is loaded. Nothing of it runs without such a pack, and flag_wave=0 in heapfix.ini turns
 it off.
-Animation batching: the loop now prefetches the two cache lines the game
 reads from each item, instead of one it never touches. Seven of the battle
 render loops are covered now instead of six.

Version 7.1:
-Unit detail cull: small parts of far-away soldiers (belts, quivers, bridles,
 crests) are not drawn. On by default, set to "light". Change it in the F8 panel, or with culling= in heapfix.ini (off, light,
 normal, strong).
-The unit cards are drawn from a cache instead of every frame: redrawn about
 15 times a second, when a key or mouse button goes down or comes up, and
 while the cursor is over them. Holding a button or key - turning the camera,
 drag-selecting, Space - does not keep them redrawing.
-Sound crash guard: a sound the game has no free buffer for is skipped instead
 of crashing the battle.
-F8 opens a panel on the game's own frames without the Upscaling and Framegen
 add-on: the culling setting and What's new.

Version 7.0:
-Plugins: other mods' DLLs load from a plugins folder in the game folder, under
 any name (for example plugins\smoke.dll), so a mod no longer has to take a DLL
 name such as xinput1_3.dll that another mod already uses. heapfix.log lists
 each one. To switch them off: plugins=0 in heapfix.ini.
-Lua scripts: .lua files in a lua_ext folder in the game folder run in every
 script environment the game opens, and Ctrl+` opens a Lua console window
 (ext_print and errors also go to lua_ext\lua_ext.log). Nothing runs without
 the folder.
-Crash reports: when the game crashes, a small crash dump
 (crash_<date>_<time>.dmp) is saved in the game folder - please attach it to a
 crash report. heapfix.log also notes how long the game ran, which mods were
 on, and where the game was stuck when it froze for 20 seconds.
-heapfix.log starts with your graphics card, driver, display, memory and free
 space on the game drive, and warns when the game is running out of memory
 address space.
-Frame-time log: create an empty fps_on.txt in the game folder before starting
 the game, and fps_log.csv records FPS, 1% low and the slowest frame for every
 second, plus a summary (delete fps_on.txt to stop).
-Smoother on CPUs with few cores: threads waiting for the memory pools give
 the CPU back instead of spinning. heapfix.ini [tuning] pool_lock=srw is an
 alternative to try if the game stutters on an Intel CPU with efficiency cores.
-With the Upscaling and Framegen add-on: switching technology with F8 works
 even when the add-on's helper has stopped responding, and the add-on frees
 its video memory when it turns off. Its helper may take up to 30 seconds to
 start (slow laptops needed more than the old 10).
-GOG version: two add-on addresses corrected.

Version 6.10.6:
-heapfix.log notes when Mat's Attila Stability Fix is installed, with its
 version and settings.
-With the Upscaling and Framegen add-on: when it cannot start, a short pop-up
 says so and points to F8.
-With the add-on: on a graphics card without Direct3D 12 feature level 12_0,
 the F8 panel names the card and says DLSS and AMD FSR cannot run on it.

Version 6.10.5:
-With the Upscaling and Framegen add-on: its settings panel opens with F8 now
 (it was F11, which Attila 4K UI Scale 2.1.1 and newer use for their
 "compare" picture). Another key: panel_key= in FrameBridge\settings.txt.
-With the add-on: when it cannot start, F8 still opens its panel, with a note
 to look in heapfix.log, instead of doing nothing.

Version 6.10.4:
-Fixes from a full code review: a very long game folder path could overwrite
 memory at start; a rare crash or failed save load when the game opened and
 closed files in its settings folder at the same moment; the mod's memory
 manager no longer changes Windows' last error value behind the game's back.
-heapfix.log no longer grows without limit in long sessions with the
 Upscaling and Framegen add-on, and writes fewer lines.
-heapfix.ini understands on/off, true/false and yes/no (before, "on" switched
 a fix off).
-The crash that ends the game is always recorded in heapfix.log, even after
 several harmless errors.
-On a game build where the mod cannot run its per-frame checks, the rounding
 fixes stay off instead of running without them.
-Uses less memory: no 64 KB cache per thread up front, no permanent 2 MB
 buffer.

Version 6.10.3:
-Windows Defender should no longer flag dinput8.dll ("Trojan:Win32/Wacatac" or
 "Phonzy"): a false alarm of Microsoft's automatic file check, which this build
 passes. Same code as 6.10.2.

Version 6.10.2:
-Windows Defender no longer flags dinput8.dll as "Trojan:Win32/Wacatac.B!ml".
 That was a false alarm of Microsoft's automatic file check; the DLL now
 carries its name, maker and version (Properties > Details).

Version 6.10.1:
-The Upscaling and Framegen add-on no longer crashes the game on a game build
 it does not know (crash "illegal instruction" at empire.retail.dll+0x176A453):
 it checks the game's code first and otherwise stays off, and the game runs
 with the performance fix only.
-With the add-on (version 9): Windows Defender no longer flags its helper
 program (helper64.exe) as "Trojan:Win32/Wacatac.C!ml". That was a false alarm
 of Microsoft's automatic file check; the helper now carries its name and
 version, and test settings that only the developer uses are left out.

Version 6.10.0:
-With the Upscaling and Framegen add-on (version 8): AMD FSR upscaling and
 frame generation, so the add-on now also runs on AMD and Intel graphics cards
 and on NVIDIA cards without DLSS. The F11 panel has an Upscaler and a Frame
 Gen Tech choice (technology= in FrameBridge\settings.txt: auto, dlss, fsr,
 mixed). Auto, the default, uses NVIDIA DLSS where the card has it and AMD FSR
 everywhere else. A new pick in F11 switches at once, without a restart.
 Players coming from add-on version 7 start on auto.
-AMD FSR gets a reactive mask: smoke, fire, other effects and moving soldiers
 no longer leave ghost trails with FSR.
-Motion vectors for swaying trees and grass (and for the soldier models with
 dismemberment, which had camera motion only), so the wind no longer smears
 foliage with frame generation or FSR.
-Motion vectors "Full" (soldiers, horses, trees and grass) is now the default
 for everyone; "Fast" (camera only) stays in F11 for weaker CPUs in very big
 battles. Settings saved by older versions are switched to Full once.
-F11 panel: an FPS counter (Off or any screen corner; rendered / shown fps),
 a "Recommended for this PC" line with a Defaults button that applies it,
 and the DLSS Preset row is hidden while AMD FSR upscales.
-The F11 V-Sync row says so, and is greyed out, when V-Sync is forced on or
 off in NVIDIA's driver settings (the driver's setting wins).
-Add-on: no more small hitch every second with frame generation (fps stayed a
 few frames below the frame cap since 6.7.0).
-Memory: the small-block heap no longer gives memory back to Windows on almost
 every free, only when more than 64 MB sits unused. This removes the
 occasional stutter (and sound stutter) some players had since 6.8.0.
-With the add-on: texture sharpness below native resolution is now applied
 to every texture slot the game reuses, and the add-on recovers by itself if
 the link to its helper stops after a graphics driver hiccup.

Version 6.9.2:
-With the Upscaling and Framegen add-on (version 7): a V-Sync On / Off switch
 in the F11 panel (and vsync= in FrameBridge\settings.txt). On, the default,
 shows frames at the screen's refresh rate without tearing; Off lifts that cap
 (useful on 60 / 75 Hz screens), but the picture may tear. A V-Sync forced in
 the NVIDIA app or Control Panel still applies.
-No more thin lines along the right edge of the screen with DLAA while the
 camera moves (the scene's last column was left undrawn by the sub-pixel
 jitter, and DLSS smeared it). The DLSS image is slightly sharper too.

Version 6.9.1:
-With the Upscaling and Framegen add-on: DLSS no longer switches itself off
 when the graphics card is busy for a moment, for example while ReShade loads
 its effects (the picture froze and DLSS turned off). It only switches off
 when its helper has really stopped, and that is now noticed faster.

Version 6.9.0:
-ReShade works with the "Upscaling and Framegen for Attila" add-on. Its
 effects go on the 3D picture before the game's UI is drawn, so the UI stays
 clean, and they are in the frame generation frames too. ReShade gets the
 game's depth with the camera's near / far distances, so depth effects line up
 without setting anything. ReShade's menu (Home) shows and takes keys. Install
 ReShade as usual (Attila.exe, DirectX 10/11/12). Without the add-on ReShade
 works as before.
-With add-on version 6: no more ghost image after an end turn with frame
 generation (a camera cut or a long pause starts DLSS fresh).

Version 6.8.0:
-New memory allocator for small blocks. It is built like the game's own heap
 (the same allocator with the game's settings), split into 8 heaps so threads
 still don't wait on one lock. It takes memory the same way the unmodded game
 does and no longer reserves 512 MB at startup, which leaves more room for
 heavy mods like MK1212 and fewer out-of-memory crashes when a battle loads.
 FPS is the same as 6.7.0.
-small_heap_limit_mb is gone from heapfix.ini (nothing to limit any more). An
 older heapfix.ini that still has it works as before.

Version 6.7.0:
-Settings are now in heapfix.ini in the game folder (created on the first
 start): every fix can be switched on or off there, plus self-update, crash
 logging and two tuning values. The old *_off.txt files still work.
-Upscaling and Framegen add-on: sharper DLAA and DLSS (the game's lighting,
 shadows and fog now follow DLSS's sub-pixel jitter), and sharper textures
 below native resolution.
-Add-on: new Sharpness setting (Off / Low / Medium / High, default Medium) and
 DLSS Preset choice (Default / J / K / L / M) in the F11 panel.
-Add-on: fixed screen tearing, also on G-Sync screens.
-Add-on: no more darker bloom at the right and bottom edges of the view below
 native resolution.
-Add-on: the helper now handles game folders with non-English characters in
 the path.
-A few small robustness fixes (crash logging, file buffering, add-on start,
 very long game folder paths).

Version 6.6.3:
-Added two functions other mods can use with the Upscaling and Framegen
 add-on (fgb_state, fgb_d3d11_original).
-The add-on's helper log now names the DLSS mode in use (DLAA was logged
 as Quality).

Version 6.6.2:
-Fixed ship selection markers and wake foam showing away from the ship in
 naval battles with the Upscaling and Framegen add-on.
-Removed a test-only function from the DLL.

Version 6.6.1: the Upscaling and Framegen add-on now starts on DLSS
           Quality instead of DLAA (Quality renders the 3D scene smaller:
           faster big battles). If your saved setting was DLAA, the old
           default, it switches to Quality once; any other choice stays.
           Without the add-on 6.6.1 works exactly like 6.6.

Version 6.6: for the Upscaling and Framegen add-on. A frame cap in the F11
           panel (Off / Auto / 60 / 90 / 120 rendered fps). Auto, the default,
           only acts with frame generation on: it holds the game at the
           screen's refresh rate divided by the frames shown per rendered
           frame (120 rendered, 240 shown on a 240 Hz screen at 2x), so every
           rendered frame gets its generated frames shown. Other mods can use
           the add-on's motion vectors instead of making their own (one pass
           for both). New switch update_off.txt: no automatic updates from
           the Steam Workshop. Without the add-on 6.6 works exactly like
           6.5.2.

Version 6.5.2: changes for the Upscaling and Framegen add-on. The add-on
           now updates itself: when Steam updates it, this mod copies the
           new files into the game folder at the next start, so its
           install.bat no longer has to be run again (an older version is
           never installed over a newer one). Per-object motion is now off
           by default: it costs a lot of fps in big battles and mostly helps
           frame generation. On RTX 20 / 30 cards it is not offered. Turn it
           on in F11 if you see smearing or ghosting with frame generation.
           After a menu, the pause screen or loading, DLSS no longer gets one
           frame of wrong camera motion (a short smear). Without the add-on
           6.5.2 works exactly like 6.5.1.

Version 6.5.1: with the add-on's per-object motion on, some battle maps
           no longer crash at the end of loading or around the battle start
           (dinput8.dll+0x16AE2 in the log). Without the add-on 6.5.1 works
           exactly like 6.5.

Version 6.5: fixes for the Upscaling and Framegen add-on. With it, the
           game no longer slows down when the camera looks at many soldiers
           at once (a dense battle clump at 4K: 75 -> 155 fps, 120 with
           per-object motion on; 140 without the add-on). Some battle maps
           (settlement battles at the end of loading or at the first camera
           move) no longer crash with per-object motion on. Leaving a battle
           can no longer hang the game: a stuck DLSS helper is closed and
           DLSS turns off until the next start. The 4K UI mod's F10 menu
           takes clicks again. Without the add-on 6.5 works exactly like 6.4.

Version 6.4: fixes for the Upscaling and Framegen add-on. With it,
           switching between fullscreen and windowed in game, alt-tabbing
           while a battle loads and the end of a battle no longer crash
           (also with the 4K UI mod and the Steam overlay). Changing
           graphics settings in game turns DLSS off until the next start
           instead of freezing the picture, and so does a closed DLSS
           helper. Loading screens and movies show at full resolution.
           The settings panel opens with F11 (F12 is Steam's screenshot
           key). addon=off in FrameBridge\settings.txt turns the add-on
           off. Without the add-on 6.4 works exactly like 6.3.

Version 6.3.1: with the add-on, a game set to fullscreen no longer stays
           frozen at its start screen: it runs as a borderless window
           while the add-on is on. Crash records in heapfix.log show
           more detail.

Version 6.3: support for the optional "Upscaling and Framegen for Attila"
           add-on (NVIDIA DLSS upscaling and frame generation on RTX
           cards, separate download; AMD FSR support in the works).
           Without the add-on 6.3 works exactly like 6.2.

Version 6.2: no more freeze when opening a menu. Menu pictures stay
           loaded instead of being thrown away and loaded again on every
           open, and the menus' checks for missing loose files are answered
           from the cache. MK1212: opening a province or army 100 -> 19 ms.
           The first open of each kind of menu per game start still
           stutters (its pictures load once).
           Turn it off with uikeep_off.txt.
           Also a clearer heapfix.log. Each game start begins
           with a header line, a "Game version" line says whether your game
           build is supported, and a STATUS block lists every fix as on, part
           or OFF with the reason. Crash records say in plain words whether the
           crash was in the game's own code or in this mod. The log no longer
           fills up with file-reading statistics and keeps itself under about
           1 MB. New off switches for the two oldest fixes: heapfix_off.txt
           and pool_off.txt. SHA-256 of dinput8.dll:
           2be088133543350d5798f137c5c56178fc9f33f7a24ff9bcf6b4a07916a9db47
Version 6.1: faster loading, mostly for big mod setups. Missing loose-file
           folders are remembered (checked against Windows in game: 0
           differences in over 500,000 checks and opens), the save is read
           through a buffer, and the texture compressor used while battles
           load is about 14x faster with identical output (checked in game:
           46,000 calls, 0 differences). MK1212: campaign save load 14 ->
           11-12 s, siege battle load 1:17 -> 1:12. Turn them off with
           attrcache_off.txt, fileio_off.txt and texfix_off.txt.
           Also: when the fast small-block heap fills up in long sessions, it
           now grows in 32 MB pieces placed in the smallest free gaps,
           instead of 128 MB pieces cut out of the big gaps the game needs
           for large blocks (a long MK1212 campaign could crash with "malloc
           ... FAILED" after the heap reached 768 MB). Same speed.
           SHA-256 of dinput8.dll:
           874d240cb90f0746281219ef3394cdd4abb595e96e1a1091b3a9bd3a103ec2aa
Version 6.0: fixes out-of-memory crashes with big mods like MK1212 (battles
           crashing while loading). The mod's memory replacement used up to
           ~600 MB more of the game's 4 GB address space than the game's own
           allocator. Now large blocks stay on the game's allocator and the
           fast small-block heap has a fixed size (512 MB, growing to 768 MB
           only when needed). MK1212 at 4K: lowest free address space 96 MB
           -> 786 MB, no crash. Same fps as 5.5 (same replay, fixed camera:
           103.4 vs 103.5 fps). SHA-256 of dinput8.dll:
           73d695cff0115c579306f092e1973df236e3b4999724116a971d3932a6e828cd
Version 5.5: fixes "nothing patched" for players where an overlay or another
           program loads dinput8.dll before the game's own code (the log
           said empire.retail.dll is not loaded). The mod now waits for the
           game to load and installs then. No other changes.
           SHA-256 of dinput8.dll:
           b03ac511c29aca4323f85d3ea231b7ff8523a4a6b59f14c05be8267f4b5ca15b
Version 5: six battle render loops prefetch the data they need next, about
           1.5-3% more fps in big battles (two replay A/B tests on the test
           PC). Turn it off with loopfetch_off.txt. The self-update now saves
           the file as dinput8.dll (it could end up named DINPUT8.dll, which
           worked the same but looked odd). SHA-256 of dinput8.dll:
           615b0cc84bee1abfc788a6922ed6be3ddb14cab80b9a9cde7dd477745bfdf324
Version 4: a second render-list sort is replaced the same way as the first:
           about 11x faster, same order. In a big battle test this went from
           82.8 to 96.6 fps (two separate battles, so treat it as roughly).
           heapfix.log now records the mod version, game build, system,
           settings and other hook DLLs, and logs crashes (EXCEPTION lines)
           so problems can be traced. Steam Workshop installs now update
           themselves: when Steam downloads a newer version, the next game
           start puts it in the game folder (no more running install.bat
           after each update). SHA-256 of dinput8.dll:
           627459ab39c6c3fc114e9be799bc9d0cb73eb84a71df73aa19f772759517eac9
Version 3: dinput8.dll is now built from the published source code
           (https://github.com/JSa25/AttilaCPUPerfFix), with the
           developer-only measuring code removed. Same fixes, same performance.
           The build is reproducible; SHA-256 of dinput8.dll:
           fb0494a9748f9ce6a17891c7e03cf36f2a1331ac1d0eb752f4b3f3477d62464b
Version 2: readme now explains the multithreading fix. dinput8.dll is unchanged
           from version 1, so there is no need to reinstall it.
Version 1: first release.


Credits and licenses
--------------------
Built with AI assistance (Claude by Anthropic). Tested in game by the author.
dlmalloc by Doug Lea, released to the public domain (CC0 1.0).
The ReShade link (in dinput8.dll) is built with ReShade's add-on API headers,
Copyright (C) 2021 Patrick Mours, used under the MIT licence (the same text as
below, with his name in place of AMD's).
Parts of Total War Mod Manager (TotalWarModManager.exe) come from Sol Invictus's
64-bit Attila, Copyright (c) 2026 Sol Invictus, used under the MIT licence (the
same text as below, with his name in place of AMD's).

The DLSS add-on's sharpening (in dinput8.dll) follows AMD FidelityFX Robust
Contrast Adaptive Sharpening (RCAS), used under the MIT licence:

Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
the Software, and to permit persons to whom the Software is furnished to do so,
subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
