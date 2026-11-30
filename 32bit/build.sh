#!/bin/sh
# Builds dinput8.dll, the 32-bit engine fix, with llvm-mingw 20261006 (UCRT, x86_64 host): its bin folder on PATH, or
# BIN=<that folder>.   sh 32bit/build.sh  ->  32bit/build/dinput8.dll
# The same compile and link commands as the author's build, which also runs every part's tests on the game's own files
# (they need the game, so they are not here). The DLL comes out byte for byte the released one: compare its SHA-256 with
# dinput8.dll.sha256. Each part is one file in src/; src/*.sites.h are the game addresses and code hashes each part
# checks before it changes anything (written from the game's files by the author's tools).
set -e
cd "$(dirname "$0")"
BIN=${BIN:-$(dirname "$(command -v i686-w64-mingw32-clang)")}
CC=$BIN/i686-w64-mingw32-clang
CFLAGS="-O2 -Wall -Wextra -Werror -Isrc -Ithird_party -I../shared"
CORE="base main heap frame objpool sort passes round height copy texfix fileio attrcache uikeep menuver cull soundguard texguard uicache diag memwatch update plugins script gfx panel flag helper motion addon"
mkdir -p build/obj
for f in $CORE; do $CC $CFLAGS -c -o build/obj/$f.o src/$f.c; done
$BIN/i686-w64-mingw32-clang++ -std=c++17 -O2 -fno-exceptions -fno-rtti -fno-threadsafe-statics -Wall -Wextra -Werror -Isrc -isystem third_party/reshade -c -o build/obj/reshade.o src/reshade.cpp
$BIN/i686-w64-mingw32-windres -I../shared -O coff -o build/obj/dinput8_res.o src/dinput8.rc
# no C runtime DLL: ntdll's own functions (src/ntdll_crt.def), the toolchain's TLS support and its builtins
$BIN/llvm-dlltool -m i386 -d src/ntdll_crt.def -l build/obj/libntdll_crt.a
(cd build/obj && $BIN/llvm-ar x "$BIN/../i686-w64-mingw32/lib/libmingw32.a" lib32_libmingw32_a-tlssup.o)
# not stripped, a fixed timestamp, and the link name the releases settled on for Microsoft Defender's model
$CC -shared -nostdlib -Wl,-e,DllMain@12 -Wl,-Xlink=-timestamp:1793660000 -o build/dinput8_6.10.5_B.dll \
    $(for f in $CORE reshade; do echo build/obj/$f.o; done) build/obj/lib32_libmingw32_a-tlssup.o build/obj/dinput8_res.o src/dinput8.def \
    build/obj/libntdll_crt.a $(ls $BIN/../lib/clang/*/lib/windows/libclang_rt.builtins-i386.a) \
    -lkernel32 -luser32 -ladvapi32 -lgdi32 -ld3d11 -ldxgi -ldxguid
cp build/dinput8_6.10.5_B.dll build/dinput8.dll
echo "32bit/build/dinput8.dll: $(sha256sum build/dinput8.dll | cut -d' ' -f1)"
