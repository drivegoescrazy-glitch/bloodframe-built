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
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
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
    bool syncFd=false,overlayMask=true;
    bool half=false; // FP16 analysis passes: asked for and enabled on the device; a context that had to
                     // fall back to the FP32 passes clears it
    std::map<int,std::unique_ptr<Context>> contexts;
    int nextId=0;
};
std::unique_ptr<State> state;
LSFG::BackendDiagnostics initialize(const BbLsfgConfig& config,const char* path,BbLsfgInfo* info) {
    if(!path || !*path || config.shared_format!=VK_FORMAT_R8G8B8A8_UNORM || config.hdr)
        throw std::runtime_error("Experimental MAKO-FG requires a model directory and SDR RGBA8 (format 37)");
    auto s=std::make_unique<State>();s->model=Bloodframe::Mako::readModel(path);s->config=config;
    LSFG::setInstanceProcAddr(reinterpret_cast<PFN_vkGetInstanceProcAddr>(config.vk_get_instance_proc_addr));
    // FP16 covers Bloodframe's own analysis passes. The released transport shader declares 32-bit
    // float buffers and has no half-precision variant or switch, so the blend always runs FP32.
    LSFG::setShaderFloat16Requested(config.fp16!=0);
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
    }
    // Sync files: the batch waits for the host's copy on the GPU and the host waits for the batch on
    // the GPU. BB_MAKO_SYNC=host forces the blocking CPU path, BB_MAKO_HUD=0 turns the static-overlay
    // detector off (both for comparisons on a device).
    const auto env=[](const char* name){const char* value=std::getenv(name);return value?value:"";};
    s->syncFd=diag.externalSemaphoreSyncFd && std::strcmp(env("BB_MAKO_SYNC"),"host")!=0;
    s->overlayMask=std::strcmp(env("BB_MAKO_HUD"),"0")!=0;
    s->half=config.fp16!=0 && diag.supportDecision.fp16;
    if(info)info->sync_fd_ok=s->syncFd?1:0;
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
    std::vector<Bloodframe::Mako::Frame> outputFrames;
    for(auto& image:ctx->outputs)outputFrames.push_back({image.handle(),image.getView()});
    Bloodframe::Mako::Options options;
    options.flow=s.config.flow_scale;options.performance=s.config.performance!=0;
    options.overlayMask=s.overlayMask;options.syncFd=s.syncFd;options.half=s.half;
    ctx->runtime=std::make_unique<Bloodframe::Mako::Runtime>(d.getPhysicalDevice(),d.handle(),d.getComputeQueue(),d.getComputeFamilyIdx(),
        s.model,width,height,std::array<Bloodframe::Mako::Frame,2>{{{ctx->inputs[0].handle(),ctx->inputs[0].getView()},
        {ctx->inputs[1].handle(),ctx->inputs[1].getView()}}},outputFrames,options);
    if(s.half && !ctx->runtime->halfPrecision())s.half=false; // the driver refused the FP16 passes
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
void present(int id,int input_fd,uint32_t count,BbLsfgPresent* out) {
    // Consume the fd on every path, including invalid contexts and failures.
    struct OwnedFd { int fd;~OwnedFd(){if(fd>=0)close(fd);} } owned{input_fd};
    auto& c=context(id);auto& s=*state;
    if(c.failed || count>c.outputs.size())throw std::runtime_error("Experimental MAKO-FG: failed context or invalid count");
    const uint32_t current=uint32_t(c.frame%2);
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
    std::array<float,3> times{};
    for(uint32_t i=0;i<count;++i)times[i]=float(i+1)/float(count+1);
    try {
        const int fd=owned.fd;owned.fd=-1; // the runtime consumes it
        const auto done=c.runtime->run(current,c.frame!=0,{times.data(),count},fd,before,after);
        c.localInitialized=true;++c.frame;
        for(uint32_t i=0;i<count;++i)c.outputInitialized[i]=true;
        if(!done.gpuSynced)return; // the call waited: every fd stays -1 and gpu_synced 0
        // One submission makes the whole batch: every dependency is the same sync file.
        std::array<int,4> fds{-1,-1,-1,-1};
        bool ok=true;
        if(done.fd>=0) {
            fds[count]=done.fd; // batch_complete
            for(uint32_t i=0;i<count && ok;++i){fds[i]=dup(done.fd);ok=fds[i]>=0;}
        }
        if(!ok) {
            // A missing fd would read as "already complete": finish on the CPU instead.
            for(int f:fds)if(f>=0)close(f);
            if(!c.runtime->wait(5000000000ull))throw std::runtime_error("Experimental MAKO-FG: batch timed out");
            return;
        }
        for(uint32_t i=0;i<count;++i)out->out_ready_fd[i]=fds[i];
        out->batch_complete_fd=fds[count];out->gpu_synced=1;
    } catch(...) {c.failed=true;throw;}
}
bool wait(int id,uint64_t timeout){return context(id).runtime->wait(timeout);}
void destroy(int id){if(state)state->contexts.erase(id);}
bool syncFd(){return state && state->syncFd;}
bool half(){return state && state->half;}
std::string reason() {
    if(!state)return "not initialized";
    std::string text="MAKO-FG experimental backend: Bloodframe motion analysis ";
    if(state->half)text+="FP16 (half storage and arithmetic)";
    else text+=state->config.fp16?"FP32 (FP16 asked for, the driver has no shaderFloat16 or refused the passes)":"FP32 (FP16 off)";
    text+=" + released MAKO-FG V1.24 blend FP32 (the released shader has no half-precision mode); ";
    text+=state->syncFd?"sync files":"blocking sync";
    return text;
}
void shutdown(){state.reset();}
}
