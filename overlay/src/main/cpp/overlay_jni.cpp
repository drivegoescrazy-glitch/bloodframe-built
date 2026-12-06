// Bloodframe Overlay: the native half of the app.
//
// It dlopen()s libbloodframe.so (the release artifact), initializes the experimental MAKO-FG backend
// on the host's own Vulkan driver, allocates the AHardwareBuffers the C API asks for, copies each
// captured frame from MediaProjection into the alternating input buffers with GLES, calls
// bb_lsfg_present + bb_lsfg_wait, and draws the real frame and the generated frames into the overlay
// surface at the display's refresh rate.
//
// Everything GL happens on one render thread; the Java capture callback only hands over a reference
// to the captured AHardwareBuffer (latest one wins).
#include <jni.h>

#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>

#include <vulkan/vulkan.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <exception>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "bb_lsfg.h"

#define LOG_TAG "bhoverlay"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

// The overlay samples the AHardwareBuffer as a GL texture. If the picture comes out upside down on a
// device, this is the one line to flip.
constexpr bool kFlipDisplay = true;

constexpr uint64_t kGpuSampled = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
constexpr uint64_t kGpuFramebuffer = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER;

double nowSeconds() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) / 1e9;
}

const char* kVertexShader =
        "#version 300 es\n"
        "layout(location = 0) in vec2 pos;\n"
        "out vec2 uv;\n"
        "uniform float flip;\n"
        "void main() {\n"
        "  vec2 centred = pos * 0.5 + 0.5;\n"
        "  uv = vec2(centred.x, flip > 0.5 ? 1.0 - centred.y : centred.y);\n"
        "  gl_Position = vec4(pos, 0.0, 1.0);\n"
        "}\n";

const char* kFragmentShader =
        "#version 300 es\n"
        "precision mediump float;\n"
        "uniform sampler2D tex;\n"
        "in vec2 uv;\n"
        "out vec4 colour;\n"
        "void main() {\n"
        "  colour = texture(tex, uv);\n"
        "}\n";

GLuint compileShader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        char log[512]{};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        LOGE("shader compile failed: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint buildProgram() {
    GLuint vertex = compileShader(GL_VERTEX_SHADER, kVertexShader);
    GLuint fragment = compileShader(GL_FRAGMENT_SHADER, kFragmentShader);
    if (vertex == 0 || fragment == 0) {
        return 0;
    }
    GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint ok = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE) {
        char log[512]{};
        glGetProgramInfoLog(program, sizeof(log), nullptr, log);
        LOGE("program link failed: %s", log);
        glDeleteProgram(program);
        return 0;
    }
    return program;
}

