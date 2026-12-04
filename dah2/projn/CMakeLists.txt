cmake_minimum_required(VERSION 3.20)
project(dah2 C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(XBOXRECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../ext/xboxrecomp" CACHE PATH "toolkit root")
add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)
target_compile_definitions(xbox_kernel PRIVATE RECOMP_ABI_CHECK)
# DAH2_GLQ_DESKTOP=ON (build 104): the renderer's GL calls go through the Vita's GL queue
# (nv2a_glq.c, made inline on the executor's thread) -- for checking frame generation (RECOMP_FG,
# nv2a_glq_fg.inc) on real frames on the PC.
option(DAH2_GLQ_DESKTOP "desktop: GL calls through the GL queue (frame generation checks)" OFF)
if(DAH2_GLQ_DESKTOP)
  target_sources(xbox_kernel PRIVATE ${XBOXRECOMP_DIR}/src/kernel/nv2a_glq.c)
  target_compile_definitions(xbox_kernel PRIVATE GLQ_DESKTOP)
endif()
file(GLOB RECOMP_GEN_SOURCES CONFIGURE_DEPENDS "src/recomp/gen/*.c")
# DAH2_CLANG_TRAIN=ON (clang only): the training build for the Vita's clang-built game code. The
# translated files are compiled as the Vita compiles them where that changes their control flow
# (RECOMP_VITA_SHAPE, no ABI checks) and counted (-fprofile-instr-generate): a clang source-based
# profile names each function and hashes its control flow, not the target, so the counts from this
# desktop run apply to the Vita's objects (llvm21/pgohash.py: 15256 of 15266 functions hash the same).
option(DAH2_CLANG_TRAIN "clang profile training build for the Vita's game code" OFF)
if(DAH2_CLANG_TRAIN)
  set_source_files_properties(${RECOMP_GEN_SOURCES} PROPERTIES COMPILE_OPTIONS "-w;-fno-strict-aliasing;-O2;-DRECOMP_MEM_PLAIN;-DRECOMP_VITA_SHAPE;-fprofile-instr-generate;-fprofile-continuous")
  set_source_files_properties(src/dah2_hle.c src/dah2_dsound.c src/dah2_input.c src/dah2_d3d.c src/dah2_math.c src/dah2_movie.c PROPERTIES COMPILE_OPTIONS "-w;-fno-strict-aliasing;-O2;-DRECOMP_MEM_PLAIN;-DRECOMP_VITA_SHAPE;-Wno-error=implicit-function-declaration;-D__builtin_prefetch(a,b)=((void)(a),(void)(b))")
else()
set_source_files_properties(${RECOMP_GEN_SOURCES} src/dah2_hle.c src/dah2_dsound.c src/dah2_input.c src/dah2_d3d.c src/dah2_math.c src/dah2_movie.c PROPERTIES COMPILE_OPTIONS "-w;-fno-strict-aliasing;-O2;-DRECOMP_ABI_CHECK;-DRECOMP_MEM_PLAIN")
endif()
add_executable(dah2 src/main_linux.c src/recomp_manual.c src/dah2_glyphs.c src/dah2_hle.c src/dah2_dsound.c src/dah2_input.c src/dah2_d3d.c src/dah2_math.c src/dah2_movie.c src/dah2_audio.c src/dah2_settings.c ${RECOMP_GEN_SOURCES})
set_source_files_properties(src/dah2_audio.c PROPERTIES COMPILE_OPTIONS "-O2;-Wall")
target_include_directories(dah2 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/gen ${XBOXRECOMP_DIR}/include)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)
pkg_check_modules(EPOXY REQUIRED epoxy)
target_link_libraries(dah2 PRIVATE -Wl,--start-group xboxrecomp -Wl,--end-group
    ${SDL2_LIBRARIES} ${EPOXY_LIBRARIES} GL m pthread dl rt)
target_link_options(dah2 PRIVATE -rdynamic)
if(DAH2_CLANG_TRAIN)
  target_link_options(dah2 PRIVATE -fprofile-instr-generate -fprofile-continuous)
endif()
