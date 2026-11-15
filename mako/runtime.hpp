// Bloodframe's experimental Vulkan runtime. No official runtime code is linked.
#pragma once
#include "model.hpp"
#include <volk.h>
#include <array>
#include <functional>
#include <memory>
#include <span>

namespace Bloodframe::Mako {
void check(VkResult result, const char* operation);
struct Frame { VkImage image; VkImageView view; };
struct Options {
    float flow = 1.0f;        // 0.25 .. 1.0: resolution of the motion analysis
    bool performance = false; // a narrower coarse search and no final refinement level
    bool half = false;        // half-precision analysis passes (the device has shaderFloat16 enabled)
    bool overlayMask = true;  // detect static overlays (HUD) for the released shader's mask input
    bool syncFd = false;      // the device has VK_KHR_external_semaphore_fd with SYNC_FD handles
};
struct Completion {
    int fd = -1;            // gpuSynced: a sync file of the batch, owned by the caller (-1: complete)
    bool gpuSynced = false; // false: the call returned after the GPU finished
};
class Runtime {
public:
    // Inputs (sampled) and outputs (storage) are RGBA8 and in GENERAL layout whenever a batch runs.
    Runtime(VkPhysicalDevice physical, VkDevice device, VkQueue queue, uint32_t family, const Model& model,
            uint32_t width, uint32_t height, std::array<Frame, 2> inputs, std::span<const Frame> outputs,
            const Options& options);
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    // One batch: inputs[current] is the new real frame, inputs[1 - current] the one before it
    // (hasPrevious false: there is none yet; outputs then repeat the current frame).
    // times.size() outputs are written, outputs[i] at times[i]; none only advances the history.
    // waitFd: a sync file the batch waits for (-1: none); always consumed.
    // Callbacks record Android acquisition/copy and release/copy into the same submission.
    Completion run(uint32_t current, bool hasPrevious, std::span<const float> times, int waitFd = -1,
                   const std::function<void(VkCommandBuffer)>& before = {},
                   const std::function<void(VkCommandBuffer)>& after = {});
    // Whether every submitted batch has completed, waiting up to timeout nanoseconds.
    bool wait(uint64_t timeout);
    [[nodiscard]] bool asynchronous() const;
    // Whether Bloodframe's analysis passes run in half precision. The released blend is always FP32.
    [[nodiscard]] bool halfPrecision() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace Bloodframe::Mako
