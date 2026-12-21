# NickelWarmth

A small plugin for the Kobo Clara BW that adds two things to the reading screen:

1. **Warmth swipe.** Swipe up or down along the **right edge** of the page to change the front light's colour temperature. Swipe up for warmer, down for cooler. The top-centre chapter title shows `Warmth: NN%` while you swipe, in the same place where Kobo shows `Brightness: NN%` for the left-edge brightness swipe.
2. **Quick dark mode.** **Hold two fingers still on the page for about 0.7 seconds** to toggle dark mode on or off. Moving the fingers (pinch, swipe), a short two-finger tap, or touching a menu does nothing.

No settings, no config files, no extra menu entries. Nothing is written to your book storage while you read.

## Status and compatibility

| Device | Firmware | Status |
| --- | --- | --- |
| Kobo Clara BW **P365** | 4.46.23852 | Tested on a real device. Both features work. |
| Kobo Clara BW N365 / N365B | any | Not tested. Expected to work (same screen and light), but the touch hardware may differ. |
| Kobo Clara Colour N367 / N367B | any | Not tested. Same size and light, different screen and firmware build. |
| Any other Kobo | any | Not supported. Screen geometry is tuned for the 1072x1448 Clara screen. |

Other firmware versions: the plugin hooks and calls private Nickel functions, which can change between firmware releases. If a required function is missing, the plugin switches the affected feature off and does nothing else. It has only been checked against symbol tables from firmware 4.44 and tested on 4.46.23852. A firmware update can disable it. Reinstall the same `KoboRoot.tgz` afterwards, or check this page for a newer release.

If you try it on another model or firmware, please report what happened (see "Reporting results").

**Use at your own risk.** This is an unofficial modification to the device software, provided without warranty. Back up your device (copy the whole drive, including the hidden `.kobo` folder) before installing.

## Install

1. Connect the Kobo to your computer by USB.
2. Copy `KoboRoot.tgz` into the hidden `.kobo` folder on the device. On macOS press `Cmd+Shift+.` in Finder to show hidden folders.
3. **Eject the device properly** (Finder eject button, or "Safely remove hardware" on Windows). Wait until the drive disappears before unplugging.
4. The Kobo restarts and installs the update. Do not touch it until the home screen appears.
5. Open a book and try the gestures.

## Uninstall

1. Connect the Kobo by USB.
2. In the root of the device drive (the top-level folder that contains `.kobo`), create an **empty file** named exactly `nickelwarmth_uninstall` (no extension).
3. Eject properly and unplug.
4. **Restart the Kobo** (power it off and on again). Creating the file does nothing by itself: it is only checked while the device boots.
5. On that boot the plugin removes itself and deletes the flag file.

If you create `nickelwarmth_uninstall` and then change your mind, delete the file before the next restart.

## If something goes wrong

* **Plugin crashes on startup.** NickelHook's failsafe renames the plugin file on the next boot if Nickel did not start properly within 30 seconds, so the device boots normally without it.
* **A gesture does nothing.** Your firmware may not match. The plugin switches a feature off when it cannot find the Nickel function it needs. See "Status and compatibility".
* **Light at an odd warmth.** Swipe again, or restart the Kobo: the light returns to the last value Nickel saved.
* **Still stuck.** Uninstall as above.

## Known limitations

* **The warmth setting is not saved across reboots.** Nickel only stores the colour temperature when its own brightness panel is closed, and this plugin does not touch that setting on purpose. After a restart the light returns to the last value Nickel saved. Swipe once to set it again.
* The two-finger hold may conflict with Kobo's own pinch-to-zoom font size gesture if that feature is enabled in your reading settings. The author tested with pinch-to-zoom turned off, so this combination is untested.
* Only works in the reading view. It is not active on the home screen, library or other screens.
* Active strip: 110 px wide at the right edge, excluding 110 px at the top (Kobo's recent-books swipe) and 60 px at the bottom. A stroke covering about 80% of the screen height sweeps the whole range.

## How it works

* It only **watches** touch events (a Qt event filter that never consumes events).
* A mostly-vertical swipe that starts on the page inside the right-edge strip counts as a warmth gesture. The temperature is set with Nickel's own `FrontLight::setTemperature()`, the function Nickel's bedtime mode uses.
* Normally Nickel opens the reading menu on this kind of swipe (`ReadingView::processSwipe`). That function first asks `BrightnessEventFilter::isBrightnessGestureStarted()`. The plugin hooks that single query and answers "yes" while a warmth gesture is in progress, so no menu opens.
* The `Warmth: NN%` text reuses Nickel's brightness-header signal. About one second after you lift your finger, Nickel's own `timeout()` signal puts the chapter title back.
* The dark mode toggle uses the technique from NickelMenu's `dark_mode` action: it creates a temporary `Settings` object, retypes it as `ReadingSettings`, calls `getDarkMode()` and `setDarkMode()`, then sends a show event to the reading view so it repaints.
* All libnickel symbol lookups are optional. Missing symbols turn a feature off instead of failing.
* Diagnostics go to syslog only. The plugin never writes to the user partition (`/mnt/onboard`).

Tunables are `#define`s near the top of `src/nickelwarmth.cc` (`NW_STRIP_PX`, `NW_TWO_HOLD_MS`, `NW_TWO_SLOP_PX` and others).

## Build from source

The easiest way is GitHub Actions: fork or copy this repository and the workflow in `.github/workflows/build.yml` builds `KoboRoot.tgz` with the [NickelTC](https://github.com/pgaskin/NickelTC) Docker image and uploads it as a build artifact.

To build locally with the same image:

```sh
docker run --rm -v "$PWD":/src -w /src ghcr.io/pgaskin/nickeltc:1.0 make all koboroot
```

`NickelHook/` is a pinned copy of upstream (see `NickelHook/PINNED_COMMIT.txt`).

## Reporting results

When you report a test, please include: Kobo model number (Settings > About), firmware version, whether the swipe works, whether the two-finger hold works, and whether anything misbehaved.

## License and credits

NickelWarmth is released under the MIT License, see `LICENSE`.

* **[NickelHook](https://github.com/pgaskin/NickelHook)** by Patrick Gaskin (MIT) provides the plugin loading, hooking, failsafe and uninstall mechanism. A pinned copy is included in `NickelHook/`.
* **[NickelMenu](https://github.com/pgaskin/NickelMenu)** by Patrick Gaskin (MIT). The dark mode toggle is adapted from its `dark_mode` setting action.
* **[NickelTC](https://github.com/pgaskin/NickelTC)** by Patrick Gaskin provides the cross-compile toolchain.

Third-party licence texts are in `THIRD_PARTY_NOTICES.md`.

This is an independent project. It is not affiliated with or endorsed by Rakuten Kobo Inc. "Kobo" is a trademark of its owner.