// The library reports the AHB usage Vulkan's external-memory rules want. For a compute-written
// (storage-image) output those rules add AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER, but AHardwareBuffer
// only allows that flag together with AHARDWAREBUFFER_FORMAT_BLOB: an RGBA8 buffer carrying it is
// rejected by the allocator (on the Adreno 740 that is exactly "could not allocate the output
// ahardwarebuffer"; the old retry list only ORed more bits, so it never dropped it). The buffers are
// allocated as the tiled sampled/color images the Vulkan driver actually imports, and every rejected
// combination is logged with its allocator status.
AHardwareBuffer* allocateBuffer(int width, int height, uint64_t requested, const char* what,
                                bool framebuffer, std::string& error) {
    const uint64_t renderTarget = framebuffer ? kGpuFramebuffer : 0;
    const uint64_t base = (requested & ~uint64_t(AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER))
            | kGpuSampled;
    const uint64_t candidates[] = {
            base | renderTarget,                          // tiled, renderable and sampled
            base,                                         // tiled, sampled
            requested | kGpuSampled | renderTarget,       // the library's exact request
            kGpuSampled | renderTarget,                   // minimal for GL
    };
    uint64_t tried[4]{};
    int attempts = 0;
    int lastStatus = 0;
    for (uint64_t usage : candidates) {
        bool duplicate = false;
        for (int i = 0; i < attempts; ++i) {
            if (tried[i] == usage) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        tried[attempts++] = usage;

        AHardwareBuffer_Desc desc{};
        desc.width = uint32_t(width);
        desc.height = uint32_t(height);
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        desc.usage = usage;
        AHardwareBuffer* buffer = nullptr;
        const int status = AHardwareBuffer_allocate(&desc, &buffer);
        LOGI("allocate %s %dx%d usage=0x%llx supported=%d status=%d", what, width, height,
             static_cast<unsigned long long>(usage), AHardwareBuffer_isSupported(&desc), status);
        if (status == 0) {
            return buffer;
        }
        lastStatus = status;
    }
    char text[256]{};
    std::snprintf(text, sizeof(text),
                  "could not allocate the %s AHardwareBuffer %dx%d: usage 0x%llx was rejected in "
                  "every combination (last status %d)",
                  what, width, height, static_cast<unsigned long long>(requested), lastStatus);
    error = text;
    LOGE("%s", error.c_str());
    return nullptr;
}

struct Engine {
    // libbloodframe.so
    void* library = nullptr;
    int (*initV2)(const BbLsfgConfigV2*, BbLsfgInfo*, char*, size_t) = nullptr;
    int (*createContext)(AHardwareBuffer*, AHardwareBuffer*, AHardwareBuffer* const*, uint32_t,
                         uint32_t, uint32_t, int32_t, char*, size_t) = nullptr;
    int (*present)(int, int, uint32_t, BbLsfgPresent*, char*, size_t) = nullptr;
    int (*wait)(int, uint64_t) = nullptr;
    void (*destroyContext)(int) = nullptr;
    void (*shutdownLib)() = nullptr;
    int (*diagnostics)(char*, size_t) = nullptr;
    int (*backend)() = nullptr;

    int context = -1;
    int generation = 1;
    int frameWidth = 0;
    int frameHeight = 0;
    int inputIndex = 0;
    AHardwareBuffer* inputs[2]{};
    AHardwareBuffer* outputs[3]{};

    // GL / EGL (render thread only)
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext glContext = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    ANativeWindow* window = nullptr;
    GLuint program = 0;
    GLuint vao = 0;
    GLuint vbo = 0;
    GLint flipLocation = -1;
    GLint textureLocation = -1;
    GLuint inputTex[2]{};
    EGLImageKHR inputImage[2]{EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR};
    GLuint inputFbo[2]{};
    GLuint outputTex[3]{};
    EGLImageKHR outputImage[3]{EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR};
    GLuint captureTex = 0;
    EGLImageKHR captureImage = EGL_NO_IMAGE_KHR;
    GLuint lastTex = 0;
    std::vector<GLuint> queue;
    double nextDeadline = 0;
    double spacing = 0;
    double lastCapture = 0;
    bool mustDraw = true;
    std::atomic<bool> initialized{false};
    std::string lastError;

    // EGL entry points
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC getNativeClientBuffer = nullptr;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC imageTargetTexture = nullptr;

    // Threading
    std::thread renderThread;
    std::atomic<bool> running{false};
    std::mutex surfaceMutex;
    ANativeWindow* nextWindow = nullptr;
    bool clearRequested = false;
    std::mutex captureMutex;
    AHardwareBuffer* pendingCapture = nullptr;

    bool loadLibrary() {
        library = dlopen("libbloodframe.so", RTLD_NOW | RTLD_LOCAL);
        if (library == nullptr) {
            const char* reason = dlerror();
            lastError = std::string("dlopen(libbloodframe.so): ") + (reason ? reason : "unknown");
            LOGE("%s", lastError.c_str());
            return false;
        }
        initV2 = reinterpret_cast<decltype(initV2)>(dlsym(library, "bb_lsfg_init_v2"));
        createContext = reinterpret_cast<decltype(createContext)>(dlsym(library, "bb_lsfg_create_context"));
        present = reinterpret_cast<decltype(present)>(dlsym(library, "bb_lsfg_present"));
        wait = reinterpret_cast<decltype(wait)>(dlsym(library, "bb_lsfg_wait"));
        destroyContext = reinterpret_cast<decltype(destroyContext)>(dlsym(library, "bb_lsfg_destroy_context"));
        shutdownLib = reinterpret_cast<decltype(shutdownLib)>(dlsym(library, "bb_lsfg_shutdown"));
        diagnostics = reinterpret_cast<decltype(diagnostics)>(dlsym(library, "bb_lsfg_diagnostics"));
        backend = reinterpret_cast<decltype(backend)>(dlsym(library, "bb_lsfg_backend"));
        return initV2 && createContext && present && wait && destroyContext && shutdownLib;
    }

    bool initialize(const char* modelPath, int width, int height, int generations, float flowScale,
                    int performance, int fp16) {
        generation = generations < 1 ? 1 : (generations > 3 ? 3 : generations);
        frameWidth = width;
        frameHeight = height;
        lastError.clear();
        initialized.store(false);
        inputIndex = 0;
        if (!loadLibrary()) {
            return false;
        }

        // The library creates its own VkInstance/VkDevice through the host's entry point and matches
        // the physical device by UUID, so read the identifiers from a temporary instance.
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        instanceInfo.pApplicationInfo = &app;
        VkInstance instance = VK_NULL_HANDLE;
        uint8_t deviceUuid[16]{};
        uint8_t driverUuid[16]{};
        if (vkCreateInstance(&instanceInfo, nullptr, &instance) != VK_SUCCESS) {
            LOGE("host VkInstance creation failed");
            return false;
        }
        uint32_t count = 0;
        VkResult enumerate = vkEnumeratePhysicalDevices(instance, &count, nullptr);
        if (enumerate != VK_SUCCESS || count == 0) {
            vkDestroyInstance(instance, nullptr);
            lastError = "no Vulkan physical device";
            LOGE("%s", lastError.c_str());
            return false;
        }
        std::vector<VkPhysicalDevice> devices(count);
        vkEnumeratePhysicalDevices(instance, &count, devices.data());
        VkPhysicalDevice chosen = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties chosenProperties{};
        int chosenScore = -100;
        for (VkPhysicalDevice device : devices) {
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(device, &properties);
            int score = 0;
            switch (properties.deviceType) {
                case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: score = 3; break;
                case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: score = 2; break;
                case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: score = 1; break;
                case VK_PHYSICAL_DEVICE_TYPE_CPU: score = -1; break;
                default: score = 0; break;
            }
            LOGI("Vulkan device: %s type=%d api=%u.%u.%u", properties.deviceName,
                 int(properties.deviceType), VK_VERSION_MAJOR(properties.apiVersion),
                 VK_VERSION_MINOR(properties.apiVersion), VK_VERSION_PATCH(properties.apiVersion));
            if (score > chosenScore) {
                chosenScore = score;
                chosen = device;
                chosenProperties = properties;
            }
        }
        if (chosen == VK_NULL_HANDLE) {
            chosen = devices[0];
            vkGetPhysicalDeviceProperties(chosen, &chosenProperties);
        }
        VkPhysicalDeviceIDProperties ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties.pNext = &ids;
        vkGetPhysicalDeviceProperties2(chosen, &properties);
        std::memcpy(deviceUuid, ids.deviceUUID, 16);
        std::memcpy(driverUuid, ids.driverUUID, 16);
        LOGI("host device: %s (selected %s)", properties.properties.deviceName,
             chosenProperties.deviceName);
        vkDestroyInstance(instance, nullptr);

        BbLsfgConfigV2 config{};
        config.struct_size = sizeof(config);
        config.version = BB_LSFG_CONFIG_VERSION;
        config.backend = BB_LSFG_BACKEND_MAKO_EXPERIMENTAL;
        config.config.vk_get_instance_proc_addr = reinterpret_cast<void*>(&vkGetInstanceProcAddr);
        config.config.dll_path = nullptr;
        std::memcpy(config.config.device_uuid, deviceUuid, 16);
        std::memcpy(config.config.driver_uuid, driverUuid, 16);
        config.config.flow_scale = flowScale;
        config.config.performance = performance;
        config.config.generation_count = generation;
        config.config.shared_format = 37; // VK_FORMAT_R8G8B8A8_UNORM
        config.config.hdr = 0;
        config.config.fp16 = fp16;
        config.model_path = modelPath;

        BbLsfgInfo info{};
        char error[1024]{};
        int initResult = -1;
        try {
            initResult = initV2(&config, &info, error, sizeof(error));
        } catch (const std::exception& e) {
            lastError = std::string("bb_lsfg_init_v2 exception: ") + e.what();
            LOGE("%s", lastError.c_str());
            return false;
        } catch (...) {
            lastError = "bb_lsfg_init_v2 threw an unknown exception";
            LOGE("%s", lastError.c_str());
            return false;
        }
        if (initResult != 0) {
            lastError = std::string("bb_lsfg_init_v2: ") + error;
            LOGE("%s", lastError.c_str());
            return false;
        }
        LOGI("MAKO initialized: sync_fd_ok=%d input_copy=%d output_copy=%d", info.sync_fd_ok,
             info.input_copy, info.output_copy);

        LOGI("AHB usage: input=0x%llx output=0x%llx input_copy=%d output_copy=%d",
             static_cast<unsigned long long>(info.input_ahb_usage),
             static_cast<unsigned long long>(info.output_ahb_usage), int(info.input_copy),
             int(info.output_copy));
        for (int i = 0; i < 2; ++i) {
            inputs[i] = allocateBuffer(width, height, uint64_t(info.input_ahb_usage), "input",
                                       true, lastError);
            if (inputs[i] == nullptr) {
                if (lastError.empty()) {
                    lastError = "could not allocate the input AHardwareBuffer";
                }
                return false;
            }
        }
        for (int i = 0; i < generation; ++i) {
            outputs[i] = allocateBuffer(width, height, uint64_t(info.output_ahb_usage), "output",
                                        false, lastError);
            if (outputs[i] == nullptr) {
                if (lastError.empty()) {
                    lastError = "could not allocate the output AHardwareBuffer";
                }
                return false;
            }
        }
        try {
            context = createContext(inputs[0], inputs[1], outputs, uint32_t(generation),
                                    uint32_t(width), uint32_t(height), 37, error, sizeof(error));
        } catch (const std::exception& e) {
            lastError = std::string("bb_lsfg_create_context exception: ") + e.what();
            LOGE("%s", lastError.c_str());
            return false;
        } catch (...) {
            lastError = "bb_lsfg_create_context threw an unknown exception";
            LOGE("%s", lastError.c_str());
            return false;
        }
        if (context < 0) {
            lastError = std::string("bb_lsfg_create_context: ") + error;
            LOGE("%s", lastError.c_str());
            return false;
        }
        if (diagnostics != nullptr) {
            char text[1024]{};
            if (diagnostics(text, sizeof(text)) == 0) {
                LOGI("diagnostics: %s", text);
            }
        }
        initialized.store(true);
        return true;
    }

    bool ensureGl() {
        if (display != EGL_NO_DISPLAY) {
            return true;
        }
        if (window == nullptr) {
            return false;
        }
        getNativeClientBuffer = reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(
                eglGetProcAddress("eglGetNativeClientBufferANDROID"));
        createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
        destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        imageTargetTexture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
                eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        if (!getNativeClientBuffer || !createImage || !destroyImage || !imageTargetTexture) {
            lastError = "required EGL/GL extensions are missing";
            LOGE("%s", lastError.c_str());
            return false;
        }

        display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) {
            lastError = "eglInitialize failed";
            LOGE("%s: 0x%x", lastError.c_str(), eglGetError());
            display = EGL_NO_DISPLAY;
            return false;
        }
        const EGLint configAttribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                                        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                                        EGL_ALPHA_SIZE, 8, EGL_NONE};
        EGLConfig config = nullptr;
        EGLint configCount = 0;
        if (!eglChooseConfig(display, configAttribs, &config, 1, &configCount) || configCount == 0) {
            lastError = "eglChooseConfig failed";
            LOGE("%s", lastError.c_str());
            return false;
        }
        surface = eglCreateWindowSurface(display, config, window, nullptr);
        const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        glContext = eglCreateContext(display, config, EGL_NO_CONTEXT, contextAttribs);
        if (surface == EGL_NO_SURFACE || glContext == EGL_NO_CONTEXT ||
            !eglMakeCurrent(display, surface, surface, glContext)) {
            lastError = "EGL surface/context setup failed";
            LOGE("%s: 0x%x", lastError.c_str(), eglGetError());
            return false;
        }
        eglSwapInterval(display, 1);
        // The overlay is opaque and drawn at the display rate; request the surface's frame rate too.
        eglSurfaceAttrib(display, surface, EGL_SWAP_BEHAVIOR, EGL_BUFFER_DESTROYED);

        program = buildProgram();
        if (program == 0) {
            return false;
        }
        textureLocation = glGetUniformLocation(program, "tex");
        flipLocation = glGetUniformLocation(program, "flip");
        const float quad[] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glGenBuffers(1, &vbo);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

        for (int i = 0; i < 2; ++i) {
            inputTex[i] = importBuffer(inputs[i], &inputImage[i]);
            if (inputTex[i] == 0) {
                return false;
            }
            glGenFramebuffers(1, &inputFbo[i]);
            glBindFramebuffer(GL_FRAMEBUFFER, inputFbo[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, inputTex[i], 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                lastError = "input framebuffer incomplete";
                LOGE("%s %d", lastError.c_str(), i);
                return false;
            }
        }
        for (int i = 0; i < generation; ++i) {
            outputTex[i] = importBuffer(outputs[i], &outputImage[i]);
            if (outputTex[i] == 0) {
                return false;
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        mustDraw = true;
        LOGI("GL ready: %dx%d", frameWidth, frameHeight);
        return true;
    }

    GLuint importBuffer(AHardwareBuffer* buffer, EGLImageKHR* image) {
        if (buffer == nullptr) {
            return 0;
        }
        EGLClientBuffer client = getNativeClientBuffer(buffer);
        if (client == nullptr) {
            LOGE("eglGetNativeClientBufferANDROID failed");
            return 0;
        }
        const EGLint attribs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
        *image = createImage(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client,
                             const_cast<EGLint*>(attribs));
        if (*image == EGL_NO_IMAGE_KHR) {
            LOGE("eglCreateImageKHR failed: 0x%x", eglGetError());
            return 0;
        }
        GLuint texture = 0;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        imageTargetTexture(GL_TEXTURE_2D, *image);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        GLenum glError = glGetError();
        if (glError != GL_NO_ERROR) {
            LOGE("glEGLImageTargetTexture2DOES: 0x%x", glError);
            return 0;
        }
        return texture;
    }

    void draw(GLuint framebuffer, GLuint texture, int w, int h, bool flip) {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glViewport(0, 0, w, h);
        glUseProgram(program);
        glUniform1f(flipLocation, flip ? 1.0f : 0.0f);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        glUniform1i(textureLocation, 0);
        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    void processCapture() {
        AHardwareBuffer* buffer = nullptr;
        {
            std::lock_guard<std::mutex> lock(captureMutex);
            buffer = pendingCapture;
            pendingCapture = nullptr;
        }
        if (buffer == nullptr || context < 0) {
            if (buffer) {
                AHardwareBuffer_release(buffer);
            }
            return;
        }
        const double now = nowSeconds();
        const bool firstBatch = lastCapture <= 0;
        captureTex = importBuffer(buffer, &captureImage);
        AHardwareBuffer_release(buffer);
        if (captureTex == 0) {
            return;
        }
        const int index = inputIndex;
        inputIndex ^= 1;
        draw(inputFbo[index], captureTex, frameWidth, frameHeight, false);
        glFinish();
        // The captured buffer is not reused by the overlay after the copy.
        glDeleteTextures(1, &captureTex);
        destroyImage(display, captureImage);
        captureTex = 0;
        captureImage = EGL_NO_IMAGE_KHR;

        BbLsfgPresent output{};
        char error[512]{};
        int presentResult = -1;
        try {
            presentResult = present(context, -1, uint32_t(generation), &output, error, sizeof(error));
        } catch (const std::exception& e) {
            lastError = std::string("bb_lsfg_present exception: ") + e.what();
            LOGE("%s", lastError.c_str());
            return;
        } catch (...) {
            lastError = "bb_lsfg_present threw an unknown exception";
            LOGE("%s", lastError.c_str());
            return;
        }
        if (presentResult != 0) {
            lastError = std::string("bb_lsfg_present: ") + error;
            LOGE("%s", lastError.c_str());
            return;
        }
        // The generated frames are only valid once the batch finished; sampling an output that is
        // still being written shows partial frames, which warps like moving water.
        bool outputsReady = true;
        if (output.gpu_synced) {
            try {
                if (wait(context, 5000000000ull) != 0) {
                    LOGE("bb_lsfg_wait timed out; dropping this batch's generated frames");
                    outputsReady = false;
                }
            } catch (...) {
                LOGE("bb_lsfg_wait threw; dropping this batch's generated frames");
                outputsReady = false;
            }
            for (int fd : output.out_ready_fd) {
                if (fd >= 0) {
                    close(fd);
                }
            }
            if (output.batch_complete_fd >= 0) {
                close(output.batch_complete_fd);
            }
        }
        if (!outputsReady) {
            // Still hand the real frame over, so the picture never stalls on the library's output.
            queue.clear();
            queue.push_back(inputTex[index]);
            return;
        }

        // The outputs interpolate between the previous capture and this one, so they belong before
        // this frame in time. Drawing the newest frame first and the generated frames after it
        // stepped time backwards every interval: that ripple is the "water effect" and makes the
        // picture look frozen.
        queue.clear();
        for (int i = 0; i < generation; ++i) {
            queue.push_back(outputTex[i]);
        }
        queue.push_back(inputTex[index]);
        double interval = lastCapture > 0 ? now - lastCapture : 1.0 / 30.0;
        lastCapture = now;
        if (interval < 1.0 / 144.0) {
            interval = 1.0 / 120.0;
        }
        if (interval > 0.25) {
            interval = 1.0 / 30.0;
        }
        spacing = interval / double(generation + 1);
        nextDeadline = now;
        mustDraw = true;
        if (firstBatch) {
            LOGI("first batch: gpu_synced=%d outputs=%d size=%dx%d spacing=%.2fms",
                 output.gpu_synced ? 1 : 0, generation, frameWidth, frameHeight, spacing * 1000.0);
        }
    }

    void renderLoop() {
        while (running.load()) {
            ANativeWindow* incoming = nullptr;
            bool clear = false;
            {
                std::lock_guard<std::mutex> lock(surfaceMutex);
                incoming = nextWindow;
                nextWindow = nullptr;
                clear = clearRequested;
                clearRequested = false;
            }
            if (incoming != nullptr && !ensureGlFor(incoming)) {
                LOGE("could not set up GL for the overlay surface");
            }
            if (clear) {
                teardownGl();
                if (window != nullptr) {
                    ANativeWindow_release(window);
                    window = nullptr;
                }
            }
            if (display == EGL_NO_DISPLAY || surface == EGL_NO_SURFACE) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            if (queue.empty()) {
                processCapture();
            }
            const double now = nowSeconds();
            if (!queue.empty() && now >= nextDeadline) {
                GLuint texture = queue.front();
                queue.erase(queue.begin());
                draw(0, texture, frameWidth, frameHeight, kFlipDisplay);
                eglSwapBuffers(display, surface);
                lastTex = texture;
                mustDraw = false;
                nextDeadline += spacing;
                if (nextDeadline < now) {
                    nextDeadline = now + spacing;
                }
            } else if (queue.empty() && mustDraw && lastTex != 0) {
                draw(0, lastTex, frameWidth, frameHeight, kFlipDisplay);
                eglSwapBuffers(display, surface);
                mustDraw = false;
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(queue.empty() ? 2000 : 400));
            }
        }
        teardownGl();
        if (window != nullptr) {
            ANativeWindow_release(window);
            window = nullptr;
        }
    }

    bool ensureGlFor(ANativeWindow* incoming) {
        // A new window invalidates the EGLSurface that was created for the old one. Keeping that
        // surface while its ANativeWindow is released is a use-after-free in eglSwapBuffers; this is
        // what can happen when a 120 Hz mode switch or a second display re-creates the overlay.
        if (window != nullptr || display != EGL_NO_DISPLAY) {
            teardownGl();
            if (window != nullptr) {
                ANativeWindow_release(window);
                window = nullptr;
            }
        }
        window = incoming;
        if (!ensureGl()) {
            teardownGl();
            if (window != nullptr) {
                ANativeWindow_release(window);
                window = nullptr;
            }
            return false;
        }
        return true;
    }

    void teardownGl() {
        if (display == EGL_NO_DISPLAY) {
            return;
        }
        for (int i = 0; i < 2; ++i) {
            if (inputTex[i] != 0) {
                glDeleteTextures(1, &inputTex[i]);
                inputTex[i] = 0;
            }
            if (inputImage[i] != EGL_NO_IMAGE_KHR) {
                destroyImage(display, inputImage[i]);
                inputImage[i] = EGL_NO_IMAGE_KHR;
            }
            if (inputFbo[i] != 0) {
                glDeleteFramebuffers(1, &inputFbo[i]);
                inputFbo[i] = 0;
            }
        }
        for (int i = 0; i < 3; ++i) {
            if (outputTex[i] != 0) {
                glDeleteTextures(1, &outputTex[i]);
                outputTex[i] = 0;
            }
            if (outputImage[i] != EGL_NO_IMAGE_KHR) {
                destroyImage(display, outputImage[i]);
                outputImage[i] = EGL_NO_IMAGE_KHR;
            }
        }
        if (captureTex != 0) {
            glDeleteTextures(1, &captureTex);
            captureTex = 0;
        }
        if (captureImage != EGL_NO_IMAGE_KHR) {
            destroyImage(display, captureImage);
            captureImage = EGL_NO_IMAGE_KHR;
        }
        if (program != 0) {
            glDeleteProgram(program);
            program = 0;
        }
        if (vbo != 0) {
            glDeleteBuffers(1, &vbo);
            vbo = 0;
        }
        if (vao != 0) {
            glDeleteVertexArrays(1, &vao);
            vao = 0;
        }
        queue.clear();
        lastTex = 0;
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surface != EGL_NO_SURFACE) {
            eglDestroySurface(display, surface);
            surface = EGL_NO_SURFACE;
        }
        if (glContext != EGL_NO_CONTEXT) {
            eglDestroyContext(display, glContext);
            glContext = EGL_NO_CONTEXT;
        }
        eglTerminate(display);
        display = EGL_NO_DISPLAY;
    }

    void releaseAll() {
        initialized.store(false);
        running.store(false);
        if (renderThread.joinable()) {
            renderThread.join();
        }
        if (context >= 0) {
            try {
                destroyContext(context);
            } catch (...) {
                LOGE("bb_lsfg_destroy_context threw");
            }
            context = -1;
        }
        if (shutdownLib) {
            try {
                shutdownLib();
            } catch (...) {
                LOGE("bb_lsfg_shutdown threw");
            }
        }
        for (int i = 0; i < 2; ++i) {
            if (inputs[i]) {
                AHardwareBuffer_release(inputs[i]);
                inputs[i] = nullptr;
            }
        }
        for (int i = 0; i < 3; ++i) {
            if (outputs[i]) {
                AHardwareBuffer_release(outputs[i]);
                outputs[i] = nullptr;
            }
        }
        if (pendingCapture) {
            std::lock_guard<std::mutex> lock(captureMutex);
            if (pendingCapture) {
                AHardwareBuffer_release(pendingCapture);
                pendingCapture = nullptr;
            }
        }
        if (library) {
            dlclose(library);
            library = nullptr;
        }
    }
};

// --- hidden-API bootstrap ---------------------------------------------------
//
// Keeping the overlay out of a whole-screen capture on Android 12-13 needs two members that Android
// 13's non-SDK list marks "blocked" for an app targeting API 34:
//   - android.view.ViewRootImpl#getSurfaceControl(), the overlay window's own layer;
//   - android.view.SurfaceControl$Transaction#setSkipScreenshot(SurfaceControl, boolean), which sets
//     SurfaceFlinger's SKIP_SCREENSHOT flag (0x40) on that layer. A flagged layer still shows on the
//     physical display but is left out of mirroring, screen recording and screenshots.
// Android 13 also blocks dalvik.system.VMRuntime#setHiddenApiExemptions, which is what v8 used to try
// to reach the other two, and the Java meta-reflection trick that reached blocked members before API
// 30 no longer works for an app targeting 30+.
//
// ART decides whether a lookup is allowed by walking the call stack down to the first frame that is
// not framework code. A lookup made from a thread that native code attached to the VM has no java
// frame to find, so it is allowed; the resulting java.lang.reflect.Method is then invoked by the app
// without a second check. That is the ChickenHook/RestrictionBypass mechanism, documented as working
// on API 31-33 (see OverlayService's exclusion notes).
std::string g_hiddenApiError;

std::string describePendingException(JNIEnv* env) {
    if (!env->ExceptionCheck()) {
        return {};
    }
    jthrowable thrown = env->ExceptionOccurred();
    env->ExceptionClear();
    std::string text;
    if (thrown != nullptr) {
        jclass throwableClass = env->FindClass("java/lang/Throwable");
        jmethodID toString = nullptr;
        if (throwableClass != nullptr) {
            toString = env->GetMethodID(throwableClass, "toString", "()Ljava/lang/String;");
        }
        jstring description = nullptr;
        if (toString != nullptr) {
            description = (jstring) env->CallObjectMethod(thrown, toString);
        }
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        if (description != nullptr) {
            const char* utf = env->GetStringUTFChars(description, nullptr);
            if (utf != nullptr) {
                text = utf;
                env->ReleaseStringUTFChars(description, utf);
            }
            env->DeleteLocalRef(description);
        }
        if (throwableClass != nullptr) {
            env->DeleteLocalRef(throwableClass);
        }
        env->DeleteLocalRef(thrown);
    }
    return text;
}

// Runs the body on a brand-new thread attached straight to the VM. `error` is written by that thread
// and read after join(), so no other synchronisation is needed.
template <typename Body>
bool onFreshNativeThread(JNIEnv* caller, Body body, std::string& error) {
    JavaVM* vm = nullptr;
    if (caller->GetJavaVM(&vm) != JNI_OK || vm == nullptr) {
        error = "no JavaVM";
        return false;
    }
    bool attached = false;
    try {
        std::thread([&]() {
            JNIEnv* env = nullptr;
            if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || env == nullptr) {
                error = "could not attach a native thread to the VM";
                return;
            }
            attached = true;
            try {
                body(env);
            } catch (const std::exception& e) {
                error = std::string("hidden-API lookup threw: ") + e.what();
            } catch (...) {
                error = "hidden-API lookup threw";
            }
            vm->DetachCurrentThread();
        }).join();
    } catch (const std::exception& e) {
        error = std::string("could not start a native thread: ") + e.what();
    } catch (...) {
        error = "could not start a native thread";
    }
    return attached;
}

