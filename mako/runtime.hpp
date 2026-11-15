// Bloodframe's experimental Vulkan runtime. No official runtime code is linked.
#pragma once
#include "model.hpp"
#include <volk.h>
#include <functional>
#include <memory>
#include <span>

namespace Bloodframe::Mako {
void check(VkResult result, const char* operation);
struct Frame { VkImage image; VkImageView view; };
class Runtime {
public:
    Runtime(VkPhysicalDevice physical, VkDevice device, VkQueue queue, uint32_t family,
            const Model& model, uint32_t width, uint32_t height, float flow, bool performance);
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    // Inputs/output images must be GENERAL, RGBA8, sampled/storage respectively.
    // Callbacks record Android acquisition/copy and release/copy into the same submission.
    // Synchronous completion: returning means all outputs can be consumed by the host.
    void run(Frame previous, Frame current, std::span<const Frame> outputs,
             std::span<const float> times, const std::function<void(VkCommandBuffer)>& before = {},
             const std::function<void(VkCommandBuffer)>& after = {});
    bool wait(uint64_t timeout);
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace Bloodframe::Mako
