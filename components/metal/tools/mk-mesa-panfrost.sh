#!/bin/bash
# Mesa main's panfrost for the klimt (Mali-G925) Darwin userland: hakios_pan_test, a Gallium test of the
# GPU through the kernel's HakiosMali service (tools/mesa/darwin-drm-mali stands in for libdrm).
#
#   MESA=~/Desktop/mesa-main   a Mesa checkout; the pinned commit the patch was made against is MESA_REV
#   DARWIN_SDK=...             the iPhoneOS 16.5 SDK
#   B=build/mesa-panfrost      where it is built; out: $B/hakios_pan_test (signed)
#
# Needs on this machine: clang/lld, llvm, libclc, spirv-llvm-translator, spirv-headers, spirv-tools,
# glslang, ldid; meson, ninja, mako, pyyaml, packaging (a venv is made in $B).
set -e
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
MESA=${MESA:-$HOME/Desktop/mesa-main}
MESA_REV=de38dabcce224dfcdd5454e130580b038a799b03
B=${B:-$ROOT/build/mesa-panfrost}
SDK=${DARWIN_SDK:?set DARWIN_SDK to the iPhoneOS 16.5 SDK}
LDID=${LDID:-$(command -v ldid)}

mkdir -p "$B/tools"
if [ ! -x "$B/venv/bin/meson" ]; then
	python3 -m venv "$B/venv"
	"$B/venv/bin/pip" -q install meson ninja mako pyyaml packaging
fi
export PATH=$B/tools:$B/venv/bin:$PATH

if [ ! -d "$B/src" ]; then
	git -C "$MESA" archive --format=tar "$MESA_REV" | { mkdir -p "$B/src" && tar -x -C "$B/src"; }
	git -C "$B/src" init -q
	git -C "$B/src" apply "$HERE/mesa-panfrost/darwin.patch"
fi
rm -rf "$B/src/src/darwin-drm-mali"
cp -r "$HERE/mesa/darwin-drm-mali" "$B/src/src/darwin-drm-mali"

# 1. Mesa's build-time compilers, native: mesa_clc, vtn_bindgen2, panfrost_compile
if [ ! -x "$B/tools/panfrost_compile" ]; then
	meson setup "$B/host" "$B/src" --buildtype=release -Dplatforms= -Dgallium-drivers= -Dvulkan-drivers= \
		-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
		-Dllvm=enabled -Dmesa-clc=enabled -Dinstall-mesa-clc=true -Dprecomp-compiler=enabled \
		-Dinstall-precomp-compiler=true -Dtools=panfrost -Dpanfrost-rust=false -Dvideo-codecs= \
		-Dxmlconfig=disabled -Dexpat=disabled -Dvalgrind=disabled -Dlibunwind=disabled
	ninja -C "$B/host" src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 src/panfrost/clc/panfrost_compile
	cp "$B/host/src/compiler/clc/mesa_clc" "$B/host/src/compiler/spirv/vtn_bindgen2" \
		"$B/host/src/panfrost/clc/panfrost_compile" "$B/tools/"
fi

# 2. panfrost for arm64 iOS 16
cat > "$B/cross.ini" <<INI
[binaries]
c = ['clang', '-target', 'arm64-apple-ios16.0', '-isysroot', '$SDK']
cpp = ['clang++', '-target', 'arm64-apple-ios16.0', '-isysroot', '$SDK', '-stdlib=libc++']
objc = ['clang', '-target', 'arm64-apple-ios16.0', '-isysroot', '$SDK']
ar = 'llvm-ar'
ranlib = 'llvm-ranlib'
strip = 'llvm-strip'
pkg-config = 'false'
[built-in options]
c_link_args = ['-fuse-ld=lld', '-Wl,-fixup_chains']
cpp_link_args = ['-fuse-ld=lld', '-Wl,-fixup_chains']
objc_link_args = ['-fuse-ld=lld', '-Wl,-fixup_chains']
[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
[properties]
needs_exe_wrapper = true
INI
[ -f "$B/build/build.ninja" ] || meson setup "$B/build" "$B/src" --cross-file "$B/cross.ini" --wrap-mode=nofallback \
	--buildtype=release -Db_ndebug=true -Dplatforms= -Dgallium-drivers=panfrost -Dpanfrost-rust=false \
	-Dvulkan-drivers= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=disabled -Dmesa-clc=system \
	-Dprecomp-compiler=system -Dgles1=disabled -Dgles2=disabled -Dopengl=false -Dzstd=disabled \
	-Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
	-Dglvnd=disabled -Dvideo-codecs= -Dtools= -Dgallium-va=disabled -Dlmsensors=disabled -Dbuild-tests=false
ninja -C "$B/build" src/gallium/drivers/panfrost/hakios_pan_test
llvm-strip -x -o "$B/hakios_pan_test" "$B/build/src/gallium/drivers/panfrost/hakios_pan_test"
"$LDID" -S "$B/hakios_pan_test"
echo "mk-mesa-panfrost.sh: $B/hakios_pan_test ($(stat -c %s "$B/hakios_pan_test") bytes)"
