// BootManager.h -- post-initlaization boot flow for LG webOS.
//
// Runs before the game starts. It decides where the game data (assets.pak)
// comes from, shows a full-screen status panel on the TV, and only returns
// when either an assets.pak is ready or the user quits:
//
//   1. Source selection. If a USB drive is detected under /tmp/usb/s*
//      (webOS mounts SD/USB here), the user chooses "USB" or "Internal".
//      Otherwise Internal is used directly.
//   2. Waiting for assets.pak. If the chosen source has no assets.pak yet, a
//      small HTTP server (started on an ephemeral port) lets the user drop
//      assets.pak in a browser, and the screen shows "waiting for an
//      assets.pak" with [Restart] and [Quit] buttons. Restart re-scans and
//      applies the new file; Quit shuts the app down.
//
// Drawing is plain OpenGL ES 1.x with an embedded 5x7 bitmap font: the game
// fonts live inside assets.pak, which is exactly what this screen waits for,
// so the panel cannot depend on them.
//
// The GL context and window are provided by webos::initialize() and must stay
// current for the whole session.
#pragma once

namespace webos
{

// Runs the boot flow. Returns true when the game should start (an assets.pak
// is mounted from the chosen source), false when the user quit.
bool bootManagerRun();

// Selects an assets.pak next to the executable (the "internal" option) or on
// a detected USB drive, and mounts it via AssetPak. Returns true on success.
bool bootManagerMountAssets();

} // namespace webos