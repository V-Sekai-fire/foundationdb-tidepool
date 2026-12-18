#!/usr/bin/env bash
# Build the critical path for Tidepool and nothing else:
#
#   fdbserver       the database AND the game: Tidepool is a layer, so `-r tidepool` runs the world in
#                   the server's own loop (RocksDB storage engine: CMake fetches and builds the version
#                   cmake/RocksDBVersion.cmake pins, so a commit is a real durable write)
#   fdbcli          to configure the cluster run.sh starts
#   tidepool_bot    the local referee that drives the bots
#   ws_bridge       WebSocket to the game's UDP frames, so a browser can play
#
# No bridge, no tests, no tools, no bindings.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

# The nix dev shell carries only the C locales, while the host exports en_US.UTF-8; python's
# setlocale(LC_ALL, "") then fails inside Sphinx and the configure dies on it.
export LANG=C.UTF-8 LC_ALL=C.UTF-8

# Nix's g++ wrapper compiles but does not put libstdc++.so.6 where a freshly linked binary can find
# it, so CMake's own run tests (googlebenchmark's regex backend checks) die with exit 127 and the
# configure stops. Name the directory that holds it.
if command -v g++ >/dev/null; then
  LIBSTDCXX="$(g++ -print-file-name=libstdc++.so.6 2>/dev/null || true)"
  if [ -n "$LIBSTDCXX" ] && [ -f "$LIBSTDCXX" ]; then
    export LD_LIBRARY_PATH="$(dirname "$LIBSTDCXX")${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  fi
fi

# Upstream FoundationDB is an input, not a copy kept in this repository: the tree here is the game and the
# eight files of FoundationDB it changes. Assemble the tree the build reads -- the release, the game in
# layers/, and the changes -- so a checkout builds without carrying 2,600 files of someone else's code.
FDB_TAG=8.0.1
if [ ! -f upstream/CMakeLists.txt ]; then
  rm -rf upstream
  git clone -q --depth=1 --branch "$FDB_TAG" https://github.com/apple/foundationdb.git upstream
fi
# --forward makes a second run a no-op rather than a failure, so rebuilding does not need the tree cleaned.
patch -p1 -d upstream --forward < patches/0001-fdb-core.patch
rm -rf upstream/layers/tidepool
cp -r layers/tidepool upstream/layers/tidepool

cmake -G Ninja -B build -S upstream \
  -DCMAKE_BUILD_TYPE=Release \
  -DWITH_ROCKSDB=ON \
   -DWITH_SWIFT=OFF \
  -DBUILD_TESTING=OFF -DWITH_DOCUMENTATION=OFF \
  -DBENCHMARK_ENABLE_TESTING=OFF \
  -DBUILD_PYTHON_BINDING=OFF -DBUILD_C_BINDING=OFF -DBUILD_JAVA_BINDING=OFF -DBUILD_GO_BINDING=OFF -DBUILD_RUBY_BINDING=OFF \
  -DWITH_TLS=ON \
  -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=mold 2>/dev/null || \
cmake -G Ninja -B build -S upstream -DCMAKE_BUILD_TYPE=Release -DWITH_ROCKSDB=ON -DWITH_SWIFT=OFF \
  -DBUILD_TESTING=OFF -DBENCHMARK_ENABLE_TESTING=OFF -DWITH_DOCUMENTATION=OFF -DWITH_TLS=ON \
  -DBUILD_PYTHON_BINDING=OFF -DBUILD_C_BINDING=OFF

# How many compiles at once, from the resource that actually binds.
#
# These jobs are memory-bound, not CPU-bound: a heavy FoundationDB translation unit peaks near 2.4 GiB
# resident, so eight of them offer about 19 GiB to a 14.8 GiB machine. The memory queue is then offered more
# than it can serve (rho > 1), so it is unstable: jobs wait in zram, zram slows the service rate, and the
# queue widens further -- which is what starves the desktop into restarting.
#
# Sizing follows Kingman's approximation, Wq ~ rho/(1-rho) x (Cs^2+1)/2 x S: FoundationDB's translation units
# differ in cost by more than an order of magnitude, so Cs^2 is large and the variance penalty pushes the
# operating point below the 0.85 a steady workload would tolerate. Take the compilers' share of memory at
# 0.60 of what is left after the desktop and the linker, and divide by the mean resident set of a heavy job.
# The unit's memory.high is what bounds the pool, so size the job count against that rather than against
# the whole machine: the cgroup reclaims when the pool overflows, and running under the watermark keeps the
# throttle from being active all the time. 0.85 leaves headroom for the peaks a heavy translation unit
# reaches between two samples.
CORES="$(nproc)"
MEM_HIGH_MB="${MEM_HIGH_MB:-11500}" # tidepool-build.service's MemoryHigh, in MiB
PER_JOB_MB=1536                     # measured mean resident set of a cc1plus on this tree
JOBS=$((MEM_HIGH_MB * 85 / 100 / PER_JOB_MB))
[ "$JOBS" -lt "$CORES" ] || JOBS="$CORES"
[ "$JOBS" -ge 1 ] || JOBS=1
# The same limit has to reach the builds nested inside this one. -DWITH_ROCKSDB=ON makes CMake run
# `cmake --build` on the RocksDB it fetched, and that nested ninja defaults to every core -- which is how the
# machine ended up offered 19 GiB of compiles while the outer build was already sized. cmake --build reads
# this when no --parallel is given, so the outer and the nested build share one number.
export CMAKE_BUILD_PARALLEL_LEVEL="$JOBS"

echo "building with $JOBS jobs ($CORES cores, ${MEM_HIGH_MB} MiB memory cap)"

ninja -C build -j "$JOBS" fdbserver fdbcli tidepool_bot ws_bridge
ls -l build/bin/fdbserver build/bin/fdbcli build/bin/tidepool_bot build/bin/ws_bridge
