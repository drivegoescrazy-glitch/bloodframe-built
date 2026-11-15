// Run on Android: LD_LIBRARY_PATH=. ./bloodframe-mako-smoke ./mako-fg/model
#include "bb_lsfg.h"
#include <android/hardware_buffer.h>
#include <vulkan/vulkan.h>
#include <array>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
struct Buffer {
    AHardwareBuffer* handle{};
    explicit Buffer(uint64_t usage) {
        AHardwareBuffer_Desc desc{};desc.width=97;desc.height=65;desc.layers=1;
        desc.format=AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;desc.usage=usage|AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN|AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
        require(AHardwareBuffer_allocate(&desc,&handle)==0,"AHardwareBuffer allocation failed");
    }
    ~Buffer(){if(handle)AHardwareBuffer_release(handle);}
    void write() {
        void* ptr{};require(AHardwareBuffer_lock(handle,AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,-1,nullptr,&ptr)==0,"AHB input lock failed");
        AHardwareBuffer_Desc desc{};AHardwareBuffer_describe(handle,&desc);
        auto* pixels=static_cast<uint8_t*>(ptr);
        for(uint32_t y=0;y<desc.height;++y)for(uint32_t x=0;x<desc.width;++x) {
            auto* p=pixels+(y*desc.stride+x)*4;p[0]=uint8_t(x);p[1]=uint8_t(y);p[2]=100;p[3]=255;
        }
        require(AHardwareBuffer_unlock(handle,nullptr)==0,"AHB input unlock failed");
    }
    void verify() {
        void* ptr{};require(AHardwareBuffer_lock(handle,AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,-1,nullptr,&ptr)==0,"AHB output lock failed");
        AHardwareBuffer_Desc desc{};AHardwareBuffer_describe(handle,&desc);
        auto* pixels=static_cast<uint8_t*>(ptr);bool correct=true;
        for(uint32_t y=0;y<desc.height;++y)for(uint32_t x=0;x<desc.width;++x) {
            auto* p=pixels+(y*desc.stride+x)*4;
            correct=correct && std::abs(int(p[0])-int(x))<=1 && std::abs(int(p[1])-int(y))<=1 && std::abs(int(p[2])-100)<=1;
        }
        require(AHardwareBuffer_unlock(handle,nullptr)==0,"AHB output unlock failed");require(correct,"generated output mismatch");
    }
};
// Blocking sync: no fds. Sync files: one per requested output and one for the batch; the batch is
// complete once bb_lsfg_wait says so, and the fds are the caller's to close.
void finish(int ctx,BbLsfgPresent& output,uint32_t count) {
    if(!output.gpu_synced) {
        require(output.batch_complete_fd==-1,"incorrect completion metadata");
        for(int fd:output.out_ready_fd)require(fd==-1,"unexpected output fd");
        return;
    }
    for(uint32_t i=count;i<3;++i)require(output.out_ready_fd[i]==-1,"sync file for an output that was not requested");
    require(bb_lsfg_wait(ctx,5000000000ull)==0,"batch did not complete");
    for(int fd:output.out_ready_fd)if(fd>=0)close(fd);
    if(output.batch_complete_fd>=0)close(output.batch_complete_fd);
}
int main(int argc,char** argv) {
    VkInstance instance{};
    try {
        require(argc==2,"expected model/ directory");
        char err[1024]{};require(bb_lsfg_backend()==-1,"backend active before init");
        require(bb_lsfg_init(nullptr,nullptr,err,sizeof(err))==-1,"null legacy config accepted");
        BbLsfgConfigV2 config{};config.struct_size=sizeof(config);config.version=BB_LSFG_CONFIG_VERSION;
        config.backend=BB_LSFG_BACKEND_MAKO_EXPERIMENTAL;config.model_path=argv[1];
        config.config.vk_get_instance_proc_addr=reinterpret_cast<void*>(vkGetInstanceProcAddr);
        config.config.flow_scale=0.5f;config.config.performance=1;config.config.generation_count=3;config.config.shared_format=37;
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};app.apiVersion=VK_API_VERSION_1_1;
        VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};ci.pApplicationInfo=&app;
        require(vkCreateInstance(&ci,nullptr,&instance)==VK_SUCCESS,"host Vulkan instance failed");
        uint32_t count=1;VkPhysicalDevice physical{};auto result=vkEnumeratePhysicalDevices(instance,&count,&physical);
        require((result==VK_SUCCESS || result==VK_INCOMPLETE) && count>0,"no physical device");
        VkPhysicalDeviceIDProperties ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};props.pNext=&ids;vkGetPhysicalDeviceProperties2(physical,&props);
        std::memcpy(config.config.device_uuid,ids.deviceUUID,16);std::memcpy(config.config.driver_uuid,ids.driverUUID,16);
        BbLsfgInfo info{};require(bb_lsfg_init_v2(&config,&info,err,sizeof(err))==0,err);
        require(bb_lsfg_backend()==BB_LSFG_BACKEND_MAKO_EXPERIMENTAL && bb_lsfg_precision(nullptr,0)==0,"wrong backend or precision");
        { // Every imported reference and context is released before shutdown.
            Buffer a(info.input_ahb_usage),b(info.input_ahb_usage),o0(info.output_ahb_usage),o1(info.output_ahb_usage),o2(info.output_ahb_usage);
            a.write();b.write();std::array<AHardwareBuffer*,3> outs{o0.handle,o1.handle,o2.handle};
            int ctx=bb_lsfg_create_context(a.handle,b.handle,outs.data(),3,97,65,37,err,sizeof(err));require(ctx>=0,err);
            for(uint32_t n:{0u,1u,3u,2u,3u}) {
                BbLsfgPresent output{};require(bb_lsfg_present(ctx,-1,n,&output,err,sizeof(err))==0,err);
                finish(ctx,output,n);
                if(n>=1)o0.verify();if(n>=2)o1.verify();if(n>=3)o2.verify();
                require(bb_lsfg_wait(ctx,0)==0,"completed batch not ready");
            }
            int descriptors[2];require(pipe(descriptors)==0,"test pipe failed");
            BbLsfgPresent ignored{};require(bb_lsfg_present(-123,descriptors[0],1,&ignored,err,sizeof(err))==-1,"invalid context accepted");
            require(fcntl(descriptors[0],F_GETFD)==-1,"input fd leaked on failure");close(descriptors[1]);
            bb_lsfg_destroy_context(ctx);
            ctx=bb_lsfg_create_context(a.handle,b.handle,outs.data(),3,97,65,37,err,sizeof(err));require(ctx>=0,err);
            BbLsfgPresent output{};require(bb_lsfg_present(ctx,-1,3,&output,err,sizeof(err))==0,err);finish(ctx,output,3);o0.verify();o1.verify();o2.verify();
            bb_lsfg_destroy_context(ctx);
        }
        bb_lsfg_diagnostics(err,sizeof(err));std::cout<<err<<'\n';bb_lsfg_shutdown();
        require(bb_lsfg_backend()==-1,"backend remained active after shutdown");
        require(bb_lsfg_init_v2(&config,&info,err,sizeof(err))==0,err);bb_lsfg_shutdown();
        vkDestroyInstance(instance,nullptr);std::cout<<"PASS: Android AHB outputs, partial/history batches, recreate, fd ownership, shutdown/reinit\n";return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';bb_lsfg_shutdown();if(instance)vkDestroyInstance(instance,nullptr);return 1;}
}
