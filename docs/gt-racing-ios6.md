# GT Racing on iPhone 5

This checkout uses the iPhone5,1 (N41AP) device profile. The tested firmware is iOS 6.1.4, build 10B350. The game is GT Racing 1.5.6, bundle ID `com.gameloft.GTRacing`. Its executable contains ARMv6 and ARMv7 slices. The emulator selects ARMv7 for this device.

## Build and run

From this checkout, build the desktop emulator with SDL2, Vulkan and FFmpeg available to CMake.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DILEMU_ENABLE_IPO=OFF
cmake --build build --target ilemu -j4
tools/run_gt_racing.sh
```

The launch script reuses the installed game and the saved writable layer under `.cache-mem/n41-ios6.1.4`. It opens an SDL window with native touch input and enables terminal commands. At the lock screen, slide the handle to the right. On the second Home Screen page, tap **GT Racing** beside **Utilities**. The normal launch uses the default SDL audio device.

On the first game launch, dismiss the system push notification alert if it appears. Select an empty profile, tap the name field, enter a name on the firmware keyboard, tap **Return**, and confirm with **Accept**. The game saves the new profile in its `Documents` directory. For the tested race, choose **Arcade** → **Ready** → **Start** and tap the starting grid. Press and hold the accelerator in the lower-right corner. **Options** → **Controls** allows steering to be configured on a host without a motion sensor.

## Display and native controls

SpringBoard selects the interface orientation on the device. When leaving a race, press Home to return to the portrait Home Screen, then tap the game icon to return to the landscape pause menu. The pause menu shows the system status bar. Tap **Resume** to hide it and restore the full racing HUD. The same transition occurs after pausing with the in-game button. The SDL window and touch mapping follow the orientation reported by the firmware.

The game supplies its EAGL drawable to QuartzCore. BackBoard submits the game and system UI layers to IOMobileFramebuffer, including the push notification alert, profile keyboard and pause-menu status bar.

## Firmware and installation

The existing base image is `../Project_5C_6/iphone5c-ios6-tool/runtime/firmware/6.1.4/firmware/source-rootfs.hfs` relative to the checkout. The HFS mount is read-only. Game files, preferences, and saves live in the writable layer. Keep that layer with the same image when remounting.

For a fresh setup on another machine, set `ILEMU_HFS_IMAGE` to the existing HFS image and provide `hfsfuse` and `fuse-overlayfs` on PATH, or set `HFSFUSE` and `FUSE_OVERLAYFS` to their executable paths. From the independent checkout, mount the image and install the supplied IPA once with the workspace installer.

```sh
workspace=../Project_iLEmu
rootfs=$(tools/mount_ios6_rootfs.sh "$ILEMU_HFS_IMAGE")
"$workspace/tools/install_ipa.sh" "$rootfs" \
    "$workspace/applications/GT Racing iOSIPA.CN.ipa"
```

The saved session uses the stock Setup Assistant completion preferences in the mobile user's `com.apple.purplebuddy.plist` (`SetupVersion` integer 3, `SetupDone`, `SetupFinishedAllSteps` and `AssistantPresented` true). SpringBoard reads these alongside Lockdown activation state. The desktop launcher requests activated state.

## Compatibility fixes exercised by the game

| Module | Observed behavior and implementation |
| --- | --- |
| OpenGL ES 1.1 and Vulkan | GT Racing uses PVRTC textures, texture environment combiners and normal arrays. Correct block decoding and upload alignment restore menu atlases. Preserving winding across the near plane restores road geometry. |
| EAGL and GraphicsServices | When QuartzCore temporarily exhausts its IOSurfaces, the game keeps its native drawable and reacquires a buffer. The firmware can composite a keyboard or alert over the game. Native keyboard events carry the text flags at their firmware-defined offset. |
| Display | SpringBoard publishes its interface orientation to BackBoard on Home and app reactivation. The desktop window and pointer coordinates use that orientation for the completed frame. |
| VideoToolbox | The stock H264H4 plug-in uses the VXD390 decoder. The emulated device decodes H.264 into native CoreVideo pixel buffers, preserves output during realtime playback, and completes delayed frames when VideoToolbox drains the session. |
| CoreAudio and IOKit | The native HAL enumerates the speaker feedback and duplex Voice streams, including multi-selector controls. Stopping an IOProc allows an in-flight guest callback to release the native audio lock. |
| OpenAL | GT Racing requeued completed sound-effect buffers after a zero-byte upload failed at end-of-file. For the tested ARMv7 executable UUID, an in-memory guard lets the native source drain after the last samples. OpenAL still handles the original audio buffers and queue. |

## Audio verification

To record just the emulator, make a dedicated PulseAudio sink and select its display name in SDL before starting the app. The SDL device name and the PulseAudio monitor name are different.

```sh
module=$(pactl load-module module-null-sink sink_name=ilemu_gtracing_test \
    sink_properties=device.description=iLEmu-GTRacing-validation)
SDL_AUDIODRIVER=pulseaudio SDL_AUDIO_DEVICE_NAME=iLEmu-GTRacing-validation \
    tools/run_gt_racing.sh
```

In a second terminal, start the recording before tapping the game icon. The menu, movie and race share one device. Their sounds can be identified separately by comparing short excerpts with original assets in the IPA. For example, `--start` below is the offset into the recording.

```sh
IPA="../Project_iLEmu/applications/GT Racing iOSIPA.CN.ipa"
ffmpeg -f pulse -i ilemu_gtracing_test.monitor -t 180 -ac 2 -ar 44100 capture.wav
tools/verify_gt_racing_audio.py "$IPA" capture.wav gameloft_960x640.mov \
    --start 0 --duration 180 --step 1 --window .5
```

After the recording and emulator have exited, run `pactl unload-module "$module"` in the terminal that created the sink.

In the validated iOS 6.1.4 run, the intro decoder returned all 1,157 frames and the original mediaserverd continued into the race. The isolated recording matched three stereo ADPCM assets:

| Game state | Filename in the tested IPA |
| --- | --- |
| Main menu | `QYUTVWK0VWNNEZ.ba6` |
| Arcade selection | `QYUTSIWUK0C4MPTABUC4EZ.ba6` |
| France Raceway | `QYUTHIK0ROUTHIREROUTA1AA.ba6` |

The game can choose a different track on subsequent launches. The verbose VFS log identifies the file it opened. The race track above matched with correlation 0.996–1.000 before the start and remained identifiable under the louder driving sounds after accelerating.

In a separate run, **Options** → **Back** played the original menu effect once. The race countdown sources also reached OpenAL's stopped state after their last buffers played. The previously repeating menu effect and countdown were absent from the subsequent gameplay recording. The menu and race music still matched the original IPA assets.