// Class.getDeclaredMethod for a member the blocklist hides, done on a frame-less thread.
// A null entry in paramClasses means the boolean primitive.
jobject hiddenDeclaredMethod(JNIEnv* caller, const char* className, const char* methodName,
                             const char* const* paramClasses, int paramCount,
                             std::string& error) {
    jobject result = nullptr;
    onFreshNativeThread(caller, [&](JNIEnv* env) {
        jclass target = env->FindClass(className);
        jclass classClass = env->FindClass("java/lang/Class");
        if (target == nullptr || classClass == nullptr) {
            error = describePendingException(env);
            if (error.empty()) {
                error = std::string("no ") + className;
            }
            return;
        }
        jmethodID getDeclaredMethod = env->GetMethodID(classClass, "getDeclaredMethod",
                "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;");
        if (getDeclaredMethod == nullptr) {
            error = describePendingException(env);
            return;
        }
        jobjectArray types = env->NewObjectArray(paramCount, classClass, nullptr);
        for (int i = 0; i < paramCount; ++i) {
            jclass type = nullptr;
            if (paramClasses[i] != nullptr) {
                type = env->FindClass(paramClasses[i]);
            } else {
                jclass boxed = env->FindClass("java/lang/Boolean");
                jfieldID primitive = nullptr;
                if (boxed != nullptr) {
                    primitive = env->GetStaticFieldID(boxed, "TYPE", "Ljava/lang/Class;");
                }
                if (primitive != nullptr) {
                    type = (jclass) env->GetStaticObjectField(boxed, primitive);
                }
            }
            if (type == nullptr) {
                error = describePendingException(env);
                if (error.empty()) {
                    error = std::string("no parameter type for ") + methodName;
                }
                return;
            }
            env->SetObjectArrayElement(types, i, type);
        }
        jobject method = env->CallObjectMethod(target, getDeclaredMethod,
                env->NewStringUTF(methodName), types);
        if (method == nullptr) {
            error = describePendingException(env);
            if (error.empty()) {
                error = std::string(className) + "#" + methodName + " is not declared";
            }
            return;
        }
        result = env->NewGlobalRef(method);
    }, error);
    return result;
}

