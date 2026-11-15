Steam Link Full Colour - phase 0 (tall-picture test)

What it does: makes Steam Link's HEVC picture a third taller (768x3072 -> 768x4096 at your settings). Steam Link's
own picture is in the top part, the rest is black. Nothing is installed on the headset.

Test:
 1. Close SteamVR.
 2. Turn Steam Link Pyrowave off: create an empty file %TEMP%\slp_driver_disabled (delete it later to turn
    Pyrowave back on). Both hook the same encoder, so only one may run.
 3. Run Install.cmd.
 4. Start SteamVR and stream to the Frame as usual (HEVC).
 5. Look: is the picture normal? Stretched or squashed vertically? Is a black band visible anywhere? Does the
    stream start at all?
 6. Send %LOCALAPPDATA%\SteamLinkFullColour\logs\slfc.log.

Undo: Uninstall.cmd (or create %TEMP%\slfc_off to turn it off without uninstalling).
