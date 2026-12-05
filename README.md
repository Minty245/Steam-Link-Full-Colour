# Steam Link Full Colour

Full-colour HEVC for Steam Link VR on the **Steam Frame**: colour at full resolution (4:4:4) or half resolution
(4:2:2) instead of the usual quarter (4:2:0). Red text, coloured UI and fine saturated detail stay sharp instead of
bleeding.

The Frame's hardware video decoder only handles 4:2:0 HEVC, so the extra colour travels inside a taller 4:2:0 picture
(about a third taller for 4:2:2, twice as tall for 4:4:4, 1.5x for 4:4:4 only where you look). The headset part rebuilds the full-colour picture before
SteamVR's compositor shows it. Steam Link keeps doing everything else as usual: its foveation, eye tracking,
networking, pacing and bitrate setting. It is still HEVC, encoded by Steam Link's own NVENC session.

**What you get**

- 4:4:4 or 4:2:2 colour from Steam Link's HEVC stream, switchable live.
- 4:4:4 only where you look (`444f`, new in 0.4.0): full colour in Steam Link's sharp gaze insets, Steam Link's own
  4:2:0 around them. The same colour where it counts, for a picture 1.5x tall instead of 2x.
- Colour handled the way Steam Link handles it: its colour filter and luma adjustment, so thin coloured detail keeps
  its brightness.
- Steam Link's foveation applied to the colour too (the bits still go where you look).
- A 64x64 tiled 4:4:4 layout, so each area's colour is coded at that area's own quality.
- Optional (0.4.0, all off by default): SLFC's own adaptive quantisation (cleaner flat areas, no extra encode time),
  NVENC two-pass and AQ, and two in-memory Steam Link pacing switches (faster recovery after a hitch, no encoder reset
  on a slow frame).

**Costs** (measured in Elite Dangerous, Steam Frame at 144 Hz)

- Latency: about 0.5 to 3 ms more than stock HEVC, nearly all in decoding the taller picture on the Frame (less with
  `444f`, whose picture is shorter).
- Battery: the headset rebuilds each picture on its GPU, about 12-13 W against 9-10 W for stock HEVC (measured over
  Wi-Fi; the real difference may be smaller, measurements to follow).
- The taller picture needs more bits for the same detail; a higher Steam Link bandwidth target helps.

## Requirements

- Windows 10 or 11 PC with an **NVIDIA** GPU (Steam Link encodes with NVENC; this hooks that encoder).
- SteamVR with Steam Link, and a Steam Frame.
- On the Frame: the **[Steam Link Pyrowave](https://github.com/Minty245/Pyrowave-Steam-Link)** Frame package, version
  1.1.0 or newer (1.2.0 or newer for `444f`), installed with full colour enabled. Its headset layer does the rebuilding for both projects. You do
  not need to use the Pyrowave codec itself.

## Install

**Frame:** install the Steam Link Pyrowave Frame package with full colour (`./install.sh --full-colour`, or answer
"y" in its `Install-Frame.cmd`), then reboot the Frame.

**PC:** download `SteamLinkFullColour-PC-<version>.zip` from the release page and extract it.

1. Close SteamVR.
2. If Steam Link Pyrowave's PC part is installed, turn it off: both hook the same encoder, and this driver stays
   inactive while Pyrowave's is loaded. Create an empty file `%TEMP%\slp_driver_disabled` (delete it to turn
   Pyrowave back on).
3. Double-click `Install.cmd`. It installs to `%LOCALAPPDATA%\Programs\SteamLinkFullColour` (no administrator
   rights) and registers the SteamVR driver.
4. Start SteamVR and stream to the Frame as usual.

## Settings

Copy `settings.example.txt` to `%LOCALAPPDATA%\SteamLinkFullColour\settings.txt`. Changes apply within a second.

- `mode`: `422` (default), `444`, `444f`, or `off` (Steam Link's own 4:2:0 stream). 4:4:4 needs a stream whose width and
  height are multiples of 64, with the doubled height at most 8192 (the Frame's decoder limit); otherwise
  that stream uses 4:2:2.
- `mode=444f`: 4:4:4 only in the sharp area you're looking at (Steam Link's gaze insets), with Steam Link's own
  4:2:0 around it. The picture is 1.5x tall instead of 2x, so there's less to encode, send and decode. Needs the
  Steam Link Pyrowave Frame package 1.2.0 or newer on the headset (older ones show a scrambled picture). A stream
  whose width isn't a multiple of 64, or that isn't Steam Link's usual four stacked views, uses 4:4:4.
- `luma_adjust`: `1` (default) keeps the brightness of thin coloured detail exact in 4:2:2.
- `colour_qp`: a quality offset for the colour; positive spends fewer bits on colour, negative more.

### Optional: picture quality (all off by default)

- `adaptive`: `1` turns on SLFC's own adaptive quantisation: flat areas (sky, walls, gradients) get more bits and
  busy, detailed areas fewer, where the errors are hidden. It does the job of NVENC's `aq` in a small GPU pass instead
  of inside NVENC (about 0.1 ms per frame, no extra encode time), and it keeps Steam Link's foveation (the periphery
  stays cheap). `adaptive_strength` is `0.2`–`3` (default `1.0`). Switches live. Use it instead of `aq`, not with it.