// VMRuntime#setHiddenApiExemptions({"L"}) — everything hidden becomes reachable for plain reflection.
// Only a bonus: the two Method objects above already work without it.
bool widenHiddenApiExemptions(JNIEnv* caller, std::string& error) {
    bool widened = false;
    onFreshNativeThread(caller, [&](JNIEnv* env) {
        jclass classClass = env->FindClass("java/lang/Class");
        jclass vmRuntime = env->FindClass("dalvik/system/VMRuntime");
        jclass methodClass = env->FindClass("java/lang/reflect/Method");
        jclass objectClass = env->FindClass("java/lang/Object");
        jclass stringArrayClass = env->FindClass("[Ljava/lang/String;");
        if (classClass == nullptr || vmRuntime == nullptr || methodClass == nullptr
                || objectClass == nullptr || stringArrayClass == nullptr) {
            error = describePendingException(env);
            if (error.empty()) {
                error = "reflection classes are missing";
            }
            return;
        }
        jmethodID getDeclaredMethod = env->GetMethodID(classClass, "getDeclaredMethod",
                "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;");
        jmethodID invoke = env->GetMethodID(methodClass, "invoke",
                "(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;");
        if (getDeclaredMethod == nullptr || invoke == nullptr) {
            error = describePendingException(env);
            return;
        }
        jobjectArray noTypes = env->NewObjectArray(0, classClass, nullptr);
        jobjectArray noArguments = env->NewObjectArray(0, objectClass, nullptr);
        jobjectArray exemptionTypes = env->NewObjectArray(1, classClass, nullptr);
        env->SetObjectArrayElement(exemptionTypes, 0, stringArrayClass);
        jobject getRuntime = env->CallObjectMethod(vmRuntime, getDeclaredMethod,
                env->NewStringUTF("getRuntime"), noTypes);
        jobject setExemptions = env->CallObjectMethod(vmRuntime, getDeclaredMethod,
                env->NewStringUTF("setHiddenApiExemptions"), exemptionTypes);
        if (getRuntime == nullptr || setExemptions == nullptr) {
            error = describePendingException(env);
            if (error.empty()) {
                error = "setHiddenApiExemptions is not declared";
            }
            return;
        }
        jobject runtime = env->CallObjectMethod(getRuntime, invoke, nullptr, noArguments);
        if (runtime == nullptr) {
            error = describePendingException(env);
            if (error.empty()) {
                error = "VMRuntime.getRuntime() returned null";
            }
            return;
        }
        jobjectArray exemption = env->NewObjectArray(1, stringArrayClass, nullptr);
        env->SetObjectArrayElement(exemption, 0, env->NewStringUTF("L"));
        jobjectArray arguments = env->NewObjectArray(1, objectClass, nullptr);
        env->SetObjectArrayElement(arguments, 0, exemption);
        env->CallObjectMethod(setExemptions, invoke, runtime, arguments);
        error = describePendingException(env);
        if (!error.empty()) {
            return;
        }
        widened = true;
    }, error);
    return widened;
}

