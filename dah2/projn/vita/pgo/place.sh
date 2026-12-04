#!/bin/bash
# place.sh PROFILE_DIR BUILD_DIR
# Put each <source>.gcda from a training run (ux0:data/dah2/pgo, collected by
# dah2-test.sh) next to the object a -DDAH2_PGO=use build makes from that
# source, which is where GCC looks for it. Prints what it could not place.
set -u
P="$1"; B="$2"
n=0; miss=0
for f in "$P"/*.gcda; do
  b=$(basename "$f"); src="${b%.gcda}"
  o=$(find "$B/CMakeFiles/dah2.dir" -name "${src}.obj" -print -quit)
  if [[ -z "$o" ]]; then
    # not built yet: work out where it will be from the build rules
    rel=$(grep -o "CMakeFiles/dah2.dir/[^ :]*/${src}\.obj" "$B/CMakeFiles/dah2.dir/build.make" | head -1)
    [[ -n "$rel" ]] && o="$B/$rel"
  fi
  if [[ -z "$o" ]]; then echo "no object for $b"; miss=$((miss+1)); continue; fi
  mkdir -p "$(dirname "$o")"
  cp "$f" "$(dirname "$o")/${src}.gcda"
  n=$((n+1))
done
echo "placed $n profile files ($miss without an object)"
