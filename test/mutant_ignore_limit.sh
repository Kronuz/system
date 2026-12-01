#!/bin/sh
# Mutant: total RAM ignores the cgroup limit. The unit tests must fail (exit nonzero).
# Run from the repository root, in a checkout that is discarded afterwards.
set -e
trap 'git checkout -- memory_stats.cc' EXIT
sed -i.bak 's|return limit ? std::min(physical, \*limit) : physical;|return physical;|' memory_stats.cc
rm -f memory_stats.cc.bak
git diff --quiet -- memory_stats.cc && { echo "mutation did not apply" >&2; exit 2; }
cmake -G Ninja -B build-mutant -DCMAKE_BUILD_TYPE=Debug >/dev/null
cmake --build build-mutant -j4 >/dev/null
./build-mutant/system_test