Engine engine;
std::mutex engineLock;

} // namespace

extern "C" {

JNIEXPORT jboolean JNICALL
Java_dev_bloodframe_overlay_Native_init(JNIEnv* env, jclass, jstring modelPath, jint width,
                                        jint height, jint generation, jfloat flowScale,
                                        jint performance, jint fp16) {
    std::lock_guard<std::mutex> lock(engineLock);
    if (modelPath == nullptr) {
        return JNI_FALSE;
    }
    const char* path = env->GetStringUTFChars(modelPath, nullptr);
    bool ok = engine.initialize(path, width, height, generation, flowScale, performance, fp16);
    env->ReleaseStringUTFChars(modelPath, path);
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_dev_bloodframe_overlay_Native_setSurface(JNIEnv* env, jclass, jobject surface, jint width,
                                              jint height) {
    std::lock_guard<std::mutex> lock(engineLock);
    if (surface == nullptr || !engine.initialized.load()) {
        return;
    }
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (window == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> surfaceLock(engine.surfaceMutex);
        if (engine.nextWindow != nullptr) {
            ANativeWindow_release(engine.nextWindow);
        }
        engine.nextWindow = window;
        engine.clearRequested = false;
    }
    if (!engine.running.exchange(true)) {
        engine.renderThread = std::thread([] { engine.renderLoop(); });
    }
}

JNIEXPORT void JNICALL
Java_dev_bloodframe_overlay_Native_clearSurface(JNIEnv*, jclass) {
    std::lock_guard<std::mutex> lock(engineLock);
    {
        std::lock_guard<std::mutex> surfaceLock(engine.surfaceMutex);
        engine.clearRequested = true;
    }
}

JNIEXPORT void JNICALL
Java_dev_bloodframe_overlay_Native_onCapture(JNIEnv* env, jclass, jobject buffer, jlong) {
    if (buffer == nullptr) {
        return;
    }
    AHardwareBuffer* nativeBuffer = AHardwareBuffer_fromHardwareBuffer(env, buffer);
    if (nativeBuffer == nullptr) {
        return;
    }
    AHardwareBuffer_acquire(nativeBuffer);
    std::lock_guard<std::mutex> lock(engine.captureMutex);
    if (!engine.initialized.load()) {
        AHardwareBuffer_release(nativeBuffer);
        return;
    }
    if (engine.pendingCapture != nullptr) {
        AHardwareBuffer_release(engine.pendingCapture);
    }
    engine.pendingCapture = nativeBuffer;
}

JNIEXPORT jstring JNICALL
Java_dev_bloodframe_overlay_Native_diagnostics(JNIEnv* env, jclass) {
    std::lock_guard<std::mutex> lock(engineLock);
    char text[1024]{};
    if (engine.diagnostics == nullptr || engine.diagnostics(text, sizeof(text)) != 0) {
        return env->NewStringUTF("not initialized");
    }
    return env->NewStringUTF(text);
}

JNIEXPORT jstring JNICALL
Java_dev_bloodframe_overlay_Native_lastError(JNIEnv* env, jclass) {
    std::lock_guard<std::mutex> lock(engineLock);
    return env->NewStringUTF(engine.lastError.c_str());
}

JNIEXPORT jboolean JNICALL
Java_dev_bloodframe_overlay_Native_exemptHiddenApis(JNIEnv* env, jclass) {
    std::string error;
    bool widened = widenHiddenApiExemptions(env, error);
    if (widened) {
        LOGI("hidden API exemptions widened");
    } else {
        LOGW("hidden API exemptions refused: %s", error.c_str());
        g_hiddenApiError += "exemptions: " + error + "; ";
    }
    return widened ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jobject JNICALL
Java_dev_bloodframe_overlay_Native_windowSurfaceControlMethod(JNIEnv* env, jclass) {
    std::string error;
    jobject method = hiddenDeclaredMethod(env, "android/view/ViewRootImpl", "getSurfaceControl",
                                          nullptr, 0, error);
    if (method == nullptr) {
        LOGW("ViewRootImpl#getSurfaceControl lookup failed: %s", error.c_str());
        g_hiddenApiError += "getSurfaceControl: " + error + "; ";
    }
    return method;
}

JNIEXPORT jobject JNICALL
Java_dev_bloodframe_overlay_Native_setSkipScreenshotMethod(JNIEnv* env, jclass) {
    static const char* const params[] = {"android/view/SurfaceControl", nullptr};
    std::string error;
    jobject method = hiddenDeclaredMethod(env, "android/view/SurfaceControl$Transaction",
                                          "setSkipScreenshot", params, 2, error);
    if (method == nullptr) {
        LOGW("SurfaceControl.Transaction#setSkipScreenshot lookup failed: %s", error.c_str());
        g_hiddenApiError += "setSkipScreenshot: " + error + "; ";
    }
    return method;
}

JNIEXPORT jstring JNICALL
Java_dev_bloodframe_overlay_Native_hiddenApiDiagnostics(JNIEnv* env, jclass) {
    return env->NewStringUTF(g_hiddenApiError.c_str());
}

JNIEXPORT void JNICALL
Java_dev_bloodframe_overlay_Native_shutdown(JNIEnv*, jclass) {
    std::lock_guard<std::mutex> lock(engineLock);
    engine.releaseAll();
}

} // extern "C"
