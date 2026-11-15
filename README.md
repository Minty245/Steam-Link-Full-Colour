# Steam Link Full Colour

Full-colour HEVC for Steam Link VR on the Steam Frame. The Frame's hardware decoder only decodes 4:2:0 HEVC
(probe: Steam Link Pyrowave's `frame/tools/hevc_probe`, 2026-11-15), so the extra colour samples travel inside a
taller 4:2:0 picture: about 1/3 taller for 4:2:2, twice as tall for 4:4:4. A layer on the headset rebuilds the
full-colour picture for vrcompositor.

Separate from Steam Link Pyrowave, but it reuses its pieces: the SteamVR driver shim and NVENC hooking
(PC), the installer's SteamVR lookup, and later the Frame layer's full-colour handover to vrcompositor. The two
must not run at the same time: this driver stays inactive while Pyrowave's backend is loaded.

## How it works
- **PC** (`pc/driver/slfc.cpp`, SteamVR driver "slfc"): hooks vrlink's NVENC session like Steam Link Pyrowave's
  backend. Each picture is rebuilt from vrlink's RGB atlas into a taller P010 picture (pixel shaders in the driver's
  own D3D11 context state) and encoded by vrlink's own NVENC session; an SEI marker carries the layout.
  - 4:2:2: picture H*4/3 tall (rounded to 16). Chroma uses Steam Link's 8-tap filter horizontally; luma adjustment
    for the headset's horizontal chroma reconstruction.
  - 4:4:4: picture 2H tall (only up to a 4096-tall stream: the Frame decodes 8192 at most).
  - The QP map is extended so Steam Link's foveation also applies to the colour planes (`colour_qp` offset).
  - A once-per-size check compares our luma with Steam Link's; a mismatch falls back to Steam Link's own picture.
- **Frame** (Steam Link Pyrowave Frame layer v7.26+): see that project's `frame/decoder/unpack.comp` and
  `frame/layer/slp_emu.inc.c` ("HEVC full colour").

## Status
- Phase 0 (0.0.1/0.0.2): a taller stream displays correctly on the Frame (tested up to 960x5120).
- 0.1.0: 4:2:2 and 4:4:4; untested on hardware. Host test of the layout (Pyrowave's `unpack_test.cpp`).

## Build
`./build.sh` (MinGW-w64 cross-compile) -> `dist/SteamLinkFullColour-PC-<version>.zip`.

## Licences
MIT. `pc/third_party/nvenc/nvEncodeAPI.h`: NVIDIA (MIT-style, see header). `pc/third_party/openvr`: Valve
(BSD-3, OPENVR_LICENSE.txt).