- `two_pass`: `1` turns on NVENC's two-pass rate control (quarter-resolution first pass).
- `aq`: `1` turns on NVENC's spatial adaptive quantisation; `aq_strength` is `1`–`15` (`0` = NVENC's default).
- Two-pass and AQ add encode time (more with the taller full colour picture), and apply from the next stream start.

### Optional: encoder latency experiments (0.5.0, all off by default)

At each stream start, `slfc.log` lists Steam Link's own encoder settings (`Steam Link's encoder: preset ..., tuning
...`). Compare the Enc band in Steam Link's debug graph with each option on and off.

- `preset`: `1`–`7` uses NVENC preset P1 (fastest) to P7 (best quality) instead of Steam Link's own (P2); `0` =
  Steam Link's. Applies from the next stream start.
- `tuning`: `ull` (ultra-low latency), `ll` (low latency) or `hq` instead of Steam Link's own; `0` = Steam Link's.
  Applies from the next stream start.
- `gpu_priority`: `-7`–`7`, the GPU priority of Steam Link's video work (its colour conversion and copies, and SLFC's
  packing), so it doesn't wait behind the game when the GPU is busy; `0` = leave it. Switches live. Windows may
  refuse values above 0; the log says so.
- If NVENC refuses a preset or tuning, that stream runs with Steam Link's own settings (logged).

### Optional: Steam Link pacing (all off by default)

The same features qaLink offers, so if you use qaLink, turn each one on in one place only.

- `faster_recovery`: `1` makes Steam Link's frame pacing come back 4x faster after a hitch.
- `no_slow_reset`: `1` stops Steam Link restarting its encoder (with a full keyframe) whenever handing a frame to
  NVENC takes over 10 ms. That's easier to hit with the taller full colour picture.
- These two change Steam Link's code in memory while it runs, never the file on disk. They switch live; `0` puts
  Steam Link's own code back, and so does restarting SteamVR. If a Steam Link update changes that code, the log says
  "not found" and Steam Link runs as normal.

## Uninstall

`Uninstall.cmd` in the extracted package. To switch it off without uninstalling, create an empty file
`%TEMP%\slfc_off` (read when SteamVR starts).

## Troubleshooting

- **Logs:** PC `%LOCALAPPDATA%\SteamLinkFullColour\logs\slfc.log`; headset `/tmp/slp_layer/` ("HEVC FULL COLOUR"
  lines).
- **Scrambled or striped picture:** the Frame part is missing, too old (`444f` needs 1.2.0), or full colour is not
  enabled on the headset. Set `mode=off` until it is.
- **Is an option on?** `slfc.log` repeats the settings whenever `settings.txt` changes. `adaptive` also logs
  `adaptive quantisation ready` once it runs, and the pacing switches log `[vrlink patch] ... on`.
- **Steam Link stops with "Frame N not in expected state":** a rare failure at stream start, seen when SteamVR, the
  stream and a game all start at once. Restart SteamVR. If it happens with a recent version, please open an issue
  with `slfc.log` and the time it happened.
- Other tools that hook Steam Link's encoder can conflict with this one.

## How it works

- **PC** (`pc/driver/slfc.cpp`): a SteamVR driver that hooks Steam Link's NVENC calls. For each frame it rebuilds the
  picture from Steam Link's RGB view atlas into a taller 10-bit picture with D3D11 pixel shaders, using Steam Link's
  own colour conversion, and encodes it with Steam Link's NVENC session. A small SEI marker in the stream carries the
  layout. The QP map is extended so foveation covers the colour planes. A one-time check compares its brightness
  with Steam Link's own picture and falls back to Steam Link's picture if they disagree. Codecs other than HEVC, and
  sizes the encoder refuses, pass through untouched. With `adaptive`, a small compute pass measures each block's
  detail and adds QP offsets to the same map a frame later, without waiting on the GPU. The pacing switches
  (`pc/driver/vrlink_patch.h`, shared with Steam Link Pyrowave) find their spot in Steam Link's code by byte pattern
  and change it in memory only.
- **Frame:** Steam Link Pyrowave's headset layer sees the marker, rebuilds a 10-bit full-colour image from each
  decoded picture on the GPU and hands it to vrcompositor in place of the 4:2:0 picture (`frame/decoder/unpack.comp`
  and `frame/layer/slp_emu.inc.c` in that project).

## Building

From Linux with MinGW-w64: `./build.sh` produces `dist/SteamLinkFullColour-PC-<version>.zip`.

The GitHub workflow (`.github/workflows/build.yml`) builds on every push (the package is under the run's Artifacts),
and on a published release builds the tag and attaches the package to the release.

## AI disclosure

This project was built with substantial help from AI: much of the code, the tools and the documentation were written
with Anthropic's Claude, directed by the author, who tested every build on the hardware and reviewed what went in.
Report problems through the issue tracker like any other bug.

## Credits and licence

MIT licensed (see `LICENSE`). `pc/third_party/nvenc/nvEncodeAPI.h` is NVIDIA's NVENC API header (MIT-style licence,
see the header) from FFmpeg's nv-codec-headers; `pc/third_party/openvr` is Valve's OpenVR driver header (BSD-3, see
`OPENVR_LICENSE.txt`). Not affiliated with Valve or NVIDIA.
