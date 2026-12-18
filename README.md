# NickelWarmth v0 (observe-only)

Diagnostic build for a future "right-edge swipe = warm light" mod for Kobo Clara BW.
It never changes any setting. It logs edge swipes and does a one-time read-only look at
the backlight sysfs entries, writing to KOBOeReader/.adds/nickelwarmth/log.txt.

Safety: NickelHook failsafe (30 s) + own boot guard (3 unstable starts -> self-disable).
Uninstall: delete KOBOeReader/.adds/nickelwarmth/uninstall and reboot,
or create an empty file named uninstall-now in that folder and reboot.
Disable without uninstalling: create an empty file named "disable" in that folder.

Build: GitHub Actions (.github/workflows/build.yml) using the NickelTC docker image.
NickelHook/ is a pinned copy (see PINNED_COMMIT.txt).
