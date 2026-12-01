#!/bin/sh
# Mutant: total RAM ignores the cgroup limit. The unit tests must fail (exit 1).
# Run from the repository root, in a checkout that is discarded afterwards. A mutant that did not
# apply or build exits 127, which the campaign does not count as a kill.
trap 'git checkout -- memory_stats.cc' EXIT
sed -i.bak 's|return limit ? std::min(physical, \*limit) : physical;|return physical;|' memory_stats.cc || exit 127
rm -f memory_stats.cc.bak
git diff --quiet -- memory_stats.cc && { echo "mutation did not apply" >&2; exit 127; }
cmake -G Ninja -B build-mutant -DCMAKE_BUILD_TYPE=Debug >/dev/null || exit 127
cmake --build build-mutant -j4 >/dev/null || exit 127
./build-mutant/system_test
