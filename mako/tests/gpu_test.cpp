// Portable GPU verification of released blend execution and independent guidance.
#include "runtime.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <numeric>

using namespace Bloodframe::Mako;
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
struct Gpu {
    VkInstance instance{};VkPhysicalDevice physical{};VkDevice device{};VkQueue queue{};uint32_t family{};
    Gpu() {
        check(volkInitialize(),"load Vulkan");
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};app.apiVersion=VK_API_VERSION_1_1;
        VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};ci.pApplicationInfo=&app;
        check(vkCreateInstance(&ci,nullptr,&instance),"test instance");volkLoadInstance(instance);
        uint32_t n=0;check(vkEnumeratePhysicalDevices(instance,&n,nullptr),"enumerate devices");require(n>0,"no Vulkan GPU");
        std::vector<VkPhysicalDevice> devices(n);check(vkEnumeratePhysicalDevices(instance,&n,devices.data()),"enumerate devices");
        physical=devices[0];uint32_t count=0;vkGetPhysicalDeviceQueueFamilyProperties(physical,&count,nullptr);
        std::vector<VkQueueFamilyProperties> queues(count);vkGetPhysicalDeviceQueueFamilyProperties(physical,&count,queues.data());
        family=UINT32_MAX;for(uint32_t i=0;i<count;++i)if(queues[i].queueFlags&VK_QUEUE_COMPUTE_BIT){family=i;break;}
        require(family!=UINT32_MAX,"no compute queue");
        float priority=1;VkDeviceQueueCreateInfo qc{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};qc.queueFamilyIndex=family;qc.queueCount=1;qc.pQueuePriorities=&priority;
        VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};dc.queueCreateInfoCount=1;dc.pQueueCreateInfos=&qc;
        check(vkCreateDevice(physical,&dc,nullptr,&device),"test device");volkLoadDevice(device);vkGetDeviceQueue(device,family,0,&queue);
        VkPhysicalDeviceProperties props;vkGetPhysicalDeviceProperties(physical,&props);std::cout<<"GPU: "<<props.deviceName<<'\n';
    }
    ~Gpu(){if(device){vkDeviceWaitIdle(device);vkDestroyDevice(device,nullptr);}if(instance)vkDestroyInstance(instance,nullptr);}
    uint32_t memoryType(uint32_t bits,VkMemoryPropertyFlags flags) {
        VkPhysicalDeviceMemoryProperties props;vkGetPhysicalDeviceMemoryProperties(physical,&props);
        for(uint32_t i=0;i<props.memoryTypeCount;++i)if((bits&(1u<<i)) && (props.memoryTypes[i].propertyFlags&flags)==flags)return i;
        throw std::runtime_error("no test memory type");
    }
};
struct TestImage {
    Gpu& gpu;VkImage image{};VkDeviceMemory memory{};VkImageView view{};bool initialized=false;
    TestImage(Gpu& gpu,uint32_t w,uint32_t h):gpu(gpu) {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};ci.imageType=VK_IMAGE_TYPE_2D;ci.format=VK_FORMAT_R8G8B8A8_UNORM;
        ci.extent={w,h,1};ci.mipLevels=1;ci.arrayLayers=1;ci.samples=VK_SAMPLE_COUNT_1_BIT;ci.tiling=VK_IMAGE_TILING_OPTIMAL;
        ci.usage=VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        check(vkCreateImage(gpu.device,&ci,nullptr,&image),"test image");VkMemoryRequirements req;vkGetImageMemoryRequirements(gpu.device,image,&req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=req.size;ai.memoryTypeIndex=gpu.memoryType(req.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(vkAllocateMemory(gpu.device,&ai,nullptr,&memory),"test image memory");check(vkBindImageMemory(gpu.device,image,memory,0),"test image bind");
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};vi.image=image;vi.viewType=VK_IMAGE_VIEW_TYPE_2D;vi.format=ci.format;
        vi.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};check(vkCreateImageView(gpu.device,&vi,nullptr,&view),"test image view");
    }
    ~TestImage(){vkDestroyImageView(gpu.device,view,nullptr);vkDestroyImage(gpu.device,image,nullptr);vkFreeMemory(gpu.device,memory,nullptr);}
    Frame frame()const{return {image,view};}
    void transition(VkCommandBuffer cmd,VkImageLayout from,VkImageLayout to,VkAccessFlags src,VkAccessFlags dst) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.image=image;b.oldLayout=from;b.newLayout=to;
        b.srcAccessMask=src;b.dstAccessMask=dst;b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&b);
    }
};
struct Staging {
    Gpu& gpu;VkBuffer buffer{};VkDeviceMemory memory{};uint8_t* data{};
    Staging(Gpu& gpu,size_t size):gpu(gpu) {
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};ci.size=size;ci.usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        check(vkCreateBuffer(gpu.device,&ci,nullptr,&buffer),"test staging");VkMemoryRequirements req;vkGetBufferMemoryRequirements(gpu.device,buffer,&req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=req.size;
        ai.memoryTypeIndex=gpu.memoryType(req.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check(vkAllocateMemory(gpu.device,&ai,nullptr,&memory),"test staging memory");check(vkBindBufferMemory(gpu.device,buffer,memory,0),"test staging bind");
        check(vkMapMemory(gpu.device,memory,0,size,0,reinterpret_cast<void**>(&data)),"test staging map");
    }
    ~Staging(){vkUnmapMemory(gpu.device,memory);vkDestroyBuffer(gpu.device,buffer,nullptr);vkFreeMemory(gpu.device,memory,nullptr);}
};
std::array<float,3> cpuBlend(const Model& model,std::array<float,3>a,std::array<float,3>b,float t) {
    std::array<float,22> features{};
    for(int c=0;c<3;++c){features[c]=a[c];features[c+3]=b[c];features[c+6]=a[c];features[c+9]=b[c];}
    features[16]=0.5f;features[17]=t;
    float diff=0;for(int c=0;c<3;++c)diff+=std::abs(a[c]-b[c])/3;
    features[18]=features[19]=diff;
    std::array<float,8> hidden{};
    for(int i=0;i<8;++i){float v=model.weights[176+i];for(int j=0;j<22;++j)v+=model.weights[i*22+j]*features[j];hidden[i]=std::max(v,0.1f*v);}
    std::array<float,3> logits{std::log(std::max((1-t)*0.5f,1e-6f)),std::log(std::max(t*0.5f,1e-6f)),-6};
    for(int i=0;i<3;++i){logits[i]+=model.weights[208+i];for(int j=0;j<8;++j)logits[i]+=model.weights[184+i*8+j]*hidden[j];}
    const float max=*std::max_element(logits.begin(),logits.end());float total=0;
    for(auto& v:logits){v=std::exp(v-max);total+=v;}for(auto& v:logits)v/=total;
    std::array<float,3> result{};for(int c=0;c<3;++c)result[c]=t==0?a[c]:t==1?b[c]:a[c]*logits[0]+b[c]*logits[1]+((1-t)*a[c]+t*b[c])*logits[2];
    return result;
}
int main(int argc,char** argv) {
    try {
        require(argc==2,"expected verified model directory");auto model=readModel(argv[1]);Gpu gpu;
        constexpr uint32_t w=97,h=65;constexpr size_t bytes=w*h*4;
        TestImage a(gpu,w,h),b(gpu,w,h);std::array<std::unique_ptr<TestImage>,3> out;
        for(auto& image:out)image=std::make_unique<TestImage>(gpu,w,h);
        Staging staging(gpu,bytes*5);
        std::array<Frame,3> frames{out[0]->frame(),out[1]->frame(),out[2]->frame()};
        Options options;options.flow=1;
        Runtime runtime(gpu.physical,gpu.device,gpu.queue,gpu.family,model,w,h,{a.frame(),b.frame()},frames,options);
        // A pair: a history-only batch takes input 0 (a), then input 1 (b) is the current frame.
        auto pair=[&](Runtime& rt,std::span<const float> t,const std::function<void(VkCommandBuffer)>& pre,const std::function<void(VkCommandBuffer)>& post) {
            rt.run(0,false,{},-1,pre,{});
            const auto done=rt.run(1,true,t,-1,pre,post);
            require(!done.gpuSynced && done.fd==-1,"blocking batch returned a sync file");
        };
        auto before=[&](VkCommandBuffer cmd) {
            for(int i=0;i<2;++i) {
                auto& image=i==0?a:b;
                image.transition(cmd,image.initialized?VK_IMAGE_LAYOUT_GENERAL:VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    image.initialized?VK_ACCESS_SHADER_READ_BIT:0,VK_ACCESS_TRANSFER_WRITE_BIT);
                VkBufferImageCopy region{};region.bufferOffset=i*bytes;region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};region.imageExtent={w,h,1};
                vkCmdCopyBufferToImage(cmd,staging.buffer,image.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
                image.transition(cmd,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT);image.initialized=true;
            }
            for(auto& image:out)if(!image->initialized) {
                image->transition(cmd,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_GENERAL,0,VK_ACCESS_SHADER_WRITE_BIT);image->initialized=true;
            }
        };
        auto after=[&](VkCommandBuffer cmd) {
            for(int i=0;i<3;++i) {
                out[i]->transition(cmd,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT);
                VkBufferImageCopy region{};region.bufferOffset=(i+2)*bytes;region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};region.imageExtent={w,h,1};
                vkCmdCopyImageToBuffer(cmd,out[i]->image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,staging.buffer,1,&region);
                out[i]->transition(cmd,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_TRANSFER_READ_BIT,VK_ACCESS_SHADER_WRITE_BIT);
            }
            VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&barrier,0,nullptr,0,nullptr);
        };
        std::array<float,3> times{0.25f,0.5f,0.75f};
        // Uniform, different endpoints force the released learned head to do observable work.
        for(size_t i=0;i<w*h;++i){uint8_t aa[]={230,20,50,255},bb[]={10,190,210,255};std::memcpy(staging.data+i*4,aa,4);std::memcpy(staging.data+bytes+i*4,bb,4);}
        pair(runtime,times,before,after);
        float maxError=0,learnedDifference=0;
        for(int pass=0;pass<3;++pass) {
            const auto expected=cpuBlend(model,{230/255.f,20/255.f,50/255.f},{10/255.f,190/255.f,210/255.f},times[pass]);
            for(int c=0;c<3;++c)learnedDifference=std::max(learnedDifference,std::abs(expected[c]-((1-times[pass])*staging.data[c]+times[pass]*staging.data[bytes+c])/255.f));
            for(size_t i=0;i<w*h;++i)for(int c=0;c<3;++c)
                maxError=std::max(maxError,std::abs(staging.data[(pass+2)*bytes+i*4+c]/255.f-expected[c]));
        }
        require(maxError<=1.1f/255,"released GPU blend disagrees with independent CPU reference");
        require(learnedDifference>0.001f,"test must distinguish learned synthesis from linear crossfade");
        std::cout<<"Learned blend CPU/GPU maximum error: "<<maxError<<"; difference from crossfade: "<<learnedDifference<<'\n';
        // Odd extents, arbitrary times including endpoints, unchanged detailed frames, repeated batches.
        for(size_t i=0;i<bytes;++i)staging.data[i]=staging.data[bytes+i]=uint8_t((i*37+i/13)%256);
        times={0,0.5f,1};
        for(int repeat=0;repeat<3;++repeat) {
            pair(runtime,times,before,after);
            for(int pass=0;pass<3;++pass)for(size_t i=0;i<bytes;++i)if(i%4!=3)
                require(std::abs(int(staging.data[(pass+2)*bytes+i])-int(staging.data[i]))<=1,"static/endpoint frame mismatch");
        }
        runtime.run(0,true,{},-1,before,{});
        require(runtime.wait(0),"completed batch not ready");
        // A texture translating eight pixels: compare intermediate image with known ground truth.
        auto texture=[](int x,int y,int c){return uint8_t(std::clamp(128+int(55*std::sin(x*.13+c)+45*std::cos(y*.19+c)+20*std::sin(x*.21+y*.17)),0,255));};
        for(uint32_t y=0;y<h;++y)for(uint32_t x=0;x<w;++x)for(int c=0;c<4;++c) {
            staging.data[(y*w+x)*4+c]=c==3?255:texture(x,y,c);
            staging.data[bytes+(y*w+x)*4+c]=c==3?255:texture(int(x)-8,y,c);
        }
        times={0.25f,0.5f,0.75f};pair(runtime,times,before,after);
        double modelError=0,crossfadeError=0;
        for(uint32_t y=16;y<h-16;++y)for(uint32_t x=24;x<w-24;++x)for(int c=0;c<3;++c) {
            double truth=texture(int(x)-4,y,c);size_t i=(y*w+x)*4+c;
            modelError+=std::pow(staging.data[3*bytes+i]-truth,2);
            crossfadeError+=std::pow((staging.data[i]+staging.data[bytes+i])*0.5-truth,2);
        }
        std::cout<<"Translation squared error: generated="<<modelError<<" crossfade="<<crossfadeError<<'\n';
        require(modelError<crossfadeError,"motion-guided synthesis failed to improve on crossfade");
        bool rejected=false;try {std::array<float,3> invalid{0.5f,0.25f,1};runtime.run(1,true,invalid);}catch(...){rejected=true;}
        require(rejected,"invalid output timestamps accepted");
        options.flow=0.25f;options.performance=true;
        Runtime reduced(gpu.physical,gpu.device,gpu.queue,gpu.family,model,w,h,{a.frame(),b.frame()},std::span(frames).first(1),options);
        pair(reduced,std::span(times).subspan(1,1),before,[&](VkCommandBuffer cmd) {
            out[0]->transition(cmd,VK_IMAGE_LAYOUT_GENERAL,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy region{};region.bufferOffset=2*bytes;region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};region.imageExtent={w,h,1};
            vkCmdCopyImageToBuffer(cmd,out[0]->image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,staging.buffer,1,&region);
            out[0]->transition(cmd,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_TRANSFER_READ_BIT,VK_ACCESS_SHADER_WRITE_BIT);
        });
        double reducedError=0;
        for(uint32_t y=16;y<h-16;++y)for(uint32_t x=24;x<w-24;++x)for(int c=0;c<3;++c) {
            size_t i=(y*w+x)*4+c;reducedError+=std::pow(staging.data[2*bytes+i]-double(texture(int(x)-4,y,c)),2);
        }
        std::cout<<"Translation squared error at flow 0.25: generated="<<reducedError<<'\n';
        require(reducedError<crossfadeError,"reduced-flow synthesis failed to improve on crossfade");
        std::cout<<"PASS: three outputs, learned blend, static/endpoint frames, odd extents, history-only, repeated batches, motion, reduced flow, timestamp rejection\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
