#!/bin/sh
# Builds perffix64.dll, the engine fix as a plugin for Sol Invictus's 64-bit Attila, with llvm-mingw 20261006 (its bin
# folder on PATH, or BIN=<that folder>) and the mimalloc 3.5.3 source (MI=<its folder>).
#   MI=/path/to/mimalloc-3.5.3 sh 64bit/build.sh  ->  64bit/build/dll/perffix64.dll
# The same commands as the author's build (which also runs the tests on Feral's Linux game file: not here, they need
# the game). Byte for byte the released plugin: compare its SHA-256 with perffix64.dll.sha256. Some shaders and the
# add-on's protocol come from ../32bit/src (one copy for both builds).
set -e
cd "$(dirname "$0")"
BIN=${BIN:-$(dirname "$(command -v x86_64-w64-mingw32-clang)")}
CC=$BIN/x86_64-w64-mingw32-clang
MI=${MI:?set MI to the mimalloc 3.5.3 source folder}
CFLAGS="-O2 -Wall -Wextra -Werror -Isrc -I../shared"
PARTS="base main heap strings pool texfix uikeep attrcache soundguard diag sort passes height cull x87 texguard script gfx panel flag uicache addon addon_helper addon_motion crt"
mkdir -p build/obj build/dll
for f in $PARTS; do $CC $CFLAGS -ffunction-sections -fdata-sections -I$MI/include -c src/$f.c -o build/obj/$f.o; done
$CC -O2 -DNDEBUG -ffunction-sections -fdata-sections -I$MI/include -c $MI/src/static.c -o build/obj/mimalloc.o
# no C runtime DLL: ntdll's own functions (src/ntdll_crt.def), the toolchain's TLS support and its builtins
$BIN/llvm-dlltool -m i386:x86-64 -d src/ntdll_crt.def -l build/obj/libntdll_crt.a
(cd build/obj && $BIN/llvm-ar x "$BIN/../x86_64-w64-mingw32/lib/libmingw32.a" lib64_libmingw32_a-tlssup.o)
$CC -shared -nostdlib -Wl,-e,DllMain -Wl,--gc-sections -Wl,-Xlink=-timestamp:1793660000 -o build/dll/perffix64.dll \
    $(for f in $PARTS; do echo build/obj/$f.o; done) build/obj/mimalloc.o build/obj/lib64_libmingw32_a-tlssup.o build/obj/libntdll_crt.a \
    $(ls $BIN/../lib/clang/*/lib/windows/libclang_rt.builtins-x86_64.a) -lkernel32 -luser32 -ladvapi32 -lgdi32 -ldxguid
echo "64bit/build/dll/perffix64.dll: $(sha256sum build/dll/perffix64.dll | cut -d' ' -f1)"
