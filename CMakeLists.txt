cmake_minimum_required(VERSION 3.21)
project(framegrab VERSION 0.2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/dist)

if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
  message(FATAL_ERROR "This is the Steam Frame build (ARM64 Linux).")
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(CAIRO REQUIRED cairo)
pkg_check_modules(FREETYPE REQUIRED freetype2)
pkg_check_modules(VULKAN REQUIRED vulkan)
pkg_check_modules(SDL2 REQUIRED sdl2)
find_program(GLSLANG glslangValidator REQUIRED)

# libusb and libjpeg-turbo are built into the program by deps.sh. SDL2, cairo, FreeType, Vulkan and the C library come
# from SteamOS. -fsigned-char: plain char is unsigned on ARM, and nothing here should depend on that.
set(DEPS ${CMAKE_SOURCE_DIR}/build/deps)
if(NOT EXISTS ${DEPS}/lib/libusb-1.0.a OR NOT EXISTS ${DEPS}/lib/libturbojpeg.a)
  message(FATAL_ERROR "Run deps.sh first (build.sh does).")
endif()
add_compile_definitions(FRAMEGRAB_VERSION="${PROJECT_VERSION}")
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -fsigned-char -fvisibility=hidden -O2)
add_link_options(-static-libstdc++ -static-libgcc -Wl,--as-needed)
include_directories(src ${DEPS}/include ${DEPS}/include/libusb-1.0 ${CAIRO_INCLUDE_DIRS} ${FREETYPE_INCLUDE_DIRS}
                    ${VULKAN_INCLUDE_DIRS} ${SDL2_INCLUDE_DIRS} ${CMAKE_BINARY_DIR}/shaders)

# GPU shaders: src/shaders/<file> becomes build/shaders/<stem>.h holding const uint32_t <stem>_spv[].
# glslangValidator comes from the glslang-tools package. Shared code can live in src/shaders/*.glsl (#include).
file(GLOB SHADER_INCLUDES ${CMAKE_SOURCE_DIR}/src/shaders/*.glsl)
function(add_shader_file stem file)
  set(out ${CMAKE_BINARY_DIR}/shaders/${stem}.h)
  add_custom_command(OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/shaders
    COMMAND ${GLSLANG} -V --target-env vulkan1.1 ${ARGN} --vn ${stem}_spv -o ${out} ${CMAKE_SOURCE_DIR}/src/shaders/${file}
    DEPENDS ${CMAKE_SOURCE_DIR}/src/shaders/${file} ${SHADER_INCLUDES}
    VERBATIM)
  set_property(GLOBAL APPEND PROPERTY FRAMEGRAB_SHADERS ${out})
endfunction()
add_shader_file(present_vert present.vert)
add_shader_file(present_frag present.frag)
add_shader_file(sharpen_buf sharpen_buf.comp)
add_shader_file(sharpen_img sharpen_img.comp)
# Smooth motion (src/motion.cpp).
add_shader_file(shrink_r16 shrink_r16.comp)
add_shader_file(shrink_rgba16 shrink_rgba16.comp)
add_shader_file(search search.comp)
add_shader_file(search_shared search_shared.comp)
add_shader_file(tidy tidy.comp)
add_shader_file(inbetween inbetween.comp)
get_property(SHADER_HEADERS GLOBAL PROPERTY FRAMEGRAB_SHADERS)
add_custom_target(shaders DEPENDS ${SHADER_HEADERS})

set(CORE_SRC src/app.cpp src/capture.cpp src/capture_usb.cpp src/capture_v4l2.cpp src/capture_test.cpp src/convert.cpp
             src/uvc.cpp src/font.cpp src/settings.cpp src/panel.cpp src/sharpen.cpp src/pacing.cpp)
add_library(core STATIC ${CORE_SRC})
target_link_libraries(core PUBLIC ${DEPS}/lib/libturbojpeg.a ${DEPS}/lib/libusb-1.0.a ${CAIRO_LIBRARIES}
                      ${FREETYPE_LIBRARIES} Threads::Threads)

# GPU steps on the video, on their own so the tests can use them without a window: smooth motion
# (src/motion.cpp) and sharpening (src/vksharpen.cpp), which smooth motion also uses on each card frame.
add_library(motion STATIC src/motion.cpp src/vksharpen.cpp)
target_include_directories(motion PRIVATE ${CMAKE_BINARY_DIR})  # "shaders/<stem>.h"
add_dependencies(motion shaders)
target_link_libraries(motion PUBLIC core ${VULKAN_LIBRARIES})

add_executable(framegrab src/main.cpp src/render.cpp src/audio.cpp src/smooth.cpp)
add_dependencies(framegrab shaders)
target_link_libraries(framegrab PRIVATE core motion ${SDL2_LIBRARIES} ${VULKAN_LIBRARIES} ${CMAKE_DL_LIBS})
add_custom_command(TARGET framegrab POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/third_party/fonts/Barlow ${CMAKE_SOURCE_DIR}/dist/fonts
  COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/packaging/art/icon.png ${CMAKE_SOURCE_DIR}/dist/framegrab.png
  VERBATIM)

# Offline tests: no window, no capture card.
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

# The GPU sharpening on whatever Vulkan device is there (lavapipe on the build machine, the Adreno on a Frame): checks
# it against the CPU's answer and times it. Runs on a Frame over SSH as it is (it's in frame-test-kit.tar.gz).
add_executable(test_sharpen tests/test_sharpen.cpp)
target_link_libraries(test_sharpen PRIVATE core motion ${VULKAN_LIBRARIES})
add_dependencies(test_sharpen framegrab shaders)
