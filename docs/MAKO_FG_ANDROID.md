# Bloodframe 2.0: experimental MAKO-FG backend

Bloodframe 2.0 adds an Android ARM64 Vulkan runtime that executes the released MAKO-FG V1.24 learned blend with independently implemented motion estimation. It does not use or reproduce the official MAKO-FG runtime. The existing LSFG 3.1 backend and `bb_lsfg_init` ABI remain available.

This is an experimental integration, not an official MAKO-FG port or a production-quality replacement. It builds for Android; the compute path has been exercised on a desktop AMD Vulkan GPU. Android `AHardwareBuffer` transport and actual game performance still require on-device verification. The LSFG hardware results in the main README apply to LSFG, not this backend.

## What runs

- The 211 original learned blend weights and the original `transport.spv` synthesis shader from MAKO-FG V1.24. Their exact SHA-256 hashes are checked at initialization.
- Bloodframe's own motion analysis, solved once per pair of real frames whatever the multiplier: a luma pyramid of each frame (`mako/luma.comp`; the previous frame's is kept), a coarse-to-fine bilateral block search with candidate vectors from the coarser level, an out-of-frame penalty and subpixel fitting (`mako/flow.comp`), and a 3×3 median against outliers (`mako/smooth.comp`). The analysis resolution follows the flow scale; the frames themselves are only read to build the finest luma level.
- Per output time, `mako/guide.comp` follows the motion field to that time and writes the two backward-warp vectors plus a visibility logit from the field's divergence (converging motion covers content, so the previous frame is trusted; diverging motion uncovers it, so the current one is). This is a heuristic, not a forward-backward consistency check.
- A static-overlay (HUD) detector (`mako/mask.comp`): a pixel identical in both frames although the motion around it would have changed it. It fills the released shader's overlay byte map and first bit plane; the second plane and the two counters stay zero. `BB_MAKO_HUD=0` turns it off.
- Bloodframe's Vulkan dispatch, fixed descriptor sets, barriers and a ring of three in-flight batches (`mako/runtime.cpp`). The released shader consumes guidance and the original weights to synthesize each output from the two real frames.
- The existing host-driver instance/device identity selection and AHB import wrappers, with new direct/copy transport orchestration (`android/bb_mako.cpp`). Imported images use the same `VK_QUEUE_FAMILY_EXTERNAL` ownership convention as the existing Bloodframe backend; the host must use matching releases/acquires and GENERAL layouts.

MAKO-FG's official motion search, HUD maps, thin-object handling, scene-cut logic and motion-reuse modes are unpublished and are not implemented here. The overlay map and visibility supplied to the released shader come from Bloodframe's own simple heuristics above, not from the official ones. `ops.spv` and `mixture.spv` are retained as original package files but are not dispatched; this path directly uses the released transport shader's fused learned blend. Repeated textures, occlusions, rapid motion, scene cuts and HUDs can produce artifacts. The sparse block grid is distinct from the official runtime's analysis geometry.

## Supported interface

SDR RGBA8 (`shared_format=37`), FP32, 2×–4× output, flow scale 0.25–1.0, dimensions 2–8192 with at most 8,294,400 pixels. Odd dimensions are supported. `performance=1` narrows the coarsest search and skips the final refinement level (vectors are then fitted on luma of half the resolution). This is not MAKO-FG's official Performance mode. HDR and RGBA16F are rejected explicitly.

**Precision.** `fp16=1` runs Bloodframe's analysis passes (luma, motion, median, overlay map) with half-precision arithmetic when the device has `shaderFloat16`; their images are 8-bit and half-float either way. The released `transport.spv` declares 32-bit float buffers and has no half-precision variant or switch (its one specialization constant is a format gate), so the guidance buffer and the blend are always FP32. `bb_lsfg_precision` returns 1 when the analysis passes run FP16 and the diagnostics say `precision=fp16-motion/fp32-blend`; otherwise 0 and `precision=fp32`. The blend dominates the GPU time, so FP16 saves little here.

