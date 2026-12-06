# Bloodframe Overlay (APK)

An Android app that does what Lossless Scaling does on a desktop: puts frame generation around a game
**without touching the game's code or process**. It captures the chosen app with MediaProjection, runs
each captured frame through the experimental **MAKO-FG backend** of `libbloodframe.so`, and draws the
real and generated frames into a fullscreen, non-touchable overlay at the display's refresh rate.

It is not a Vulkan layer and it does not inject, hook or modify the captured app. The app under the
overlay keeps rendering and keeps receiving touch input; the overlay only replaces what you see.

## Requirements

- **Android 14 (API 34) or newer to generate frames.** The overlay relies on the API 34 *single-app*
  screen capture; with whole-screen capture the overlay would record itself, so the app insists on
  the per-app mode. The APK itself installs on Android 10+ (minSdk 29): on older releases it opens
  and explains that it cannot run instead of failing with *"There was a problem parsing the
  package"*.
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
5. *Start frame generation*; in the system capture dialog choose **A single app** and pick the same
   app. The selected app is brought to the front automatically once capture starts.

The overlay is added with `FLAG_NOT_TOUCHABLE`, so scrolling, taps and gestures pass through it to
the game underneath. To stop, use the app's *Stop* button or the **Stop** action on the ongoing
notification.

## How it works

- `OverlayService` starts a media-projection foreground service, creates an `ImageReader` in RGBA8,
  and a `VirtualDisplay` with `MediaProjectionConfig.createConfigForUserChoice()` (single-app).
- Every captured `HardwareBuffer` goes to `libbhoverlay.so` (`Native.onCapture`); only the newest one
  is kept.
- The JNI engine (`src/main/cpp/overlay_jni.cpp`) `dlopen`s `libbloodframe.so`, initializes
  `bb_lsfg_init_v2` with `BB_LSFG_BACKEND_MAKO_EXPERIMENTAL` on the host's own Vulkan driver, and
  allocates the two input and N output `AHardwareBuffer`s with the usage the library reports.
- The render thread copies each captured frame into the alternating input buffer with GLES
  (`eglGetNativeClientBufferANDROID` + `eglCreateImageKHR`), calls `bb_lsfg_present` and
  `bb_lsfg_wait`, then queues the real frame followed by the generated outputs, spaced evenly over
  the capture interval and drawn one per vsync into the overlay's `SurfaceView`.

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

- **Frame generation is Android 14+ only, and that is a platform limit.** v1 declared `minSdkVersion
  34`, so Android 13 and older refused it with *"There was a problem parsing the package"*; from v2
  the APK declares 29 and guards every API 34 call, so it installs everywhere it can. But
  single-app capture (`MediaProjectionConfig`) was added in Android 14: before that MediaProjection
  can only capture the whole display, which includes this overlay, and `FLAG_SECURE` blacks the
  overlay out of the capture instead of revealing the app beneath. There is no public API to exclude
  a window from capture, so the overlay cannot work before Android 14 without root/system
  privileges.
- **Not tested on a device by the release build.** The capture → AHB → MAKO → GL path compiles, but
  the app has not been run on hardware by the person who built it; expect the first device run to
  need fixes (the vertical orientation of the overlay is one known thing: `kFlipDisplay` in
  `overlay_jni.cpp`).
- One frame of extra latency: you see the captured frame, not the game's own swapchain.
- No cross-API fence between Vulkan and GL is explicit; it relies on the driver's implicit
  synchronization for `AHardwareBuffer`s.
- MAKO-FG itself is experimental: scene cuts, HUDs, repeated textures and fast motion can artifact
  (`docs/MAKO_FG_ANDROID.md`).
- The app re-times what it captures; it cannot invent frames for content that never updates.
