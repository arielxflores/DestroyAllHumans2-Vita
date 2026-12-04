#!/bin/bash
# build.sh: rebuild the port's vitaGL (/tmp/vdeps/vitaGL + dah2's patches) and install it into the vitasdk.
# The flags are the ones the installed library was built with (found by compiling every source and
# comparing the code with the old objects: all 27 the same): NO_SPLASHSCREEN LOG_ERRORS HAVE_SHARK_LOG
# HAVE_VERTEX_LAYOUT_CACHE HAVE_SHADER_CACHE STORE_DEPTH_STENCIL USE_SCRATCH_MEMORY.
# A fresh checkout: git clone https://github.com/Rinnegatamante/vitaGL, git checkout $(cat BASE), git apply vitagl-dah2-134.patch.
set -e
export VITASDK=${VITASDK:-/usr/local/vitasdk}; export PATH=$VITASDK/bin:$PATH
cd ${VGL:-/tmp/vdeps/vitaGL}
make -j${J:-2} NO_SPLASHSCREEN=1 LOG_ERRORS=1 HAVE_SHARK_LOG=1 HAVE_VERTEX_LAYOUT_CACHE=1 HAVE_SHADER_CACHE=1 \
  STORE_DEPTH_STENCIL=1 USE_SCRATCH_MEMORY=1 > vgl_build.log 2>&1 || { tail -20 vgl_build.log; exit 1; }
cp libvitaGL.a $VITASDK/arm-vita-eabi/lib/libvitaGL.a
cp source/vitaGL.h $VITASDK/arm-vita-eabi/include/vitaGL.h
md5sum libvitaGL.a
