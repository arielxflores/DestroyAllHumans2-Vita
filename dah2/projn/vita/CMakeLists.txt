cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
  endif()
endif()

project(dah2_vita C)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "Destroy All Humans! 2")
set(VITA_TITLEID  "DAHV00002")
set(VITA_VERSION  "01.00")
# Extended memory mode: the guest alone is ~153 MB.
set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")

set(PROJ ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(XR   ${PROJ}/../../ext/xboxrecomp)

# Every translation unit: r9 holds the guest register file (RECOMP_CTX_REG).
set(COMMON_FLAGS "-ffixed-r9 -DRECOMP_CTX_REG -DWIN32_LEAN_AND_MEAN -DNOMINMAX -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -fno-strict-aliasing -fsigned-char")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${COMMON_FLAGS}")
set(CMAKE_C_STANDARD 11)

file(GLOB GEN_SOURCES ${PROJ}/src/recomp/gen/*.c)
set(KERNEL_SOURCES
  kernel_path.c kernel_pool.c kernel_rtl.c kernel_memory.c kernel_file.c
  kernel_thread.c kernel_sync.c kernel_hal.c kernel_xbox.c kernel_ob.c
  kernel_io.c kernel_crypto.c kernel_thunks.c kernel_bridge.c
  xbox_memory_layout.c guest_vmem.c icall_feedback.c recomp_trace.c
  nv2a_pb_scan.c nv2a_pb_exec.c nv2a_vsh_interp.c nv2a_combiner.c nv2a_glq.c)
list(TRANSFORM KERNEL_SOURCES PREPEND ${XR}/src/kernel/)
set(RUNTIME_SOURCES ${KERNEL_SOURCES}
  ${XR}/src/platform/win32_compat.c ${XR}/src/platform/recomp_hostctx.c)
set(PROJECT_SOURCES
  ${PROJ}/src/vita_main.c ${PROJ}/src/vita_present.c ${PROJ}/src/dah2_shc_list.c
  ${PROJ}/src/recomp_manual.c ${PROJ}/src/vita_compat.c ${PROJ}/src/vita_prof.c ${PROJ}/src/vita_bench.c ${PROJ}/src/vita_pgo.c ${PROJ}/src/vita_gpu.c
  ${PROJ}/src/dah2_audio.c ${PROJ}/src/vita_pad.c ${PROJ}/src/vita_sdkfix.c ${PROJ}/src/vita_msg.c)
set(HLE_SOURCES
  ${PROJ}/src/dah2_glyphs.c ${PROJ}/src/dah2_hle.c ${PROJ}/src/dah2_dsound.c ${PROJ}/src/dah2_input.c ${PROJ}/src/dah2_d3d.c ${PROJ}/src/dah2_math.c ${PROJ}/src/dah2_movie.c
  ${PROJ}/src/dah2_settings.c)

# Generated code: no auto-vectorisation. On the Cortex-A9 its "SLP" pass turned
# plain register spills into store-to-stack, NEON load, NEON store sequences
# (and NEON-to-core moves stall the pipeline); without it the code is 10%
# smaller and does less.
# -fno-math-errno: sqrt() is one VSQRT, without the errno check and libm call.
#
# Profile-guided optimisation (build 28 on): DAH2_PGO=gen makes a training
# build -- every object counts how often each of its branches goes which way,
# and vita_pgo.c writes the counts to ux0:data/dah2/pgo -- and DAH2_PGO=use
# compiles with those counts (pgo/place.sh puts the .gcda files next to the
# objects first). Code that the training never ran is compiled as it would be
# without a profile (-fprofile-partial-training), not shrunk.
set(DAH2_PGO "" CACHE STRING "profile-guided optimisation: gen (training build), use, or empty")
set(PGO_OPTS "")
set(PGO_GEN_EXTRA "")
if(DAH2_PGO STREQUAL "gen")
  set(PGO_OPTS "-fprofile-generate;-fprofile-info-section=gcov_info;-fno-profile-values;-fprofile-update=single;-DDAH2_PGO_GEN")
elseif(DAH2_PGO STREQUAL "use")
  # -fprofile-use also turns the vectorisers back on (and the costlier cost
  # model) unless each is set explicitly -- the -fno-tree-vectorize umbrella
  # does not count -- which in build 29 turned ~80000 pairs of guest-register
  # stores into NEON vst1. Keep each kind of code as it was without the profile.
  set(PGO_OPTS "-fprofile-use;-fprofile-partial-training;-fprofile-correction;-Wno-coverage-mismatch;-Wno-missing-profile;-fvect-cost-model=very-cheap")
  set(PGO_GEN_EXTRA "-fno-tree-loop-vectorize;-fno-tree-slp-vectorize")
endif()
# DAH2_LTO=ON: link-time optimisation, so a hot small function can be inlined
# into its callers in other files (each translated call otherwise stores the
# guest registers to the register file and loads them back on both sides).
option(DAH2_LTO "link-time optimisation" OFF)
# DAH2_PROF_HOOKS=OFF: no sampling-profiler bookkeeping in translated code
option(DAH2_PROF_HOOKS "sampling profiler hooks in translated code" ON)
# DAH2_RELEASE=ON: the defaults for playing rather than testing -- no boot
# micro-benchmarks, no sampling profiler (env.txt can still turn them on)
option(DAH2_RELEASE "release defaults" OFF)
if(DAH2_RELEASE)
  add_definitions(-DDAH2_RELEASE)
endif()
if(NOT DAH2_PROF_HOOKS)
  add_definitions(-DRECOMP_NO_PROF_HOOKS)
endif()
set(LTO_OPTS "")
if(DAH2_LTO)
  set(LTO_OPTS "-flto")
endif()
# DAH2_INLINE_AUTO=N (build 42): GCC's limit for inlining a function not
# declared inline (--param max-inline-insns-auto, 15 at -O2). Translated
# functions are never declared inline, and every call between them costs a
# write-back of the guest registers it changed, the return address on the
# guest stack and a reload after; a larger limit lets the link-time inliner
# take the small ones at hot call sites (it runs after the profile is read,
# so the profile still fits).
set(DAH2_INLINE_AUTO "" CACHE STRING "max-inline-insns-auto for translated code (empty: GCC's default)")
set(INLINE_OPTS "")
if(DAH2_INLINE_AUTO)
  set(INLINE_OPTS "--param=max-inline-insns-auto=${DAH2_INLINE_AUTO}")
endif()
set(GEN_OPTS -w -O2 -fno-tree-vectorize -fno-math-errno -DRECOMP_MEM_PLAIN ${PGO_OPTS} ${PGO_GEN_EXTRA} ${LTO_OPTS} ${INLINE_OPTS})
set(HLE_OPTS -w -O2 -fno-math-errno -DRECOMP_MEM_PLAIN ${PGO_OPTS} ${LTO_OPTS})
set(RT_OPTS -w -O2 ${PGO_OPTS} ${LTO_OPTS})
set_source_files_properties(${GEN_SOURCES} PROPERTIES COMPILE_OPTIONS "${GEN_OPTS}")
set_source_files_properties(${HLE_SOURCES} PROPERTIES COMPILE_OPTIONS "${HLE_OPTS}")
set_source_files_properties(${RUNTIME_SOURCES} ${PROJECT_SOURCES} PROPERTIES COMPILE_OPTIONS "${RT_OPTS}")

# DAH2_GEN_CLANG=ON (build 101 on): the translated game code is compiled by clang 21 (clang-gen-cc.sh:
# the flags that make its objects link with gcc's) to bitcode, optimised across all of it by ThinLTO
# in one relocatable link (ld.lld -r -> gen_lto.o: cross-file inlining as gcc's LTO did), and linked
# with the gcc-built rest like any object. DAH2_CLANG_PROFILE: the llvm-profdata profile of the desktop
# training build (../CMakeLists.txt DAH2_CLANG_TRAIN).
option(DAH2_GEN_CLANG "translated game code built by clang + ThinLTO" OFF)
set(DAH2_CLANG "clang-21" CACHE STRING "clang for DAH2_GEN_CLANG")
set(DAH2_LLD "ld.lld-21" CACHE STRING "lld for DAH2_GEN_CLANG's ThinLTO link")
set(DAH2_CLANG_PROFILE "" CACHE FILEPATH "clang profile (llvm-profdata) for the game code")
set(GEN_INCLUDES ${PROJ}/src ${PROJ}/src/recomp ${PROJ}/src/recomp/gen
  ${XR}/include ${XR}/src ${XR}/src/kernel ${XR}/src/platform)
if(DAH2_GEN_CLANG)
  add_library(dah2_gen OBJECT ${GEN_SOURCES})
  target_include_directories(dah2_gen PRIVATE ${GEN_INCLUDES})
  set(GEN_CC_ENV "DAH2_CLANG=${DAH2_CLANG}" "DAH2_CLANG_PROFILE=${DAH2_CLANG_PROFILE}")
  # DAH2_CLANG_TRAIN_VITA=ON with DAH2_PGO=gen: the training run counts the game code on the Vita too
  # (clang's regions -> dah2.profraw beside gcc's .gcda files, vita_pgo.c). Off by default: counting every
  # region of the game code makes its text 4x larger (102t: 47 MB of text, 17 MB of counters -- ~55 MB
  # more than a release build, more than the RAM left beside vitaGL's pools). Without it a training
  # build counts the gcc-built rest only and runs the game code as the release does (desktop profile).
  option(DAH2_CLANG_TRAIN_VITA "count the clang-built game code in a training build" OFF)
  if(DAH2_PGO STREQUAL "gen" AND DAH2_CLANG_TRAIN_VITA)
    list(APPEND GEN_CC_ENV "DAH2_CLANG_PGO_GEN=1")
    add_definitions(-DDAH2_CLANG_PGO_GEN)
  endif()
  set_target_properties(dah2_gen PROPERTIES C_COMPILER_LAUNCHER
    "${CMAKE_COMMAND};-E;env;${GEN_CC_ENV};${CMAKE_CURRENT_SOURCE_DIR}/clang-gen-cc.sh")
  if(DAH2_CLANG_PROFILE)
    set_source_files_properties(${GEN_SOURCES} PROPERTIES OBJECT_DEPENDS "${DAH2_CLANG_PROFILE};${CMAKE_CURRENT_SOURCE_DIR}/clang-gen-cc.sh")
  else()
    set_source_files_properties(${GEN_SOURCES} PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/clang-gen-cc.sh")
  endif()
  set(GEN_LTO_OBJ ${CMAKE_CURRENT_BINARY_DIR}/gen_lto.o)
  set(GEN_LTO_MLLVM -mllvm -meabi=gnu)
  if(DAH2_CLANG_PROFILE)
    list(APPEND GEN_LTO_MLLVM -mllvm -pgso=false)
  endif()
  add_custom_command(OUTPUT ${GEN_LTO_OBJ}
    COMMAND ${DAH2_LLD} -r --lto-O2 --thinlto-jobs=2 --thinlto-cache-dir=${CMAKE_CURRENT_BINARY_DIR}/thinlto-cache
            ${GEN_LTO_MLLVM} -o ${GEN_LTO_OBJ} $<TARGET_OBJECTS:dah2_gen>
    DEPENDS $<TARGET_OBJECTS:dah2_gen> COMMAND_EXPAND_LISTS VERBATIM
    COMMENT "ThinLTO link of the translated game code")
  set_source_files_properties(${GEN_LTO_OBJ} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
  add_executable(dah2 ${PROJECT_SOURCES} ${HLE_SOURCES} ${RUNTIME_SOURCES} ${GEN_LTO_OBJ})
  add_dependencies(dah2 dah2_gen)
else()
  add_executable(dah2 ${PROJECT_SOURCES} ${HLE_SOURCES} ${RUNTIME_SOURCES} ${GEN_SOURCES})
endif()
target_include_directories(dah2 PRIVATE ${GEN_INCLUDES})
target_link_libraries(dah2
  -Wl,--wrap=sceKernelCreateThread
  -Wl,--wrap=_write_r -Wl,--wrap=_exit -Wl,--wrap=abort
  -Wl,--wrap=pte_cancellable_wait -Wl,--wrap=pte_osSemaphorePost
  -Wl,--wrap=clock_gettime -Wl,--wrap=gettimeofday
  -Wl,--wrap=fprintf -Wl,--wrap=vfprintf -Wl,--wrap=printf -Wl,--wrap=vprintf -Wl,--wrap=fputs
  -Wl,--wrap=puts -Wl,--wrap=fwrite -Wl,--wrap=fputc -Wl,--wrap=putchar
  -Wl,--start-group
  vitaGL vitashark SceShaccCg_stub mathneon SceGxm_stub SceCommonDialog_stub SceIme_stub
  SceDisplay_stub SceAudio_stub SceAvPlayer_stub SceCtrl_stub SceTouch_stub ScePower_stub SceAppMgr_stub
  SceAppUtil_stub SceSysmodule_stub SceKernelDmacMgr_stub SceRtc_stub
  ${CMAKE_CURRENT_SOURCE_DIR}/libperf/libScePerf_stub_weak.a
  stdc++ pthread m c
  -Wl,--end-group)
if(DAH2_PGO STREQUAL "gen")
  target_link_libraries(dah2 gcov)
  if(DAH2_GEN_CLANG AND DAH2_CLANG_TRAIN_VITA)
    # clangpgo/build-profile-rt.sh (psp2-tooling's, with a sys/mman.h for the vitasdk's newlib)
    target_link_libraries(dah2 ${CMAKE_CURRENT_SOURCE_DIR}/clangpgo/libclang_rt.profile-vita.a)
  endif()
endif()
if(DAH2_LTO)
  target_link_options(dah2 PRIVATE -flto=2 -flto-partition=balanced -O2 -w ${INLINE_OPTS})
endif()
# build 131: line tables (-g1) for the runtime and the port's own code, so a psp2prof capture maps to source
# lines (tools/p2pf_lines.py). -g does not change the code GCC makes; the eboot carries no debug sections.
option(DAH2_LINES "line tables for the runtime" ON)
if(DAH2_LINES)
  set_property(SOURCE ${RUNTIME_SOURCES} ${PROJECT_SOURCES} APPEND PROPERTY COMPILE_OPTIONS -g1)
  target_link_options(dah2 PRIVATE -g1)
endif()

# the hardware-counter report's user module (does nothing without libperf.skprx); left out of release packages
option(DAH2_PMU "package libperf.suprx (copy it from bythos14/libperf into libperf/ first)" OFF)
set(DAH2_PMU_FILE "")
if(DAH2_PMU)
  set(DAH2_PMU_FILE FILE ${CMAKE_CURRENT_SOURCE_DIR}/libperf/libperf.suprx libperf.suprx)
endif()
vita_create_self(eboot.bin dah2 UNSAFE)
vita_create_vpk(dah2.vpk ${VITA_TITLEID} eboot.bin
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/icon0.png sce_sys/icon0.png
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/bg0.png sce_sys/livearea/contents/bg0.png
  FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/frame1.png sce_sys/livearea/contents/frame1.png
  ${DAH2_PMU_FILE}
)
