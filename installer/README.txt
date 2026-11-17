Steam Link Full Colour

Full-colour HEVC for Steam Link VR on the Steam Frame: 4:2:2 (default) or 4:4:4 instead of 4:2:0. The Frame's video
decoder only does 4:2:0, so the colour travels inside a taller 4:2:0 picture and the headset rebuilds it.

Needs on the headset: the Steam Link Pyrowave Frame package, 1.1.0 or newer, installed with full colour
(./install.sh --full-colour), then a Frame reboot. Pyrowave's PC part must be OFF while this driver runs (both
hook the same encoder).

Install:
 1. Close SteamVR.
 2. Turn Pyrowave's PC part off: an empty file %TEMP%\slp_driver_disabled (delete it to turn Pyrowave back on).
 3. Run Install.cmd.
 4. Optional: copy settings.example.txt to %LOCALAPPDATA%\SteamLinkFullColour\settings.txt (mode=444 etc.).
 5. Stream to the Frame as usual (HEVC).

Logs: PC %LOCALAPPDATA%\SteamLinkFullColour\logs\slfc.log; headset: the layer's vrlink and vrcompositor logs
("HEVC FULL COLOUR" lines).
Undo: Uninstall.cmd (or %TEMP%\slfc_off to turn it off without uninstalling).
