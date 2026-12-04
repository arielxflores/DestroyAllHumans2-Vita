#!/bin/bash
# clang-gen-cc.sh: the compiler launcher of the translated game code (dah2_gen) when DAH2_GEN_CLANG=ON.
# CMake runs it as  clang-gen-cc.sh <arm-vita-eabi-gcc> <gcc's arguments...>;  it keeps the defines,
# include paths, dependency-file and output arguments of that command and compiles the file with clang
# instead (DAH2_CLANG, default clang-21) with the flags below, to LLVM bitcode for the ThinLTO pre-link
# (ld.lld -r, CMakeLists.txt) unless DAH2_CLANG_LTO=0.
#
# The flags make clang's objects link with the vitasdk gcc's (llvm21/abiprobe.c: RecompCtx, the SIMD
# unions, enums, jmp_buf, va_list, long double all have one layout):
#   - Cortex-A9, NEON, hard float, Thumb-2, no PIC (vita-elf-create keeps the relocations);
#   - -fshort-enums: the vitasdk gcc uses AAPCS short enums (__ARM_SIZEOF_MINIMAL_ENUM 1), clang's
#     armv7a-none-eabihf does not;
#   - -ffixed-r9: r9 holds the guest register file (recomp_hostctx.h reads it with an asm under clang,
#     which has no global register variables on ARM);
#   - gcc's own: -fsigned-char, -fno-strict-aliasing, -fno-math-errno, __vita__;
#   - -fwrapv: signed arithmetic wraps as the x86 code it was translated from does (gcc happens to
#     compile the generated code that way; clang is not to be trusted to);
#   - -meabi gnu: memcpy/memset calls by their plain names (the vitasdk routes those to sceClib), not
#     __aeabi_memset & co. (newlib's byte loop; lld's LTO codegen gets -mllvm -meabi=gnu).
# DAH2_CLANG_PROFILE: an llvm-profdata profile (the desktop training build, DAH2_CLANG_TRAIN): source-based
# profiles match functions by name and control-flow hash, not target. -pgso=false keeps code the
# training never ran at full optimisation (gcc's -fprofile-partial-training), with the profile merged
# --sparse so that functions it never entered carry no counts at all.
set -e
shift   # gcc
args=()
while (($#)); do
  case "$1" in
    -D*|-I*|-c|-MD|-MMD) args+=("$1") ;;
    -o|-MT|-MF|-MQ|-isystem) args+=("$1" "$2"); shift ;;
    *.c) args+=("$1") ;;
    *) ;;
  esac
  shift
done
SDK=${VITASDK:-/root/sdk/vitasdk}
CL=${DAH2_CLANG:-clang-21}
flags=(--target=armv7a-none-eabihf "--sysroot=$SDK/arm-vita-eabi" -isystem "$SDK/arm-vita-eabi/include"
       -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -mthumb -fno-pic -munaligned-access
       -fshort-enums -D__vita__=1 -ffixed-r9 -fsigned-char -fno-strict-aliasing -fno-math-errno
       -fwrapv -meabi gnu -std=gnu11 -w -O2)
[[ "${DAH2_CLANG_LTO:-1}" == 1 ]] && flags+=(-flto=thin)
if [[ "${DAH2_CLANG_PGO_GEN:-0}" == 1 ]]; then
  # the training build (DAH2_PGO=gen): counters for every region; LLVM's profile runtime for the Vita
  # (clangpgo/libclang_rt.profile-vita.a) and vita_pgo.c write them out
  flags+=(-fprofile-instr-generate)
elif [[ -n "$DAH2_CLANG_PROFILE" ]]; then
  flags+=("-fprofile-instr-use=$DAH2_CLANG_PROFILE" -mllvm -pgso=false -Wno-profile-instr-unprofiled
          -Wno-profile-instr-out-of-date -Wno-profile-instr-missing)
fi
exec "$CL" "${flags[@]}" ${DAH2_CLANG_EXTRA} "${args[@]}"
