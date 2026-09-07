# Recovering stale firmware image caches

Firmware can keep rendered images in its data partition after the emulator
bug that corrupted them has been fixed. Reopening a view or restarting the
emulator may reuse the same image. Check the cached pixels before changing
the renderer.

## Verified keyboard case

On iPhone3,1 with 9A334, a rootfs containing an older keyboard image cache
showed colored pixels below the letter keys in Spotlight. The base commit
`a44567fb72c501fb5c0c84240b4b07bcc2b8216b` already includes
`3b3dc8229cf36d8ee047786f1cf3f2a350596732`, which corrected a VM protection
trap that could overwrite the first pixel of a guest image. The affected
cache was generated before that correction.

The native SQLite database at
`/var/mobile/Library/Caches/com.apple.keyboards/store.db` describes the raw
images in its sibling `images` directory, including dimensions, row stride
and format. In the reproduced case, a 640 by 432 image contained exactly the
same colored pixels as the displayed keyboard.

With the executable unchanged, allowing the firmware to regenerate the
cache changed only 26 of the image's 276,480 pixels: one unwanted pixel below
each letter key. All other pixels were identical. This isolates the
remaining problem to persisted image data; another rendering adjustment is
unnecessary.

## Recovery

1. Stop every emulator using the affected rootfs. Prefer an independent
   rootfs copy for diagnosis.
2. Move the guest directory
   `/var/mobile/Library/Caches/com.apple.keyboards` outside the rootfs as a
   temporary backup. This directory holds regenerable keyboard images.
3. Boot normally in activated mode and open the native keyboard. The
   firmware recreates the database and images without replacement assets
   or image processing by the emulator.
4. Check input, candidate selection and keyboard layouts, then restart to
   check that the rebuilt cache remains correct. Remove the temporary
   backup after verification.

Preserve `/var/mobile/Library/Keyboard` and keyboard preferences; they contain
learning data and settings. No system-partition change is needed. Treat this
as recovery of a proven stale cache, rather than clearing guest caches on
every boot. If a newly generated image is still corrupt, investigate its
producer instead of repeatedly clearing it.
