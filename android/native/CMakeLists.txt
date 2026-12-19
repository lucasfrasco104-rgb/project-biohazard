cmake_minimum_required(VERSION 3.22)
project(re7recomp C CXX)
set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
option(W64_LAZY_JIT "Clean-room on-device Cranelift ARM64 JIT (zero lifted game code)" ON)
set(DXVK_SOURCE "${ROOT}/build/dxvk-src" CACHE PATH "DXVK 1.9.2 prepared by gfx/dxvk/prepare.py + shaders.py")
set(DXVK_269_SOURCE "${ROOT}/build/dxvk-269" CACHE PATH "DXVK 2.6.9 GPLALL prepared by gfx/dxvk/prepare_269.py")
set(DXVK_1103_SOURCE "${ROOT}/build/dxvk-1103" CACHE PATH "DXVK 1.10.3-async prepared by gfx/dxvk/prepare_1103.py + shaders.py")
set(DXVK_321_SOURCE "${ROOT}/build/dxvk-321" CACHE PATH "DXVK 3.2.1 prepared by gfx/dxvk/prepare_321.py")
set(DXVK_271_SOURCE "${ROOT}/build/dxvk-271" CACHE PATH "DXVK 2.7.1 prepared by gfx/dxvk/prepare_271.py")
set(DXVK_311_SOURCE "${ROOT}/build/dxvk-311" CACHE PATH "DXVK 3.1.1 prepared by gfx/dxvk/prepare_311.py")
set(DXVK_173_SOURCE "${ROOT}/build/dxvk-173" CACHE PATH "DXVK 1.7.3 prepared by gfx/dxvk/prepare_173.py + shaders.py")
set(DXVK_172_SOURCE "${ROOT}/build/dxvk-172" CACHE PATH "DXVK 1.7.2 prepared by gfx/dxvk/prepare_172.py + shaders.py")
set(DXVK_155_SOURCE "${ROOT}/build/dxvk-155" CACHE PATH "DXVK 1.5.5 prepared by gfx/dxvk/prepare_155.py + shaders.py")
set(DXVK_320_SOURCE "${ROOT}/build/dxvk-320" CACHE PATH "DXVK 3.2.0 prepared by gfx/dxvk/prepare_320.py")
set(DXVK_310_SOURCE "${ROOT}/build/dxvk-310" CACHE PATH "DXVK 3.1.0 prepared by gfx/dxvk/prepare_310.py")
set(DXVK_270_SOURCE "${ROOT}/build/dxvk-270" CACHE PATH "DXVK 2.7.0 prepared by gfx/dxvk/prepare_270.py")
set(DXVK_262_SOURCE "${ROOT}/build/dxvk-262" CACHE PATH "DXVK 2.6.2 prepared by gfx/dxvk/prepare_262.py")
set(DXVK_PAN_SOURCE "${ROOT}/build/dxvk-pan" CACHE PATH "panDXVK 1.10 Mali prepared by gfx/dxvk/prepare_pan.py + shaders.py")
set(RE2_JIT_LIB "${ROOT}/jit/target/aarch64-linux-android/release/libre2jit.a" CACHE FILEPATH "Cranelift ARM64 static library for Lazy JIT")

# Ensure every shared library (SDL3, libmain, DXVK backends, adrenotools hooks) is 16-KiB ELF page aligned for Android 15+.
add_link_options("-Wl,-z,max-page-size=16384")

set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(${ROOT}/third_party/SDL3-3.2.12 sdl3)

