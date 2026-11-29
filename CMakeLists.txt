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

# GPU compute shaders: src/shaders/<stem>.comp becomes build/shaders/<stem>.h, holding const uint32_t <stem>_spv[].
# glslangValidator comes from the glslang-tools package. Shared code lives in src/shaders/*.glsl (#include).
find_program(GLSLANG glslangValidator REQUIRED)
file(GLOB SHADER_INCLUDES ${CMAKE_SOURCE_DIR}/src/shaders/*.glsl)
function(add_shader stem)
  set(out ${CMAKE_BINARY_DIR}/shaders/${stem}.h)
  add_custom_command(OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/shaders
    COMMAND ${GLSLANG} -V --target-env vulkan1.1 ${ARGN} --vn ${stem}_spv -o ${out}
            ${CMAKE_SOURCE_DIR}/src/shaders/${stem}.comp
    DEPENDS ${CMAKE_SOURCE_DIR}/src/shaders/${stem}.comp ${SHADER_INCLUDES}
    VERBATIM)
  set_property(GLOBAL APPEND PROPERTY FRAMEGRAB_SHADERS ${out})
endfunction()
add_shader(sharpen_buf)
add_shader(sharpen_img)
get_property(SHADER_HEADERS GLOBAL PROPERTY FRAMEGRAB_SHADERS)
add_custom_target(shaders DEPENDS ${SHADER_HEADERS})
include_directories(${CMAKE_BINARY_DIR})

set(CORE_SRC src/app.cpp src/capture.cpp src/capture_usb.cpp src/capture_v4l2.cpp src/capture_test.cpp src/convert.cpp
             src/uvc.cpp src/font.cpp src/settings.cpp src/panel.cpp src/sharpen.cpp)
add_library(core STATIC ${CORE_SRC})
target_link_libraries(core PUBLIC ${DEPS}/lib/libturbojpeg.a ${DEPS}/lib/libusb-1.0.a ${CAIRO_LIBRARIES}
                      ${FREETYPE_LIBRARIES} Threads::Threads)

add_executable(framegrab src/main.cpp src/vkupload.cpp src/vksharpen.cpp src/audio.cpp src/input.cpp)
target_link_libraries(framegrab PRIVATE core openvr_api ${VULKAN_LIBRARIES} ${CMAKE_DL_LIBS})
add_dependencies(framegrab shaders)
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

add_executable(test_pictures tests/test_pictures.cpp)
target_link_libraries(test_pictures PRIVATE core)
add_dependencies(test_pictures framegrab)

# The GPU sharpening on whatever Vulkan device is there (lavapipe on the build machine, the Adreno on a Frame): checks
# it against the CPU's answer and times it. Runs on a Frame over SSH as it is (it's in frame-test-kit.tar.gz).
add_executable(test_sharpen tests/test_sharpen.cpp src/vksharpen.cpp)
target_link_libraries(test_sharpen PRIVATE core ${VULKAN_LIBRARIES})
add_dependencies(test_sharpen framegrab shaders)

# A stand-in for SteamVR, so the real program can run on a machine with no headset. See tests/test_frame_run.sh.
add_library(fake_vrclient SHARED tests/fake_steamvr.cpp)
set_target_properties(fake_vrclient PROPERTIES PREFIX "" OUTPUT_NAME vrclient LIBRARY_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/dist/fake_steamvr)
target_link_libraries(fake_vrclient PRIVATE ${CAIRO_LIBRARIES} ${VULKAN_LIBRARIES} Threads::Threads)
target_link_options(fake_vrclient PRIVATE -Wl,--exclude-libs,ALL)