**Synchronization.** With `VK_KHR_external_semaphore_fd` sync files (`sync_fd_ok=1`) nothing waits on the CPU: the batch waits for the host's input sync file on the GPU, and `present` returns at once with `gpu_synced=1`, a sync file per requested output and `batch_complete_fd` (all the same completion, one submission makes the whole batch; `-1` means already complete). The caller owns and closes them. Without sync files, when an import or export fails, or with `BB_MAKO_SYNC=host`, the path is blocking: the input sync file is waited on the CPU and `present` returns after GPU completion with every descriptor `-1` and `gpu_synced=0`. Up to three batches may be in flight; a fourth waits for the oldest. Waits have a five-second timeout. A failed batch makes the context unusable; destroy it before retrying. Destruction waits up to ten seconds for submitted work; a device that neither finishes nor reports loss keeps (leaks) the runtime's objects. `bb_lsfg_wait` waits for every submitted batch of the context.

Input buffers alternate: the first present uses `in0`, the next `in1`, then `in0`, and so on. The first present uses its current frame as both endpoints. A zero-output present still consumes the input dependency and advances that alternation. Partial batches use `time=(i+1)/(count+1)`, matching the existing C API's generated count. The host continues to own presentation and buffer reuse; wait for its own previous reads before handing outputs back to Bloodframe.

## Fetch the model

```sh
python scripts/fetch_mako_model.py --out out/mako-fg
```

The downloader uses immutable Hugging Face revision `18d7d690515a658c993f84029b245cb710cb83f2`, verifies every file against `mako/release.json`, and retains the original licence. The files remain external to the library and are ignored by Git under `out/`. No official runtime binary, x86 emulation, Lossless.dll, extracted Lossless shaders or GPL MAKO Renderer code is needed for the experimental backend.

