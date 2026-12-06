cmake_minimum_required(VERSION 3.18)
project(bhoverlay CXX)

# libbhoverlay.so: the app's native half. It does not link libbloodframe.so: the release library is
# dlopen()ed at run time, exactly like any other host of the Bloodframe C API.
add_library(bhoverlay SHARED overlay_jni.cpp)

target_compile_features(bhoverlay PRIVATE cxx_std_17)
target_include_directories(bhoverlay PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../../../android)

target_compile_options(bhoverlay PRIVATE -Wall -Wextra)
# 16 KiB page-size compatible load segments (Android 15+ devices with 16 KiB pages).
target_link_options(bhoverlay PRIVATE -Wl,-z,max-page-size=16384)
target_link_libraries(bhoverlay PRIVATE android log EGL GLESv3 nativewindow vulkan)
