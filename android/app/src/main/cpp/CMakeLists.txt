cmake_minimum_required(VERSION 3.22)
project(mp2native CXX)
set(CMAKE_CXX_STANDARD 17)
set(RT ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../runtime)
if(NOT LIFTED_DIR)
  message(FATAL_ERROR "LIFTED_DIR (generated lifted_*.cpp and layout.inc) is required: run the lifter first (.github/workflows)")
endif()
set(RUNTIME_SRC
  jni_main.cpp
  ${RT}/guest.cpp ${RT}/imports.cpp ${RT}/loader.cpp ${RT}/heap.cpp ${RT}/rt.cpp ${RT}/fmt.cpp ${RT}/kernel32.cpp
  ${RT}/kernel32_more.cpp ${RT}/advapi32.cpp ${RT}/user32.cpp ${RT}/gdi32.cpp ${RT}/misc.cpp ${RT}/d3d9stub.cpp ${RT}/d3d8.cpp ${RT}/d3d8_gl.cpp ${RT}/d3d8_rq.cpp ${RT}/d3d8_sm1.cpp ${RT}/gles_ctx.cpp ${RT}/dsound.cpp ${RT}/dinput.cpp ${RT}/fscache.cpp ${RT}/bink.cpp ${RT}/eh.cpp ${RT}/widescreen.cpp ${RT}/skinning.cpp ${RT}/hotpaths.cpp
  ${RT}/launch.cpp)
file(GLOB LIFTED_SRC ${LIFTED_DIR}/lifted_*.cpp)
add_library(mp2native SHARED ${RUNTIME_SRC} ${LIFTED_SRC})
target_include_directories(mp2native PRIVATE ${RT} ${LIFTED_DIR})
# MP2_TRACE: per-thread ring of the last guest functions, printed with fatal errors (bring-up)
target_compile_definitions(mp2native PRIVATE MP2_TRACE=1)
target_compile_options(mp2native PRIVATE -O2 -fno-strict-aliasing -w -fno-emulated-tls)
target_link_libraries(mp2native android log aaudio EGL GLESv3)
# Bink movies: FFmpeg's Bink decoders (tools/build_ffmpeg.sh, built in CI); without them movies are skipped
if(FFMPEG_DIR AND EXISTS ${FFMPEG_DIR}/lib/libavcodec.a)
  target_include_directories(mp2native PRIVATE ${FFMPEG_DIR}/include)
  target_compile_definitions(mp2native PRIVATE MP2_FFMPEG=1)
  target_link_libraries(mp2native ${FFMPEG_DIR}/lib/libavformat.a ${FFMPEG_DIR}/lib/libavcodec.a ${FFMPEG_DIR}/lib/libavutil.a m)
  # FFmpeg's aarch64 assembly addresses its tables directly: bind them inside the library
  target_link_options(mp2native PRIVATE -Wl,-Bsymbolic)
  message(STATUS "Bink movies: FFmpeg from ${FFMPEG_DIR}")
endif()