Attribution: **MAKO FG by Eugenio Segala**. The released weights and shaders are unchanged and are subject to [CC BY-NC 4.0](https://creativecommons.org/licenses/by-nc/4.0/) and the original release's non-commercial conditions. Bloodframe's independent runtime code is MIT; using or distributing it with these model files does not remove the model's restrictions. Keep `mako-fg/LICENSE` with the model. [Upstream model card](https://github.com/eugeniosegala/MAKO/blob/main/engine/docs/mako-fg/MODEL_CARD.md).

## Build

Requires NDK r27 or newer, CMake 3.18+, Ninja, and a **host** `glslangValidator` on PATH. Bloodframe's shaders are compiled during the build and embedded; the MAKO-FG model remains external. Fetch the existing pe-parse and volk submodules first.

Linux:

```sh
./build-android.sh --ndk /path/to/android-ndk --api 30
```

Windows PowerShell, with CMake, Ninja and glslangValidator on PATH:

```powershell
./build-android.ps1 -Ndk /path/to/android-ndk-r29
```

Or use CMake directly on either platform:

```sh
git submodule update --init -- thirdparty/pe-parse thirdparty/volk
cmake -S . -B out/android-build -G Ninja -DBLOODFRAME=ON -DBUILD_TESTING=OFF -DBLOODFRAME_BUILD_SMOKE=ON -DCMAKE_TOOLCHAIN_FILE=/path/to/android-ndk/build/cmake/android.toolchain.cmake -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=c++_shared -DCMAKE_BUILD_TYPE=Release
cmake --build out/android-build --target bloodframe bloodframe-mako-smoke -j 8
python scripts/package_bloodframe.py --library out/android-build/android/libbloodframe.so --ndk /path/to/android-ndk --model-release out/mako-fg --smoke out/android-build/android/bloodframe-mako-smoke
```

The package contains the stripped `lib/arm64-v8a/libbloodframe.so`, required `libc++_shared.so`, C API header, on-device smoke executable, external model directory, all linked dependency licences, original model licence and a SHA-256 manifest. Native builds without the experimental backend still require the updated build inputs; runtime model use is opt-in.

## Host integration

Existing hosts continue to call `bb_lsfg_init` for LSFG. An updated host resolves the additional `bb_lsfg_init_v2` symbol with `dlsym` and initializes this configuration instead. Do not append fields to the old `BbLsfgConfig` or call the old init with a null DLL path.

```cpp
BbLsfgConfigV2 v2{};
v2.struct_size = sizeof(v2);
v2.version = BB_LSFG_CONFIG_VERSION;
v2.backend = BB_LSFG_BACKEND_MAKO_EXPERIMENTAL;
v2.config = host_config; // host vkGetInstanceProcAddr and physical device/driver UUIDs
v2.config.dll_path = nullptr;
v2.config.shared_format = 37; // VK_FORMAT_R8G8B8A8_UNORM
v2.config.hdr = 0;
v2.config.flow_scale = 0.5f;
v2.config.performance = 1;
v2.config.generation_count = 1; // 2x
v2.config.fp16 = 0;
v2.model_path = "/absolute/app/files/mako-fg/model";
BbLsfgInfo info{};
char error[1024]{};
int result = bb_lsfg_init_v2(&v2, &info, error, sizeof(error));
```

Use the returned input/output AHB usage flags to allocate two input and `generation_count` distinct output buffers. One caveat when the driver reports the direct-storage transport: the output usage then includes `AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER`, which Vulkan associates with storage images, but `AHardwareBuffer_allocate` only permits that flag with `AHARDWAREBUFFER_FORMAT_BLOB`. Allocate the RGBA8 outputs without it (clear the bit) — Qualcomm's allocator rejects the combination outright, and the Vulkan driver imports the tiled sampled/color buffer for the storage usage anyway. Then use the existing `bb_lsfg_create_context`, `present`, `wait`, `destroy_context` and `shutdown` functions. Model path strings need only survive initialization. Do not switch backends while initialized. Diagnostics identify `backend=mako-experimental` and `official_runtime=0`; `bb_lsfg_shader_set` returns `BB_LSFG_SET_MAKO_EXPERIMENTAL` (3).

## Verify

Portable compute tests (Vulkan headers, a native C++20 compiler and Vulkan GPU required):

```sh
cmake -S mako -B out/mako-host -G Ninja -DCMAKE_BUILD_TYPE=Release -DBLOODFRAME_MAKO_MODEL=/absolute/path/out/mako-fg/model
cmake --build out/mako-host
ctest --test-dir out/mako-host --output-on-failure
```

If Vulkan headers are not installed system-wide, pass `-DVULKAN_HEADERS_INSTALL_DIR=/path/to/Vulkan-Headers`. Do not use the entire Android sysroot as a host include directory. Tests compare the actual released GPU blend against an independently evaluated CPU network, distinguish it from a crossfade, check unchanged/endpoint frames, translation against ground truth (also at flow 0.25 in performance mode), three outputs, history-only calls, repeated batches, odd extents and rejected timestamps. They use the blocking path; sync files, FP16 and AHB transport are only exercised on a device. Package tests check the weight format, SHA-256 vectors and altered inputs. Desktop tests do not establish Android driver compatibility or game quality.

On an Android device, copy the package's libraries and smoke executable into a test folder beside `mako-fg/`, then run:

```sh
chmod +x bloodframe-mako-smoke
LD_LIBRARY_PATH=. ./bloodframe-mako-smoke ./mako-fg/model
```

The executable checks real AHB import/output, static pixel fidelity, history/partial/full batches, context recreation, fd ownership on failure and shutdown/reinitialization. A device that cannot allocate AHBs with CPU access and the reported GPU usage may need a GPU-only host harness. This smoke test uses the system Vulkan loader; testing a custom Turnip build additionally requires the game's real host entry point.

No Android device run has been recorded for this implementation. Before enabling it for users, test actual gameplay on the target Adreno/Mali driver, inspect scene cuts and HUDs, measure sustained GPU time/memory/thermal behavior, and verify presentation ownership with the host. The synthetic desktop translation result is not evidence of production game quality or official MAKO-FG equivalence.
