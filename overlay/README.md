# Bloodframe Overlay (APK)

An Android app that does what Lossless Scaling does on a desktop: puts frame generation around a game
**without touching the game's code or process**. It captures the chosen app with MediaProjection, runs
each captured frame through the experimental **MAKO-FG backend** of `libbloodframe.so`, and draws the
real and generated frames into a fullscreen, non-touchable overlay at the display's refresh rate.

It is not a Vulkan layer and it does not inject, hook or modify the captured app. The app under the
overlay keeps rendering and keeps receiving touch input; the overlay only replaces what you see.

## Requirements

- **Android 12 (API 31) or newer to generate frames.** Android 14+ uses the API 34 *single-app*
  capture. Android 12-13 can only capture the whole screen, so the overlay marks its own layer with
  SurfaceFlinger's `SKIP_SCREENSHOT` flag (hidden `SurfaceControl.Transaction#setSkipScreenshot`,
  added in Android 12); the capture then sees the app underneath instead of the overlay. Android 13
  marks that call, `ViewRootImpl#getSurfaceControl` and even `VMRuntime#setHiddenApiExemptions` as
  *blocked* non-SDK members for an app targeting 34, so the app looks them up from a native thread
  with no Java frames instead of widening exemptions (see *How it works*). If a device refuses that
  too, the service stops with the reason instead of feeding the overlay back into itself. The APK
  installs on Android 10+ (minSdk 29); on Android 10-11 it opens and explains that generation needs
  12+.
- A Vulkan driver on which the MAKO-FG backend runs (the same requirement as the library; see
  `docs/MAKO_FG_ANDROID.md`).
- "Display over other apps" permission, screen-capture consent, and a one-time download of the
  external MAKO-FG V1.24 model (CC BY-NC 4.0, non-commercial; it is never bundled in the APK).
- A display that can run faster than the game, otherwise there are no vsyncs to put generated frames
  into (a 60 Hz panel cannot show more than 60 frames/s). The service asks for the fastest display
  mode at the current resolution.

## Using it

1. Install the APK and open **Bloodframe Overlay**.
2. *Allow drawing over other apps* — grant it in Settings.
3. *Download MAKO-FG model* — fetches the pinned Hugging Face revision from `assets/release.json`,
   checks every SHA-256, keeps the licence. Stored under the app's private files.
4. Pick the target app in the list and 2x, 3x or 4x.
5. *Start frame generation*. On Android 14+ choose **A single app** and pick the same app; on
   Android 12-13 the system dialog captures the whole screen (the overlay excludes itself). The
   selected app is brought to the front automatically once capture starts.

The overlay publishes an empty touchable region on its root surface, so scrolling, taps and gestures
pass through it to the game underneath; `FLAG_NOT_TOUCHABLE` is only a fallback when the hidden
`setTouchableRegion` call is unavailable. To stop, use the app's *Stop* button or the **Stop** action
on the ongoing notification.

## How it works

- `OverlayService` starts a media-projection foreground service, creates an `ImageReader` in RGBA8,
  and a `VirtualDisplay` (flags=0) over the capture token. On Android 14+ the token comes from
  `MediaProjectionConfig.createConfigForUserChoice()` (single-app); on Android 12-13 it is the
  whole-screen token.
- Every captured `HardwareBuffer` goes to `libbhoverlay.so` (`Native.onCapture`); only the newest one
  is kept.
- The overlay is a `TextureView` in a `TYPE_APPLICATION_OVERLAY` window. Before it is added, the
  service sets the hidden `PRIVATE_FLAG_FORCE_HARDWARE_ACCELERATED` on the window params (a service
  window is not accelerated by default, and an accelerated TextureView is what draws at all). Once
  the window is attached it marks the window's root `SurfaceControl` with the hidden
  `SurfaceControl.Transaction#setSkipScreenshot(surface, true)`. SurfaceFlinger still draws it on the
  physical display but skips that layer and its children when composing the MediaProjection
  VirtualDisplay. Android 12-13 have no `PRIVATE_FLAG_EXCLUDE_FROM_SCREEN_CAPTURE` (0x80000 is a
  system flag there), and Android 13's non-SDK list marks `ViewRootImpl#getSurfaceControl`,
  `SurfaceControl$Transaction#setSkipScreenshot` and `VMRuntime#setHiddenApiExemptions` as blocked.
  ART allows a lookup only when the first stack frame that is not framework code is not the app's,
  so `libbhoverlay.so` performs those lookups on a short-lived thread it attaches to the VM itself:
  with no app frame on the stack they are allowed (the ChickenHook/RestrictionBypass mechanism,
  documented for API 31-33), and the `Method` handed back to Java is invoked without a second
  check. That is why the overlay no longer needs a process-wide exemption or a patched runtime. If a
  device refuses the lookup as well, the service stops with the reason instead of feeding the
  overlay into its own capture.
  A TextureView is used rather than a SurfaceView because a child SurfaceView surface would not
  inherit the window's exclusion flag.
