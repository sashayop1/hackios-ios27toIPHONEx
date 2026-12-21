#!/bin/bash
# Build HakiosMetal.bundle for Apple AGX G10P (T8015 / iPhone X, arm64e iOS)
# Links HakiosMetalCA.m + hakios-metal core + agx_compiler.cpp + Mesa 25.0.7 (libair.a + libasahi_compiler.a)
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
M="$ROOT/repo/components/metal/plugin"
B="$ROOT/xnu-12377-hakios-deps/build/mesa"
SRC="$B/mesa-25.0.7"
BLD="$B/build-agx-arm64e"
CC="$ROOT/xnu-12377-hakios-deps/host/bin/xnu-clang"
CXX="$ROOT/xnu-12377-hakios-deps/host/bin/xnu-clang++"
SDK="$ROOT/sdk/ios_sdk"
CXXINC="$(xcrun --sdk macosx --show-sdk-path)/usr/include/c++/v1"
MACFW="$(xcrun --sdk macosx --show-sdk-path)/System/Library/Frameworks"
OBJ="/tmp/hm_agx_obj"
OUT="${1:-$ROOT/ios27/obj/HakiosMetal}"

mkdir -p "$OBJ" "$(dirname "$OUT")"

echo "[1/4] Compiling Objective-C Metal plugin (HakiosMetalCA.m + ca_paths.c)..."
"$CC" -arch arm64e -isysroot "$SDK" -iframework "$MACFW" -I"$ROOT/sdk_fix" -O1 -mios-version-min=16.0 \
  -I"$M/include" -I"$M/plugin" -c "$M/plugin/HakiosMetalCA.m" -o "$OBJ/HakiosMetalCA.o"
"$CC" -arch arm64e -isysroot "$SDK" -I"$ROOT/sdk_fix" -O1 -mios-version-min=16.0 \
  -I"$M/include" -I"$M/plugin" -c "$M/plugin/ca_paths.c" -o "$OBJ/ca_paths.o"

echo "[2/4] Compiling hakios-metal C++ core..."
for f in c_api.cpp command.cpp compute.cpp fake_gpu.cpp gpu.cpp iokit_transport.cpp link.cpp metallib.cpp pm4.cpp render.cpp texture.cpp; do
  "$CXX" -arch arm64e -isysroot "$SDK" -isystem "$CXXINC" -iframework "$MACFW" -I"$ROOT/sdk_fix" \
    -DHAKIOS_METAL_IOKIT -O2 -std=c++17 -Wno-invalid-constexpr -mios-version-min=16.0 -I"$M/include" \
    -c "$M/src/$f" -o "$OBJ/${f%.cpp}.o"
done

echo "[3/4] Compiling AGX shader compiler backend (AIR -> NIR -> Asahi AGX)..."
"$CXX" -arch arm64e -isysroot "$SDK" -isystem "$CXXINC" -I"$ROOT/sdk_fix" \
  -D_DARWIN_C_SOURCE -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC -DNDEBUG -DMESA_DEBUG=0 -DHAVE_FUNC_ATTRIBUTE_PACKED -O2 -std=c++17 -Wno-invalid-constexpr -mios-version-min=16.0 \
  -I"$M/include" \
  -isystem "$SRC/src" -isystem "$SRC/include" -isystem "$SRC/src/compiler" -isystem "$SRC/src/compiler/nir" \
  -isystem "$SRC/src/compiler/air" -isystem "$SRC/src/gallium/include" \
  -isystem "$BLD/src" -isystem "$BLD/src/compiler" -isystem "$BLD/src/compiler/nir" \
  -isystem "$BLD/src/asahi/genxml" \
  -c "$M/src/agx_compiler.cpp" -o "$OBJ/agx_compiler.o"

echo "[4/4] Linking, pacstripping, and ad-hoc signing $OUT..."
"$CC" -arch arm64e -isysroot "$SDK" -mios-version-min=16.0 -bundle \
  -framework Metal -lobjc -Wl,-undefined,dynamic_lookup \
  -o "$OUT" \
  "$OBJ/HakiosMetalCA.o" "$OBJ/ca_paths.o" \
  "$OBJ/c_api.o" "$OBJ/command.o" "$OBJ/compute.o" "$OBJ/fake_gpu.o" "$OBJ/gpu.o" "$OBJ/iokit_transport.o" \
  "$OBJ/link.o" "$OBJ/metallib.o" "$OBJ/pm4.o" "$OBJ/render.o" "$OBJ/texture.o" "$OBJ/agx_compiler.o" \
  "$BLD/src/compiler/air/libair.a" \
  "$BLD/src/asahi/compiler/libasahi_compiler.a" \
  "$BLD/src/asahi/layout/libasahi_layout.a" \
  "$BLD/src/compiler/nir/libnir.a" \
  "$BLD/src/compiler/libcompiler.a" \
  "$BLD/src/util/libmesa_util.a" \
  "$BLD/src/util/blake3/libblake3.a" \
  "$BLD/src/c11/impl/libmesa_util_c11.a" \
  -lc++ -lz -lm

"$ROOT/pacstrip" macho "$OUT" "$OUT.strip"
mv "$OUT.strip" "$OUT"
install_name_tool -change /System/Library/Frameworks/Metal.framework/Versions/A/Metal /System/Library/Frameworks/Metal.framework/Metal "$OUT"
ldid -S "$OUT"
BAD=$(nm -u "$OUT" | grep -E "hakios|agx|nir|air|mesa" || true)
if [ -n "$BAD" ]; then
  echo "ERROR: undefined symbols in $OUT:" >&2
  echo "$BAD" >&2
  exit 1
fi
ls -lh "$OUT"
