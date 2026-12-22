cmake_minimum_required(VERSION 3.24)
project(doom_tda_amd_pt_layer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(VULKAN_HEADERS_INCLUDE "${CMAKE_SOURCE_DIR}/.toolchain/Vulkan-Headers/include" CACHE PATH "Path to Vulkan-Headers/include")

add_library(VkLayer_doom_tda_amd_pt SHARED
    src/config.cpp
    src/spirv_inspect.cpp
    src/spirv_patch.cpp
    src/benchmark.cpp
    src/layer.cpp
    layer/layer.def
)

target_include_directories(VkLayer_doom_tda_amd_pt PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${VULKAN_HEADERS_INCLUDE}"
)

target_compile_definitions(VkLayer_doom_tda_amd_pt PRIVATE
    VK_USE_PLATFORM_WIN32_KHR
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)

target_compile_options(VkLayer_doom_tda_amd_pt PRIVATE
    -O2
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-missing-field-initializers
)

# Zero non-system DLL dependencies: static libgcc, libstdc++, winpthread; only Windows UCRT + Win32 libs
target_link_options(VkLayer_doom_tda_amd_pt PRIVATE
    -static-libgcc
    -static-libstdc++
    -Wl,-Bstatic
    -lwinpthread
    -Wl,-Bdynamic
    -Wl,--enable-stdcall-fixup
)

target_link_libraries(VkLayer_doom_tda_amd_pt PRIVATE
    gdi32
    user32
    winmm
)

set_target_properties(VkLayer_doom_tda_amd_pt PROPERTIES
    PREFIX ""
    OUTPUT_NAME "VkLayer_doom_tda_amd_pt"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/dist"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/dist"
)

add_custom_command(TARGET VkLayer_doom_tda_amd_pt POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/layer/VkLayer_doom_tda_amd_pt.json"
        "${CMAKE_SOURCE_DIR}/dist/VkLayer_doom_tda_amd_pt.json"
)

# Standalone offline SPIR-V patcher test harness (for spirv-val verification over real dumped shaders)
add_executable(test_spirv_patcher
    tools/test_spirv_patcher.cpp
    src/config.cpp
    src/spirv_inspect.cpp
    src/spirv_patch.cpp
)
target_include_directories(test_spirv_patcher PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_definitions(test_spirv_patcher PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_compile_options(test_spirv_patcher PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_link_options(test_spirv_patcher PRIVATE -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)

