#!/bin/sh
# Steam Link Full Colour: build the PC package (cross-compiled with MinGW-w64) into dist/.
set -e
cd "$(dirname "$0")"
VERSION=${VERSION:-$(cat VERSION)}   # the workflow sets it from the release tag
OUT=dist/SteamLinkFullColour-PC-$VERSION
rm -rf "$OUT" "$OUT.zip"
mkdir -p "$OUT/driver/slfc/bin/win64"
x86_64-w64-mingw32-g++ -std=c++17 -O2 -shared -static -static-libgcc -static-libstdc++ \
    -Ipc/third_party/nvenc -Ipc/third_party/openvr -Wall -Wno-unknown-pragmas \
    -DSLFC_VERSION=\"$VERSION\" pc/driver/slfc.cpp -o "$OUT/driver/slfc/bin/win64/driver_slfc.dll" -luuid -lpsapi
cp pc/driver/driver.vrdrivermanifest "$OUT/driver/slfc/"
for f in Install.ps1 Uninstall.ps1 Install.cmd Uninstall.cmd README.txt settings.example.txt; do
    sed 's/\r*$/\r/' "installer/$f" > "$OUT/$f"   # CRLF for Windows
done
cp VERSION "$OUT/"
cp pc/third_party/openvr/OPENVR_LICENSE.txt "$OUT/"
(cd dist && zip -qr "SteamLinkFullColour-PC-$VERSION.zip" "SteamLinkFullColour-PC-$VERSION")
echo "built dist/SteamLinkFullColour-PC-$VERSION.zip"
