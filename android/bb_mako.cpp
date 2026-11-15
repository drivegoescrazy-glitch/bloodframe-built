// Android AHardwareBuffer bridge for Bloodframe's independent experimental MAKO-FG runtime.
#include "runtime.hpp"
#include "bb_mako.hpp"
#include "core/instance.hpp"
#include "core/device.hpp"
#include "core/image.hpp"
#include <android/hardware_buffer.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <map>
#include <memory>
#include <poll.h>
#include <set>
#include <unistd.h>

namespace BbMako {
using Bloodframe::Mako::check;
using Image=LSFG::Core::Image;
struct Context {
    std::array<Image,2> sharedInputs,inputs;
    std::vector<Image> sharedOutputs,outputs;
    std::vector<bool> outputInitialized;
    std::unique_ptr<Bloodframe::Mako::Runtime> runtime; // destroyed before imported buffers
    uint64_t frame=0;
    bool localInitialized=false,failed=false;
};
struct State {
    Bloodframe::Mako::Model model;
    std::unique_ptr<LSFG::Core::Instance> instance;
    std::unique_ptr<LSFG::Core::Device> device;
    BbLsfgConfig config{};
    std::map<int,std::unique_ptr<Context>> contexts;
    int nextId=0;
};
std::unique_ptr<State> state;
LSFG::BackendDiagnostics initialize(const BbLsfgConfig& config,const char* path,BbLsfgInfo* info) {
    if(!path || !*path || config.shared_format!=VK_FORMAT_R8G8B8A8_UNORM || config.hdr)
        throw std::runtime_error("Experimental MAKO-FG requires a model directory and SDR RGBA8 (format 37)");
    auto s=std::make_unique<State>();s->model=Bloodframe::Mako::readModel(path);s->config=config;
    LSFG::setInstanceProcAddr(reinterpret_cast<PFN_vkGetInstanceProcAddr>(config.vk_get_instance_proc_addr));
    LSFG::setShaderFloat16Requested(false);
    s->instance=std::make_unique<LSFG::Core::Instance>();
    LSFG::DeviceIdentity identity{};
    std::copy_n(config.device_uuid,16,identity.deviceUUID.begin());std::copy_n(config.driver_uuid,16,identity.driverUUID.begin());
    s->device=std::make_unique<LSFG::Core::Device>(*s->instance,identity,VK_FORMAT_R8G8B8A8_UNORM);
    auto diag=s->device->getDiagnostics();
    if(diag.ahbTransportMode==LSFG::AhbTransportMode::Unsupported)
        throw std::runtime_error("Experimental MAKO-FG: no supported AHardwareBuffer transport");
    if(info) {
        *info={};
        auto usage=uint64_t(AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE|AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT);
        info->input_ahb_usage=usage;info->output_ahb_usage=usage;
        info->input_copy=LSFG::ahbInputCopyRequired(diag.ahbTransportMode);
        info->output_copy=LSFG::ahbOutputCopyRequired(diag.ahbTransportMode);
        if(!info->output_copy)info->output_ahb_usage|=AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
        // Initial implementation uses bounded CPU input waits and waits for GPU output completion.
        info->sync_fd_ok=0;
    }
    state=std::move(s);return diag;
}
int create(AHardwareBuffer* in0,AHardwareBuffer* in1,AHardwareBuffer* const* outs,uint32_t count,
        uint32_t width,uint32_t height,int32_t format) {
    if(!state || !in0 || !in1 || !outs || count!=uint32_t(state->config.generation_count) ||
       format!=VK_FORMAT_R8G8B8A8_UNORM || width<2 || height<2 || width>8192 || height>8192 || uint64_t(width)*height>8294400)
        throw std::runtime_error("Experimental MAKO-FG: invalid context buffers or geometry");
    std::set<AHardwareBuffer*> unique;
    auto validate=[&](AHardwareBuffer* b) {
        if(!b || !unique.insert(b).second)throw std::runtime_error("Experimental MAKO-FG: null or aliased buffers");
        AHardwareBuffer_Desc desc{};AHardwareBuffer_describe(b,&desc);
        if(desc.width!=width || desc.height!=height || desc.layers!=1 || desc.format!=AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM)
            throw std::runtime_error("Experimental MAKO-FG: AHardwareBuffer extent/format mismatch");
    };
    validate(in0);validate(in1);for(uint32_t i=0;i<count;++i)validate(outs[i]);
    auto ctx=std::make_unique<Context>();auto& s=*state;auto& d=*s.device;
    const auto transport=d.getAhbTransportMode();const bool ic=LSFG::ahbInputCopyRequired(transport),oc=LSFG::ahbOutputCopyRequired(transport);
    const VkExtent2D extent{width,height};
    AHardwareBuffer* ins[]={in0,in1};
    for(size_t i=0;i<2;++i) {
        ctx->sharedInputs[i]=Image(d,extent,VK_FORMAT_R8G8B8A8_UNORM,ic?VK_IMAGE_USAGE_TRANSFER_SRC_BIT:VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT,ins[i]);
        ctx->inputs[i]=ic?Image(d,extent,VK_FORMAT_R8G8B8A8_UNORM,VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT):ctx->sharedInputs[i];
    }
    for(uint32_t i=0;i<count;++i) {
        ctx->sharedOutputs.emplace_back(d,extent,VK_FORMAT_R8G8B8A8_UNORM,oc?VK_IMAGE_USAGE_TRANSFER_DST_BIT:VK_IMAGE_USAGE_STORAGE_BIT,VK_IMAGE_ASPECT_COLOR_BIT,outs[i]);
        ctx->outputs.push_back(oc?Image(d,extent,VK_FORMAT_R8G8B8A8_UNORM,VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT):ctx->sharedOutputs.back());
    }
    ctx->outputInitialized.resize(count,false);
    ctx->runtime=std::make_unique<Bloodframe::Mako::Runtime>(d.getPhysicalDevice(),d.handle(),d.getComputeQueue(),d.getComputeFamilyIdx(),
        s.model,width,height,s.config.flow_scale,s.config.performance!=0);
    if(s.nextId==INT32_MAX)throw std::runtime_error("Experimental MAKO-FG: context ID limit");
    const int id=s.nextId++;s.contexts.emplace(id,std::move(ctx));return id;
}
Context& context(int id) {
    if(!state)throw std::runtime_error("Experimental MAKO-FG: not initialized");
    const auto it=state->contexts.find(id);if(it==state->contexts.end())throw std::runtime_error("Experimental MAKO-FG: invalid context");
    return *it->second;
}
void barrier(VkCommandBuffer cmd,const Image& image,VkImageLayout oldLayout,VkImageLayout newLayout,
        VkAccessFlags src,VkAccessFlags dst,uint32_t from=VK_QUEUE_FAMILY_IGNORED,uint32_t to=VK_QUEUE_FAMILY_IGNORED) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.srcAccessMask=src;b.dstAccessMask=dst;
    b.oldLayout=oldLayout;b.newLayout=newLayout;b.srcQueueFamilyIndex=from;b.dstQueueFamilyIndex=to;b.image=image.handle();
    b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&b);
}
void copy(VkCommandBuffer cmd,const Image& from,const Image& to) {
    VkImageCopy region{};region.srcSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};region.dstSubresource=region.srcSubresource;
    region.extent={from.getExtent().width,from.getExtent().height,1};
    vkCmdCopyImage(cmd,from.handle(),VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,to.handle(),VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
}
void present(int id,int input_fd,uint32_t count) {
    // Consume the fd on every path, including invalid contexts and failures.
    struct OwnedFd { int fd;~OwnedFd(){if(fd>=0)close(fd);} } owned{input_fd};
    auto& c=context(id);auto& s=*state;
    if(c.failed || count>c.outputs.size())throw std::runtime_error("Experimental MAKO-FG: failed context or invalid count");
    if(input_fd>=0) {
        pollfd p{input_fd,POLLIN,0};
        // Monotonic deadline prevents repeated EINTR from extending the input wait.
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        int result;
        do {
            auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now()).count();
            if(remaining<=0)throw std::runtime_error("Experimental MAKO-FG: input sync timeout");
            result=poll(&p,1,int(remaining));
        } while(result<0 && errno==EINTR);
        if(result<=0 || !(p.revents&POLLIN) || (p.revents&(POLLERR|POLLNVAL)))throw std::runtime_error("Experimental MAKO-FG: input sync failed");
    }
    const uint32_t current=uint32_t(c.frame%2),previous=c.frame?1-current:current;
    const auto family=s.device->getComputeFamilyIdx();
    const bool ic=LSFG::ahbInputCopyRequired(s.device->getAhbTransportMode()),oc=LSFG::ahbOutputCopyRequired(s.device->getAhbTransportMode());
    auto before=[&](VkCommandBuffer cmd) {
        for(size_t i=0;i<2;++i) {
            barrier(cmd,c.sharedInputs[i],VK_IMAGE_LAYOUT_GENERAL,ic?VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:VK_IMAGE_LAYOUT_GENERAL,
                0,ic?VK_ACCESS_TRANSFER_READ_BIT:VK_ACCESS_SHADER_READ_BIT,VK_QUEUE_FAMILY_EXTERNAL,family);
            if(ic) {
                barrier(cmd,c.inputs[i],c.localInitialized?VK_IMAGE_LAYOUT_GENERAL:VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    c.localInitialized?VK_ACCESS_SHADER_READ_BIT:0,VK_ACCESS_TRANSFER_WRITE_BIT);
                copy(cmd,c.sharedInputs[i],c.inputs[i]);
                barrier(cmd,c.inputs[i],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);
            }
        }
        for(uint32_t i=0;i<count;++i) {
            barrier(cmd,c.sharedOutputs[i],VK_IMAGE_LAYOUT_GENERAL,oc?VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:VK_IMAGE_LAYOUT_GENERAL,0,
                oc?VK_ACCESS_TRANSFER_WRITE_BIT:VK_ACCESS_SHADER_WRITE_BIT,VK_QUEUE_FAMILY_EXTERNAL,family);
            if(oc)barrier(cmd,c.outputs[i],c.outputInitialized[i]?VK_IMAGE_LAYOUT_GENERAL:VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL,
                c.outputInitialized[i]?VK_ACCESS_TRANSFER_READ_BIT:0,VK_ACCESS_SHADER_WRITE_BIT);
        }
    };
    auto after=[&](VkCommandBuffer cmd) {
        for(uint32_t i=0;i<count;++i) {
            if(oc) {
                barrier(cmd,c.outputs[i],VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT);
                copy(cmd,c.outputs[i],c.sharedOutputs[i]);
                barrier(cmd,c.outputs[i],VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_TRANSFER_READ_BIT,VK_ACCESS_SHADER_WRITE_BIT);
            }
            barrier(cmd,c.sharedOutputs[i],oc?VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_GENERAL,
                oc?VK_ACCESS_TRANSFER_WRITE_BIT:VK_ACCESS_SHADER_WRITE_BIT,0,family,VK_QUEUE_FAMILY_EXTERNAL);
        }
        for(size_t i=0;i<2;++i)barrier(cmd,c.sharedInputs[i],ic?VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_GENERAL,ic?VK_ACCESS_TRANSFER_READ_BIT:VK_ACCESS_SHADER_READ_BIT,0,family,VK_QUEUE_FAMILY_EXTERNAL);
    };
    std::array<Bloodframe::Mako::Frame,3> outs{};std::array<float,3> times{};
    for(uint32_t i=0;i<count;++i) {outs[i]={c.outputs[i].handle(),c.outputs[i].getView()};times[i]=float(i+1)/float(count+1);}
    try {
        c.runtime->run({c.inputs[previous].handle(),c.inputs[previous].getView()},{c.inputs[current].handle(),c.inputs[current].getView()},
            {outs.data(),count},{times.data(),count},before,after);
        c.localInitialized=true;++c.frame;
        for(uint32_t i=0;i<count;++i)c.outputInitialized[i]=true;
    } catch(...) {c.failed=true;throw;}
}
bool wait(int id,uint64_t timeout){return context(id).runtime->wait(timeout);}
void destroy(int id){if(state)state->contexts.erase(id);}
void shutdown(){state.reset();}
}
