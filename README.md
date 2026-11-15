# Steam Link Full Colour

Full-colour HEVC for Steam Link VR on the Steam Frame. The Frame's hardware decoder only decodes 4:2:0 HEVC
(probe: Steam Link Pyrowave's `frame/tools/hevc_probe`, 2026-11-15), so the extra colour samples travel inside a
taller 4:2:0 picture: about 1/3 taller for 4:2:2, twice as tall for 4:4:4. A layer on the headset rebuilds the
full-colour picture for vrcompositor.

Separate from Steam Link Pyrowave, but it reuses its pieces: the SteamVR driver shim and NVENC hooking
(PC), the installer's SteamVR lookup, and later the Frame layer's full-colour handover to vrcompositor. The two
must not run at the same time: this driver stays inactive while Pyrowave's backend is loaded.

## Phases
0. **Tall-picture test** (now, PC only): the HEVC picture is made a third taller, with vrlink's own picture on
   top and black below. Does the Frame still show it correctly?
1. Packed 4:2:2 from the RGB atlas on the PC; unpacked by a Frame layer into the full-colour image.
2. Packed 4:4:4 as an option; settings; installer polish.

## Build
`./build.sh` (MinGW-w64 cross-compile) -> `dist/SteamLinkFullColour-PC-<version>.zip`.

## Licences
MIT. `pc/third_party/nvenc/nvEncodeAPI.h`: NVIDIA (MIT-style, see header). `pc/third_party/openvr`: Valve
(BSD-3, OPENVR_LICENSE.txt).