# Switchable DXVK shared backend plugins:
# libhp_dxvk_192.so + libhp_dxvk_269.so + libhp_dxvk_1103.so + libhp_dxvk_321.so + libhp_dxvk_271.so + libhp_dxvk_311.so + libhp_dxvk_173.so + libhp_dxvk_172.so + libhp_dxvk_155.so + libhp_dxvk_pan.so + libhp_dxvk_320.so + libhp_dxvk_310.so + libhp_dxvk_270.so + libhp_dxvk_262.so
add_subdirectory(${ROOT}/gfx/dxvk dxvk_192)
if(EXISTS "${DXVK_269_SOURCE}/PREPARE_269_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_269 dxvk_269)
endif()
if(EXISTS "${DXVK_1103_SOURCE}/PREPARE_1103_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_1103 dxvk_1103)
endif()
if(EXISTS "${DXVK_321_SOURCE}/PREPARE_321_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_321 dxvk_321)
endif()
if(EXISTS "${DXVK_271_SOURCE}/PREPARE_271_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_271 dxvk_271)
endif()
if(EXISTS "${DXVK_311_SOURCE}/PREPARE_311_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_311 dxvk_311)
endif()
if(EXISTS "${DXVK_173_SOURCE}/PREPARE_173_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_173 dxvk_173)
endif()
if(EXISTS "${DXVK_172_SOURCE}/PREPARE_172_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_172 dxvk_172)
endif()
if(EXISTS "${DXVK_155_SOURCE}/PREPARE_155_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_155 dxvk_155)
endif()
if(EXISTS "${DXVK_320_SOURCE}/PREPARE_320_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_320 dxvk_320)
endif()
if(EXISTS "${DXVK_310_SOURCE}/PREPARE_310_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_310 dxvk_310)
endif()
if(EXISTS "${DXVK_270_SOURCE}/PREPARE_270_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_270 dxvk_270)
endif()
if(EXISTS "${DXVK_262_SOURCE}/PREPARE_262_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_262 dxvk_262)
endif()
if(EXISTS "${DXVK_PAN_SOURCE}/PREPARE_PAN_SHA256")
  add_subdirectory(${ROOT}/gfx/dxvk_pan dxvk_pan)
endif()

set(ADRENO_DIR "")
if(EXISTS ${ROOT}/third_party/libadrenotools/CMakeLists.txt)
  set(ADRENO_DIR ${ROOT}/third_party/libadrenotools)
  add_subdirectory(${ADRENO_DIR} adrenotools)
endif()

file(GLOB RT_SOURCES CONFIGURE_DEPENDS ${ROOT}/runtime/src/*.c)
add_library(main SHARED ${CMAKE_CURRENT_SOURCE_DIR}/android_main.c ${CMAKE_CURRENT_SOURCE_DIR}/prefetch.c ${CMAKE_CURRENT_SOURCE_DIR}/aux_gate.c ${CMAKE_CURRENT_SOURCE_DIR}/vk_driver.cpp
    ${RT_SOURCES} ${ROOT}/runtime/include/eh64.c)
target_include_directories(main PRIVATE ${ROOT}/runtime/include ${ROOT}/runtime/src ${ROOT}/gfx ${ROOT}/third_party/stb)
if(W64_LAZY_JIT)
  target_compile_definitions(main PRIVATE W64_LAZY_JIT=1)
endif()
if(ADRENO_DIR)
  target_compile_definitions(main PRIVATE RE2_ADRENOTOOLS=1)
  target_link_libraries(main PRIVATE adrenotools)
  target_link_options(main PRIVATE "-Wl,--exclude-libs,libadrenotools.a:liblinkernsbypass.a")
endif()
target_compile_options(main PRIVATE $<$<COMPILE_LANGUAGE:C>:-O3 -march=armv8.2-a+dotprod+fp16 -flto=thin -fvisibility=hidden -g -fwrapv -fno-strict-aliasing -ffp-contract=off -fsigned-char -Wno-unused-function>
    $<$<COMPILE_LANGUAGE:CXX>:-O3 -march=armv8.2-a+dotprod+fp16 -flto=thin -fvisibility=hidden -std=c++17 -w>)
target_link_options(main PRIVATE "-flto=thin")
target_link_libraries(main PRIVATE SDL3::SDL3-shared vulkan log android mediandk m)
if(W64_LAZY_JIT)
  target_link_libraries(main PRIVATE "${RE2_JIT_LIB}" dl)
endif()
set_target_properties(main PROPERTIES LINKER_LANGUAGE CXX)

# Cutscene conversion engine (libhp_cutscene.so): FFmpeg LGPL minimal
# decode (ASF/VC-1/WMA) + MediaCodec H.264/AAC encode. Built ONLY
# when the pinned FFmpeg was fetched (HP_CUTSCENE_FFMPEG=1 in
# tools/fetch_deps.sh) and cross-compiled into
# third_party/ffmpeg-android by tools/build_ffmpeg_android.sh.
# Without it the APK simply has no engine and the launcher reports
# that plainly (fail-loud) instead of pretending to convert.
set(FFMPEG_ANDROID_DIR "${ROOT}/third_party/ffmpeg-android")
if(EXISTS "${FFMPEG_ANDROID_DIR}/lib/libavcodec.a")
  add_library(hp_cutscene SHARED ${CMAKE_CURRENT_SOURCE_DIR}/cutscene_jni.c)
  target_include_directories(hp_cutscene PRIVATE ${FFMPEG_ANDROID_DIR}/include)
  target_compile_options(hp_cutscene PRIVATE -O2 -fvisibility=hidden -Wall)
  # Bind FFmpeg globals locally: its aarch64 NEON asm uses adrp/add
  # against ff_tx_tab_* (non-preemptible only with hidden visibility
  # in the FFmpeg build + -Bsymbolic here; CI 50551291697).
  target_link_options(hp_cutscene PRIVATE -Wl,-Bsymbolic)
  target_link_libraries(hp_cutscene PRIVATE
      ${FFMPEG_ANDROID_DIR}/lib/libavformat.a
      ${FFMPEG_ANDROID_DIR}/lib/libavcodec.a
      ${FFMPEG_ANDROID_DIR}/lib/libswresample.a
      ${FFMPEG_ANDROID_DIR}/lib/libswscale.a
      ${FFMPEG_ANDROID_DIR}/lib/libavutil.a
      mediandk log android z m)
  message(STATUS "hp_cutscene: FFmpeg found, cutscene conversion engine ON")
else()
  message(STATUS "hp_cutscene: third_party/ffmpeg-android absent, conversion engine OFF (launcher reports engine missing)")
endif()