- The JNI engine (`src/main/cpp/overlay_jni.cpp`) `dlopen`s `libbloodframe.so`, initializes
  `bb_lsfg_init_v2` with `BB_LSFG_BACKEND_MAKO_EXPERIMENTAL` on the host's own Vulkan driver, and
  allocates the two input and N output `AHardwareBuffer`s with the usage the library reports. The
  output usage includes `AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER` (Vulkan associates it with storage
  images), which `AHardwareBuffer` only allows with `AHARDWAREBUFFER_FORMAT_BLOB`; v7 clears that bit
  and allocates the RGBA8 outputs as tiled sampled/color images, which the driver imports for the
  storage usage. Every rejected combination is logged with its allocator status.
- The overlay window also sets `PRIVATE_FLAG_FORCE_HARDWARE_ACCELERATED` (1 << 1, the flag AOSP's
  own `OverlayDisplayWindow` uses). A window added by a service is not hardware accelerated by
  default, and a `TextureView` without a hardware layer draws nothing — the overlay stayed black
  while frames were produced, which is what generation looked like on the AYN Thor (Android 13).
- Whenever the `TextureView`'s surface is created, re-created or resized (a 120 Hz mode switch, a
  rotation, the second display), the engine tears down its EGL display/surface/context and rebuilds
  them for the new `ANativeWindow`, instead of swapping into the released one.
- Failures are reported instead of crashing silently: C++ exceptions from the library are caught,
  `Native.lastError()` is shown on the setup screen, and uncaught Java exceptions are written to
  `last-crash.txt` and shown there after a restart.
- The render thread copies each captured frame into the alternating input buffer with GLES
  (`eglGetNativeClientBufferANDROID` + `eglCreateImageKHR`), calls `bb_lsfg_present` and
  `bb_lsfg_wait`, then queues the generated outputs followed by the real frame, spaced evenly over
  the capture interval and drawn one per vsync into the overlay's `TextureView` surface. The
  generated frames interpolate between the previous and the current capture, so they have to be
  shown *before* the current frame; the reverse order steps time backwards every interval, which
  looks like a rippling water effect and makes the picture appear frozen. A batch whose
  `bb_lsfg_wait` fails is dropped rather than displayed half-written.

## Building

The app builds without Gradle:

```sh
# the library first (repo root)
./build-android.sh --ndk "$ANDROID_NDK_HOME" --api 30 --out out

# then the APK
./overlay/build-apk.sh --library out/lib/libbloodframe.so \
  --ndk "$ANDROID_NDK_HOME" --sdk "$ANDROID_SDK_ROOT" --jdk "$JAVA_HOME"
```

Output: `overlay/out/bloodframe-overlay.apk`, signed with a generated debug key unless `--keystore`
is passed. Needs NDK r27+, SDK platform 34 + build-tools 34, JDK 17, cmake, ninja and zip.

## Limitations

- **Android 12-13 rely on a hidden API for overlay exclusion.** Whole-screen MediaProjection records
  every visible window, including this overlay, and there is no public way to opt a window out.
  The app uses SurfaceFlinger's `SKIP_SCREENSHOT` layer flag
  (`SurfaceControl.Transaction#setSkipScreenshot`, added in Android 12) to keep the overlay out of
  the capture. Android 13 lists that call and `ViewRootImpl#getSurfaceControl` as blocked non-SDK
  members for apps targeting 34; the native-thread lookup above gets past the caller check without
  exempting or patching the rest of the process. If an OEM hardens the lookup as well, the service
  stops with the reason rather than feeding the overlay back into itself. Android 10-11 have no
  `setSkipScreenshot`, so generation needs Android 12+ there (root/system-privileged capture is the
  fallback).
- **Not tested on a device by the release build.** The capture → AHB → MAKO → GL path compiles, but
  the app has not been run on hardware by the person who built it; expect the first device run to
  need fixes (the vertical orientation of the overlay is one known thing: `kFlipDisplay` in
  `overlay_jni.cpp`). v6's Thor fixes (forced window acceleration, EGL rebuild on surface change,
  crash log) are code-level; they have not been confirmed on an AYN Thor here. If it still fails,
  the setup screen's status line and `last-crash.txt` plus `adb logcat -s bhoverlay` are what say
  why.
- One frame of extra latency: you see the captured frame, not the game's own swapchain.
- No cross-API fence between Vulkan and GL is explicit; it relies on the driver's implicit
  synchronization for `AHardwareBuffer`s.
- MAKO-FG itself is experimental: scene cuts, HUDs, repeated textures and fast motion can artifact
  (`docs/MAKO_FG_ANDROID.md`).
- The app re-times what it captures; it cannot invent frames for content that never updates.
