# Changelog

Versions follow [semantic versioning](https://semver.org). The firmware version is set in
`include/version.h` and shown on the Settings tab, the web setup page and the boot log.

## [1.0.0] - 2026-11-28
First release.
- Home: 3D G-code preview of the current print (downloaded from the printer's SD card over FTPS),
  progress, layers, time remaining, temperatures, fan, speed, light, pause/resume/stop.
- Camera tab: live P1S chamber camera, full-screen on tap, streams only while visible.
- Control: temperatures and presets, fans, light, speed profile, XY/Z jog, home, extrude/retract.
- Filament: AMS and external spool status, load/unload, AMS retry.
- Settings: connection info, brightness, camera switch, HMS messages, restart.
- Web setup page, SD card config import, SSDP printer discovery, OTA updates.
- Double-buffered display, TLS memory in PSRAM.
- Default brightness 100%.
