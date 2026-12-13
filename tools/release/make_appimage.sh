#!/usr/bin/env bash
# Builds Ninja Gaiden II Recompiled as an AppImage on this machine (CachyOS),
# the same way as Mega Man 2: sdl2-compat (the SDL2 API on SDL3: native
# Wayland, SDL3's renderer and pacing) and SDL3 packed inside, so the
# AppImage plays exactly like the build you tested.
#
#   bash tools/release/make_appimage.sh            (test build: local-<commit>)
#   bash tools/release/make_appimage.sh v1.1.0     (a release)
#
# Writes NinjaGaiden2Recomp-x86_64.AppImage in the project folder (the
# AppImage Builder runs this). Runs on current rolling systems (CachyOS, Arch,
# latest Fedora), not on older ones such as Ubuntu 22.04/24.04.
# Needs your ROM as ninjagaiden2.nes in the project folder (only to build; it
# is never put in the AppImage) and:
#   sudo pacman -S --needed cmake ninja patchelf binutils curl sdl2-compat sdl3
set -euo pipefail
cd "$(dirname "$0")/../.."
version="${1:-local-$(git describe --tags --always --dirty)}"
out=NinjaGaiden2Recomp-x86_64.AppImage
build=build-appimage
app="$build/AppDir"

for t in cmake ninja patchelf strip readelf objdump curl; do
    command -v "$t" >/dev/null || { echo "missing: $t (sudo pacman -S --needed cmake ninja patchelf binutils curl)" >&2; exit 1; }
done
[ -f ninjagaiden2.nes ] || { echo "put your ROM in the project folder as ninjagaiden2.nes first" >&2; exit 1; }
for lib in /usr/lib/libSDL2-2.0.so.0 /usr/lib/libSDL3.so.0; do
    [ -e "$lib" ] || { echo "missing $lib (sudo pacman -S --needed sdl2-compat sdl3)" >&2; exit 1; }
done
[ ! -e "$out" ] || { echo "$out already exists; move it aside first." >&2; exit 1; }

cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_DISABLE_FIND_PACKAGE_Freetype=ON \
      -DNESRECOMP_GAME_VERSION="$version" -DNESRECOMP_BUILD_REVISION="$(git rev-parse HEAD)"
cmake --build "$build" --parallel

rm -rf "$app"
doc="$app/usr/share/doc/ng2recomp"
mkdir -p "$app/usr/bin" "$app/usr/lib" "$doc"
cp "$build/ng2recomp" "$app/usr/bin/"
strip "$app/usr/bin/ng2recomp"
cp -R "$build/assets" "$app/usr/bin/"
# sdl2-compat and the SDL3 it loads, side by side
cp -L /usr/lib/libSDL2-2.0.so.0 /usr/lib/libSDL3.so.0 "$app/usr/lib/"
patchelf --set-rpath '$ORIGIN' "$app/usr/lib/libSDL2-2.0.so.0"
patchelf --set-rpath '$ORIGIN/../lib' "$app/usr/bin/ng2recomp"
bash tools/release/collect_licenses.sh "$doc"
cp /usr/share/licenses/sdl3/LICENSE.txt "$doc/SDL3-LICENSE.txt" 2>/dev/null || true
cp /usr/share/licenses/sdl2-compat/LICENSE.txt "$doc/sdl2-compat-LICENSE.txt" 2>/dev/null || true
cp packaging/linux/AppRun "$app/AppRun"
cp packaging/linux/ng2recomp.desktop packaging/linux/ng2recomp.png "$app/"
ln -s ng2recomp.png "$app/.DirIcon"
echo "$version-$(git rev-parse HEAD)-$(date +%s)" > "$app/VERSION"
chmod -R a+rX "$app"          # appimagetool refuses files only you can read
chmod +x "$app/AppRun"
if find "$app" -iname '*.nes' | grep -q .; then echo "A ROM is in the package; stopping." >&2; exit 1; fi

tool="$build/appimagetool"
[ -x "$tool" ] || { curl -fsSL -o "$tool" https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage; chmod +x "$tool"; }
ARCH=x86_64 "$tool" --appimage-extract-and-run "$app" "$out"
echo
echo "Built: $(pwd)/$out ($version)"
echo "glibc needed: $(objdump -T "$app/usr/bin/ng2recomp" "$app/usr/lib/"*.so* 2>/dev/null | grep -o 'GLIBC_[0-9.]*' | sort -V | tail -1)"
