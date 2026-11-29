cmake_minimum_required(VERSION 3.21)
project(framegrab VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/dist)

if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
  message(FATAL_ERROR "This is the Steam Frame build (ARM64 Linux): third_party/openvr only has the library for that.")
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(CAIRO REQUIRED cairo)
pkg_check_modules(FREETYPE REQUIRED freetype2)
pkg_check_modules(VULKAN REQUIRED vulkan)
find_program(GLSLANG glslangValidator REQUIRED)

# libusb and libjpeg-turbo are built into the program by deps.sh. cairo, FreeType, Vulkan and the C library come from
# SteamOS. -fsigned-char: plain char is unsigned on ARM, and nothing here should depend on that.
set(DEPS ${CMAKE_SOURCE_DIR}/build/deps)
if(NOT EXISTS ${DEPS}/lib/libusb-1.0.a OR NOT EXISTS ${DEPS}/lib/libturbojpeg.a)
  message(FATAL_ERROR "Run deps.sh first (build.sh does).")
endif()
add_compile_definitions(FRAMEGRAB_VERSION="${PROJECT_VERSION}")
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -fsigned-char -fvisibility=hidden -O2)
add_link_options(-static-libstdc++ -static-libgcc -Wl,--as-needed -Wl,--disable-new-dtags)
include_directories(src third_party/openvr/headers ${DEPS}/include ${DEPS}/include/libusb-1.0 ${CAIRO_INCLUDE_DIRS}
                    ${FREETYPE_INCLUDE_DIRS} ${VULKAN_INCLUDE_DIRS})
link_directories(third_party/openvr/bin/linuxarm64)

# At run time the OpenVR loader is the one SteamVR keeps on the Frame. Valve's prebuilt ARM64 copy in the SDK is only
# for linking and the tests here: it looks for its settings in /data/work, an Android path, so it can't find SteamVR.
set(CMAKE_BUILD_WITH_INSTALL_RPATH ON)
set(CMAKE_INSTALL_RPATH "/opt/steamvr/bin/linuxarm64:\$ORIGIN")

set(CORE_SRC src/app.cpp src/capture.cpp src/capture_usb.cpp src/capture_v4l2.cpp src/capture_test.cpp src/convert.cpp
             src/uvc.cpp src/font.cpp src/settings.cpp src/panel.cpp src/pacing.cpp)
add_library(core STATIC ${CORE_SRC})
target_link_libraries(core PUBLIC ${DEPS}/lib/libturbojpeg.a ${DEPS}/lib/libusb-1.0.a ${CAIRO_LIBRARIES}
                      ${FREETYPE_LIBRARIES} Threads::Threads)

# GPU shaders: src/shaders/<stem>.comp becomes build/shaders/<stem>.h, holding `const uint32_t <stem>_spv[]` (SPIR-V).
set(SHADER_DIR ${CMAKE_BINARY_DIR}/shaders)
file(GLOB SHADER_INCLUDES ${CMAKE_SOURCE_DIR}/src/shaders/*.glsl)
set(SHADER_HEADERS "")
function(add_shader stem)
  set(out ${SHADER_DIR}/${stem}.h)
  add_custom_command(OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
    COMMAND ${GLSLANG} -V --target-env vulkan1.1 ${ARGN} --vn ${stem}_spv -o ${out} ${CMAKE_SOURCE_DIR}/src/shaders/${stem}.comp
    DEPENDS ${CMAKE_SOURCE_DIR}/src/shaders/${stem}.comp ${SHADER_INCLUDES}
    VERBATIM)
  set(SHADER_HEADERS ${SHADER_HEADERS} ${out} PARENT_SCOPE)
endfunction()
# Smooth motion (src/motion.cpp).
add_shader(shrink_r16)
add_shader(shrink_rgba16)
add_shader(search)
add_shader(search_shared)
add_shader(smooth)
add_shader(render)
add_custom_target(shaders DEPENDS ${SHADER_HEADERS})

add_library(motion STATIC src/motion.cpp)
add_dependencies(motion shaders)
target_include_directories(motion PRIVATE ${CMAKE_BINARY_DIR})
target_link_libraries(motion PUBLIC ${VULKAN_LIBRARIES})

add_executable(framegrab src/main.cpp src/vkupload.cpp src/audio.cpp src/input.cpp src/smooth.cpp)
target_link_libraries(framegrab PRIVATE core motion openvr_api ${VULKAN_LIBRARIES} ${CMAKE_DL_LIBS})
add_custom_command(TARGET framegrab POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/third_party/fonts/Barlow ${CMAKE_SOURCE_DIR}/dist/fonts
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/input ${CMAKE_SOURCE_DIR}/dist/input
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/third_party/openvr/bin/linuxarm64/libopenvr_api.so ${CMAKE_SOURCE_DIR}/dist/
  COMMAND $<TARGET_FILE:framegrab> --write-icon ${CMAKE_SOURCE_DIR}/dist/framegrab.png
  VERBATIM)

# Offline tests: no headset, no SteamVR, no capture card.
add_executable(test_core tests/test_core.cpp)
target_link_libraries(test_core PRIVATE core)
add_dependencies(test_core framegrab)  # fonts in dist/

# Smooth motion against the truth, on this machine's GPU (a software one on the build machine).
add_executable(test_motion tests/test_motion.cpp)
target_link_libraries(test_motion PRIVATE core motion)
add_dependencies(test_motion framegrab)

add_executable(test_pictures tests/test_pictures.cpp)
target_link_libraries(test_pictures PRIVATE core)
add_dependencies(test_pictures framegrab)

# A stand-in for SteamVR, so the real program can run on a machine with no headset. See tests/test_frame_run.sh.
add_library(fake_vrclient SHARED tests/fake_steamvr.cpp)
set_target_properties(fake_vrclient PROPERTIES PREFIX "" OUTPUT_NAME vrclient LIBRARY_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/dist/fake_steamvr)
target_link_libraries(fake_vrclient PRIVATE ${CAIRO_LIBRARIES} ${VULKAN_LIBRARIES} Threads::Threads)
target_link_options(fake_vrclient PRIVATE -Wl,--exclude-libs,ALL)
