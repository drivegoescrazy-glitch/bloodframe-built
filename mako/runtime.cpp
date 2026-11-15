#include "runtime.hpp"
#include "motion_spirv.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace Bloodframe::Mako {
void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(operation) + " (VkResult " + std::to_string(result) + ")");
}
namespace {
struct Buffer {
    VkDevice device{};
    VkBuffer handle{};
    VkDeviceMemory memory{};
    VkDeviceSize size{};
    ~Buffer() {
        if (handle) vkDestroyBuffer(device, handle, nullptr);
        if (memory) vkFreeMemory(device, memory, nullptr);
    }
};
struct Params { int32_t width,height,stride,mode,gridWidth,gridHeight,fullWidth,fullHeight; float time; };
static_assert(sizeof(Params) == 36);
constexpr VkDescriptorType types[] = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
}
struct Runtime::Impl {
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    VkDescriptorSetLayout setLayout{};
    VkPipelineLayout layout{};
    VkPipeline motion{}, blend{};
    VkDescriptorPool descriptors{};
    VkSampler sampler{};
    VkCommandPool pool{};
    VkCommandBuffer cmd{};
    VkFence fence{};
    bool pending=false;
    uint32_t width{},height{},gw{},gh{};
    int32_t searchLevels{};
    std::unique_ptr<Buffer> weights,guide,masks,stats;

