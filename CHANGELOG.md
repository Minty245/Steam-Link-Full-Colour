# Changelog

- **0.5.0** (unreleased): encoder latency experiments, all off by default. At each stream start the log lists Steam
  Link's own encoder settings (preset, tuning, multi-pass, lookahead, AQ, P interval, VBV). `preset` (P1-P7) and
  `tuning` (ull / ll / hq) replace Steam Link's from the next stream start, falling back to its own if NVENC refuses;
  `gpu_priority` (-7..7, live) sets the GPU priority of Steam Link's D3D11 device.
- **0.4.0** (2026-12-04): `mode=444f`: 4:4:4 only in the gaze insets, Steam Link's own 4:2:0 in the wide views; the
  picture 1.5x tall instead of 2x (layout code 4). Needs the Steam Link Pyrowave Frame package 1.2.0 or newer.
  Optional extras, all off by default: `faster_recovery` and `no_slow_reset` (live, in-memory changes to Steam Link's
  pacing; each found by a code pattern and left alone if it doesn't match), `two_pass` and `aq` / `aq_strength`
  (NVENC rate control, HEVC streams, from the next stream start), and `adaptive` / `adaptive_strength`: SLFC's own
  adaptive quantisation, detail measured per QP-map cell on the GPU and added to the QP map a frame later (no
  stall, no extra NVENC work).
- **0.3.0** (2026-11-17): first public release. Needs the Steam Link Pyrowave 1.1.0 Frame package with full colour
  on the headset.
- **0.2.5**: hold vrlink's immediate-context lock around our D3D11 work; log device loss
- **0.2.4**: shaders compiled before the stream; quieter reconfigure log
- **0.2.3**: recover from a refused packed reconfigure; log vrlink's reconfigures
- **0.2.2**: when packing isn't possible, the encoder goes back to Steam Link's size at once
- **0.2.1**: full colour only on HEVC streams; H.264 and other codecs pass through
- **0.2.0**: tiled 4:4:4 (layout 3) so reds get their own area's quality
- **0.1.2**: a refused packed encode goes back to Steam Link's own picture
- **0.1.1**: NVENC picks the HEVC level for every packed picture
- **0.1.0**: packed 4:2:2 and 4:4:4 from vrlink's RGB atlas
- **0.0.2**: raise the HEVC level for tall pictures; refuse per size, not per stream
- **0.0.1** (phase 0): tall-picture test driver
