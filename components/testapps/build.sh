#!/bin/bash
# components/testapps/build.sh: the two test applications and Shaders, the OpenGL ES libraries the first one needs, the tool that puts
# them on the Home Screen, and the library that keeps the timer's digits in their place. Into $OBJ/testapps:
#   Applications/GLTest.app, Applications/MetalTest.app, Applications/Shaders.app
#   bin/appreg
#   lib/libhakios-opengl.dylib, libhakios-openglcore.dylib, libOSMesa.8.dylib, libhakios-digits.dylib
# darwin/userland/root26-darwin.sh takes them into the small image. Needs: MESA_GL, the build directory with Mesa's
# libOSMesa.8.dylib (src/gallium/frontends/hakios_osmesa) and MESA_SRC, its sources (gl.xml, exported-gl.txt);
# METAL_TOOLS, components/metal/tools of the Metal repository (air/mkmetallib.py); llvm-as.
set -euo pipefail
# shellcheck source=../../darwin/userland/env.sh
source "$(dirname "${BASH_SOURCE[0]}")/../../darwin/userland/env.sh"
A=$IOS_REPO/components/testapps
G=$IOS_REPO/components/opengl
OUT=$OBJ/testapps
W=$OUT/work
METAL_TOOLS=${METAL_TOOLS:-$IOS_REPO/components/metal/tools}
FRONT=src/gallium/frontends/hakios_osmesa
[ -f "$MESA_GL/$FRONT/libOSMesa.8.dylib" ] || { echo "no libOSMesa.8.dylib in $MESA_GL" >&2; exit 1; }
rm -rf "$OUT"
mkdir -p "$W" "$OUT/bin" "$OUT/lib"

# sign FILE NAME [ENTITLEMENTS]: FILE made arm64e without PAC and signed in place
sign() {
	pac_strip "$1"
	python3 "$IOS_REPO/tools/adhoc_sign.py" "$1" "$1.signed" "$2" ${3:+"$3"}
	mv "$1.signed" "$1"
	python3 - "$1" <<'P'
import struct, sys
b = bytearray(open(sys.argv[1], 'rb').read())
i = b.index(bytes.fromhex('fade0c02'))
b[i + 15] = 2                           # ad hoc, as the rest of the image
open(sys.argv[1], 'wb').write(b)
P
}

# --- OpenGL ES: Mesa, the tables over it, the loader
cp "$MESA_GL/$FRONT/libOSMesa.8.dylib" "$W/mesa"
"${LLVM_STRIP:-llvm-strip}" -x "$W/mesa" 2> /dev/null
"${LLVM_INSTALL_NAME_TOOL:-llvm-install-name-tool}" -id /hakios/lib/libOSMesa.8.dylib "$W/mesa" 2> /dev/null
cp "$W/mesa" "$W/libOSMesa.8.dylib"
cp "$W/mesa" "$OUT/lib/libOSMesa.8.dylib"
(cd "$US" && python3 ./mkeagl.py src/eagl_slots.txt "$MESA_SRC/src/mesa/glapi/glapi/registry/gl.xml" "$MESA_SRC/$FRONT/exported-gl.txt" \
	"$G/opengl_core.c" > "$W/eagl_gen.h")
$DYN -dynamiclib -install_name /hakios/lib/libhakios-openglcore.dylib -I"$W" -I"$G" -Wno-unused-function -Wno-unused-variable \
	-Wno-unused-parameter -Wno-deprecated-declarations -o "$OUT/lib/libhakios-openglcore.dylib" "$G/opengl_core.c" "$G/gl_osmesa.c" \
	-L"$W" -lOSMesa.8 -framework CoreFoundation -framework CoreGraphics -framework IOSurface -lobjc &
$DYN -dynamiclib -install_name /hakios/lib/libhakios-opengl.dylib -Wno-unused-parameter -o "$OUT/lib/libhakios-opengl.dylib" \
	"$G/opengl_loader.c" &
$DYN -dynamiclib -install_name /hakios/lib/libhakios-digits.dylib -o "$OUT/lib/libhakios-digits.dylib" \
	"$IOS_REPO/components/statusbar/inject_digits.c" -framework CoreFoundation -framework CoreGraphics -lobjc &

# --- the applications
for f in vertex fragment; do
	llvm-as "$A/scene_$f.ll" -o "$W/$f.bc"
done
llvm-as "$A/selftest.ll" -o "$W/selftest.bc"
python3 "$METAL_TOOLS/air/mkmetallib.py" "$W/selftest.metallib" selftest "$W/selftest.bc"
python3 "$METAL_TOOLS/air/mkmetallib.py" "$W/scene.metallib" scene_vertex=vertex "$W/vertex.bc" scene_fragment=fragment "$W/fragment.bc"
for name in scene selftest; do
	python3 - "$W/$name.metallib" "$name" > "$W/${name}_metallib.h" <<'P'
import sys
b, name = open(sys.argv[1], 'rb').read(), sys.argv[2]
print('static const unsigned char %s_metallib[] = {' % name)
for i in range(0, len(b), 24):
    print(''.join('%d,' % c for c in b[i:i + 24]))
print('};\nstatic const unsigned %s_metallib_len = %d;' % (name, len(b)))
P
done
app() {         # NAME SOURCE TITLE FRAMEWORK...
	local name=$1 source=$2 title=$3 dir=$OUT/Applications/$1.app frameworks=()
	shift 3
	for f in "$@"; do frameworks+=(-framework "$f"); done
	mkdir -p "$dir"
	sed "s/@NAME@/$name/g; s/@TITLE@/$title/g" "$A/Info.plist.in" > "$dir/Info.plist"
	python3 "$A/icon.py" "$name" "$dir"
	$DYN -fobjc-arc -I"$W" -I"$A" -o "$dir/$name" "$A/$source" -framework UIKit -framework Foundation -framework QuartzCore \
		-framework CoreGraphics "${frameworks[@]}" -lobjc
	sign "$dir/$name" "org.hakios.$name"
	printf 'APPL????' > "$dir/PkgInfo"
}
app GLTest gltest.m "OpenGL Test" OpenGLES &
app MetalTest metaltest.m "Metal Test" Metal &
app Shaders shaders.m "Shaders" Metal IOSurface CoreVideo CoreMedia VideoToolbox CoreFoundation &
$DYN -fobjc-arc -o "$OUT/bin/appreg" "$A/appreg.m" -framework Foundation -lobjc &
fail=0
for job in $(jobs -p); do wait "$job" || fail=1; done
[ $fail = 0 ] || { echo "a part did not build" >&2; exit 1; }
sign "$OUT/bin/appreg" appreg "$A/appreg.entitlements"
for f in libhakios-opengl libhakios-openglcore libOSMesa.8 libhakios-digits; do
	sign "$OUT/lib/$f.dylib" "$f.dylib"
done
rm -rf "$W"
find "$OUT" -type f -exec stat -c '%s %n' {} + | sed "s#$OUT/##"