    ~Impl() {
        // Imported AHBs and intermediates must outlive submitted work, including after a timeout.
        if (pending) vkWaitForFences(device,1,&fence,VK_TRUE,UINT64_MAX);
        if (fence) vkDestroyFence(device,fence,nullptr);
        if (pool) vkDestroyCommandPool(device,pool,nullptr);
        if (descriptors) vkDestroyDescriptorPool(device,descriptors,nullptr);
        if (motion) vkDestroyPipeline(device,motion,nullptr);
        if (blend) vkDestroyPipeline(device,blend,nullptr);
        if (layout) vkDestroyPipelineLayout(device,layout,nullptr);
        if (setLayout) vkDestroyDescriptorSetLayout(device,setLayout,nullptr);
        if (sampler) vkDestroySampler(device,sampler,nullptr);
    }
    std::unique_ptr<Buffer> buffer(VkDeviceSize size, const void* initial=nullptr) {
        auto b=std::make_unique<Buffer>(); b->device=device; b->size=size;
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size=size; ci.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT; ci.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(device,&ci,nullptr,&b->handle),"MAKO buffer");
        VkMemoryRequirements req; vkGetBufferMemoryRequirements(device,b->handle,&req);
        VkPhysicalDeviceMemoryProperties props; vkGetPhysicalDeviceMemoryProperties(physical,&props);
        uint32_t type=UINT32_MAX;
        for(uint32_t i=0;i<props.memoryTypeCount;++i)
            if ((req.memoryTypeBits&(1u<<i)) && (props.memoryTypes[i].propertyFlags &
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {type=i;break;}
        if(type==UINT32_MAX) throw std::runtime_error("MAKO: no coherent host-visible buffer memory");
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; alloc.allocationSize=req.size; alloc.memoryTypeIndex=type;
        check(vkAllocateMemory(device,&alloc,nullptr,&b->memory),"MAKO buffer memory");
        check(vkBindBufferMemory(device,b->handle,b->memory,0),"MAKO bind buffer");
        void* mapped{}; check(vkMapMemory(device,b->memory,0,size,0,&mapped),"MAKO map buffer");
        if(initial) std::memcpy(mapped,initial,size); else std::memset(mapped,0,size);
        vkUnmapMemory(device,b->memory);
        return b;
    }
    VkPipeline pipeline(std::span<const uint32_t> words) {
        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; sm.codeSize=words.size_bytes(); sm.pCode=words.data();
        VkShaderModule module{}; check(vkCreateShaderModule(device,&sm,nullptr,&module),"MAKO shader module");
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage=VK_SHADER_STAGE_COMPUTE_BIT; ci.stage.module=module; ci.stage.pName="main"; ci.layout=layout;
        VkPipeline result{};
        auto status=vkCreateComputePipelines(device,VK_NULL_HANDLE,1,&ci,nullptr,&result);
        vkDestroyShaderModule(device,module,nullptr);
        if(status!=VK_SUCCESS) {if(result) vkDestroyPipeline(device,result,nullptr); check(status,"MAKO compute pipeline");}
        return result;
    }
};
Runtime::Runtime(VkPhysicalDevice physical,VkDevice device,VkQueue queue,uint32_t family,
        const Model& model,uint32_t width,uint32_t height,float flow,bool performance) : impl(std::make_unique<Impl>()) {
    if(width<2 || height<2 || width>8192 || height>8192 || uint64_t(width)*height>8294400 ||
       !std::isfinite(flow) || flow<0.25f || flow>1.f) throw std::runtime_error("MAKO: invalid geometry or flow scale");
    auto& r=*impl; r.physical=physical;r.device=device;r.queue=queue;r.width=width;r.height=height;
    r.gw=std::max(2u,uint32_t(std::ceil(double(width)*flow/8)));r.gh=std::max(2u,uint32_t(std::ceil(double(height)*flow/8)));
    r.searchLevels=performance?2:4;
    VkPhysicalDeviceProperties props;vkGetPhysicalDeviceProperties(physical,&props);
    const VkDeviceSize maskBytes=4ull*((width+3)/4+2*((width+31)/32))*height;
    const VkDeviceSize guideBytes=5ull*r.gw*r.gh*sizeof(float);
    if(std::max(maskBytes,guideBytes)>props.limits.maxStorageBufferRange || props.limits.maxPushConstantsSize<sizeof(Params))
        throw std::runtime_error("MAKO: device storage or push-constant limit");
    r.weights=r.buffer(sizeof(model.weights),model.weights.data());r.guide=r.buffer(guideBytes);
    // Released transport consumes a packed HUD map, two occlusion bit planes and two counters.
    // Zero maps explicitly disable the unpublished HUD/occlusion heuristics.
    r.masks=r.buffer(maskBytes);r.stats=r.buffer(8);
    std::array<VkDescriptorSetLayoutBinding,7> bindings{};
    for(uint32_t i=0;i<bindings.size();++i) bindings[i]={i,types[i],1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};sl.bindingCount=bindings.size();sl.pBindings=bindings.data();
    check(vkCreateDescriptorSetLayout(device,&sl,nullptr,&r.setLayout),"MAKO descriptor layout");
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(Params)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};pl.setLayoutCount=1;pl.pSetLayouts=&r.setLayout;pl.pushConstantRangeCount=1;pl.pPushConstantRanges=&range;
    check(vkCreatePipelineLayout(device,&pl,nullptr,&r.layout),"MAKO pipeline layout");
    r.motion=r.pipeline(bloodframeMotionSpirv);r.blend=r.pipeline(model.transport);
    VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,3},{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,12},{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,6}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};dp.maxSets=3;dp.poolSizeCount=3;dp.pPoolSizes=sizes;
    check(vkCreateDescriptorPool(device,&dp,nullptr,&r.descriptors),"MAKO descriptor pool");
    VkSamplerCreateInfo sc{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};sc.magFilter=VK_FILTER_LINEAR;sc.minFilter=VK_FILTER_LINEAR;
    sc.mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST;sc.addressModeU=sc.addressModeV=sc.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(device,&sc,nullptr,&r.sampler),"MAKO sampler");
    VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};pc.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;pc.queueFamilyIndex=family;
    check(vkCreateCommandPool(device,&pc,nullptr,&r.pool),"MAKO command pool");
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};ca.commandPool=r.pool;ca.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;ca.commandBufferCount=1;
    check(vkAllocateCommandBuffers(device,&ca,&r.cmd),"MAKO command buffer");
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};check(vkCreateFence(device,&fc,nullptr,&r.fence),"MAKO fence");
}
Runtime::~Runtime()=default;
bool Runtime::wait(uint64_t timeout) {
    auto& r=*impl;if(!r.pending)return true;
    const auto status=vkWaitForFences(r.device,1,&r.fence,VK_TRUE,timeout);
    if(status==VK_TIMEOUT)return false;
    check(status,"MAKO completion");r.pending=false;return true;
}
void Runtime::run(Frame previous,Frame current,std::span<const Frame> outputs,std::span<const float> times,
        const std::function<void(VkCommandBuffer)>& before,const std::function<void(VkCommandBuffer)>& after) {
    auto& r=*impl;
    if(times.size()!=outputs.size() || times.size()>3)throw std::runtime_error("MAKO: invalid output count");
    float last=-1;
    for(float time:times) {if(!std::isfinite(time)||time<0||time>1||time<=last)throw std::runtime_error("MAKO: invalid timestamps");last=time;}
    if(!wait(5000000000ull))throw std::runtime_error("MAKO: previous batch timed out");
    check(vkResetCommandPool(r.device,r.pool,0),"MAKO reset commands");
    check(vkResetDescriptorPool(r.device,r.descriptors,0),"MAKO reset descriptors");
    std::array<VkDescriptorSet,3> sets{};
    std::array<VkDescriptorSetLayout,3> layouts{r.setLayout,r.setLayout,r.setLayout};
    if(!times.empty()) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};ai.descriptorPool=r.descriptors;
        ai.descriptorSetCount=uint32_t(times.size());ai.pSetLayouts=layouts.data();
        check(vkAllocateDescriptorSets(r.device,&ai,sets.data()),"MAKO allocate descriptors");
    }
    for(size_t pass=0;pass<times.size();++pass) {
        VkDescriptorImageInfo images[]={{VK_NULL_HANDLE,outputs[pass].view,VK_IMAGE_LAYOUT_GENERAL},
            {r.sampler,previous.view,VK_IMAGE_LAYOUT_GENERAL},{r.sampler,current.view,VK_IMAGE_LAYOUT_GENERAL}};
        VkDescriptorBufferInfo buffers[]={{r.guide->handle,0,r.guide->size},{r.weights->handle,0,r.weights->size},
            {r.masks->handle,0,r.masks->size},{r.stats->handle,0,r.stats->size}};
        std::array<VkWriteDescriptorSet,7> writes{};
        for(uint32_t i=0;i<writes.size();++i) {
            auto& w=writes[i];w.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;w.dstSet=sets[pass];w.dstBinding=i;w.descriptorCount=1;w.descriptorType=types[i];
            if(i==0)w.pImageInfo=&images[0];else if(i==2||i==3)w.pImageInfo=&images[i-1];
            else w.pBufferInfo=&buffers[i==1?0:i-3];
        }
        vkUpdateDescriptorSets(r.device,uint32_t(writes.size()),writes.data(),0,nullptr);
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};bi.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(r.cmd,&bi),"MAKO begin commands");
    if(before)before(r.cmd);
    for(size_t i=0;i<times.size();++i) {
        Params params{int32_t(r.width),int32_t(r.height),int32_t(r.gw*r.gh),r.searchLevels,
            int32_t(r.gw),int32_t(r.gh),int32_t(r.width),int32_t(r.height),times[i]};
        vkCmdBindDescriptorSets(r.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,r.layout,0,1,&sets[i],0,nullptr);
        vkCmdBindPipeline(r.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,r.motion);
        vkCmdPushConstants(r.cmd,r.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(params),&params);
        vkCmdDispatch(r.cmd,(r.gw+7)/8,(r.gh+7)/8,1);
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};barrier.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(r.cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&barrier,0,nullptr,0,nullptr);
        params.mode=2; // released transport's learned-mixture synthesis path
        vkCmdBindPipeline(r.cmd,VK_PIPELINE_BIND_POINT_COMPUTE,r.blend);
        vkCmdPushConstants(r.cmd,r.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(params),&params);
        vkCmdDispatch(r.cmd,(r.width+7)/8,(r.height+7)/8,1);
        // The next output overwrites guidance only after this output has finished reading it.
        barrier.srcAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(r.cmd,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&barrier,0,nullptr,0,nullptr);
    }
    if(after)after(r.cmd);
    check(vkEndCommandBuffer(r.cmd),"MAKO end commands");
    check(vkResetFences(r.device,1,&r.fence),"MAKO reset fence");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.commandBufferCount=1;submit.pCommandBuffers=&r.cmd;
    check(vkQueueSubmit(r.queue,1,&submit,r.fence),"MAKO submit");r.pending=true;
    if(!wait(5000000000ull))throw std::runtime_error("MAKO: batch timed out; context must be destroyed");
}
} // namespace Bloodframe::Mako
