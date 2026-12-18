/*
 * tidepool_layer.cpp
 *
 * This source file is part of the FoundationDB open source project
 *
 * Copyright 2013-2026 Apple Inc. and the FoundationDB project authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Tidepool is a FoundationDB layer, and a fdbserver role: `fdbserver -r tidepool`. It reports the way the
// other roles do -- trace events, a CounterCollection and latency samples, in trace files -- because it is
// one, running in the same single-threaded loop.
//
// Tidepool's core and extensions are on UDP ports PORT..PORT+15, one tick each 1/tick_hz s. Receive never
// blocks the loop: the sockets are drained between short delays, so FoundationDB futures in flight keep
// moving while the process waits for the next tick.
#include "tidepool_layer.hpp"

#include "world.hpp"

#include "fdbclient/NativeAPI.h"
#include "fdbrpc/Stats.h"
#include "flow/Platform.h"
#include "flow/Trace.h"
#include "flow/genericactors.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <sys/resource.h>

namespace {

// fdbserver's defaults for a role, used as they are (the runtime links no server knobs): counters every
// WORKER_LOGGING_INTERVAL, latency percentiles every LATENCY_METRICS_LOGGING_INTERVAL at LATENCY_SKETCH_ACCURACY.
constexpr double WORKER_LOGGING_INTERVAL = 5.0;
constexpr double LATENCY_METRICS_LOGGING_INTERVAL = 60.0;
constexpr double LATENCY_SKETCH_ACCURACY = 0.01;

// Not yet measured (design/tidepool-fire/PLAN.md, the constants to test): how often receive runs between ticks, and
// how far behind the loop may fall before it stops catching up.
constexpr double RECEIVE_POLL_SECONDS = 0.001;
constexpr int64_t CATCH_UP_LIMIT_NANOSECONDS = 1'000'000'000LL;

const char* argumentValue(int argc, char** argv, const char* name, const char* fallback) {
	for (int index = 1; index + 1 < argc; index++) {
		if (std::string(argv[index]) == name) {
			return argv[index + 1];
		}
	}
	return fallback;
}

struct ServerMetrics {
	CounterCollection counters;
	Counter ticks;
	Counter lateTicks;
	Counter bytesSent;
	Counter stateRecords;
	Counter datagramsSent;
	Counter sessionsAccepted;
	Counter sessionsClosed;
	LatencySample tickStep;
	LatencySample tickSimulate;
	LatencySample tickFanout;
	Future<Void> counterLogger;

	ServerMetrics(UID id, World* world)
	  : counters("TidepoolServer", id.toString()), ticks("Ticks", counters), lateTicks("LateTicks", counters),
	    bytesSent("BytesSent", counters), stateRecords("StateRecords", counters),
	    datagramsSent("DatagramsSent", counters), sessionsAccepted("SessionsAccepted", counters),
	    sessionsClosed("SessionsClosed", counters),
	    tickStep("TidepoolTickStep", id, LATENCY_METRICS_LOGGING_INTERVAL, LATENCY_SKETCH_ACCURACY),
	    tickSimulate("TidepoolTickSimulate", id, LATENCY_METRICS_LOGGING_INTERVAL, LATENCY_SKETCH_ACCURACY),
	    tickFanout("TidepoolTickFanout", id, LATENCY_METRICS_LOGGING_INTERVAL, LATENCY_SKETCH_ACCURACY) {
		specialCounter(counters, "Online", [world]() { return (int64_t)world->online; });
		specialCounter(counters, "Tick", [world]() { return (int64_t)world->tick; });
		counterLogger =
		    counters.traceCounters("TidepoolServerMetrics", id, WORKER_LOGGING_INTERVAL, "TidepoolServerMetrics");
	}
};

// Adds the growth of a monotonic total since the last call to a counter.
void addGrowth(Counter& counter, uint64_t total, uint64_t& previous) {
	counter += (int64_t)(total - previous);
	previous = total;
}

Future<Void> runTicks(World* world,
                      Udp* udp,
                      ServerMetrics* metrics,
                      FdbLayer* fdb,
                      std::string clusterFile,
                      UID serverId) {
	// A Flow coroutine runs eagerly up to its first co_await on the caller's (main) thread. Yield once so
	// everything below resumes on the network thread, which createDatabase (inside fdb->open) asserts it is on.
	co_await delay(0);
	// The tick length is the core contract's (data/core.json world.tick_hz), not a choice of this server.
	const int64_t tickNanoseconds = 1'000'000'000LL / (int64_t)core().tick_hz;
	// Open FDB here rather than in main: createDatabase requires the network thread, established only once
	// runNetwork() is pumping this coroutine.
	if (!fdb->open(clusterFile)) {
		TraceEvent(SevError, "TidepoolFdbOpenFailed", serverId).detail("ClusterFile", clusterFile);
		flushAndExit(1);
	}
	TraceEvent("TidepoolFdbOpened", serverId).detail("ClusterFile", clusterFile);
	co_await world->prepareStorage(); // fresh world at tick 0 before the first tick
	TraceEvent("TidepoolTickLoopStart", serverId);
	int64_t nextTick = Udp::now_ns();
	uint64_t previousStateRecords = 0;
	uint64_t previousDatagrams = 0;
	uint64_t previousAccepted = 0;
	uint64_t previousClosed = 0;
	while (true) {
		int64_t nowNanoseconds = Udp::now_ns();
		while (nowNanoseconds < nextTick) {
			udp->poll_until(nowNanoseconds, *world);
			double waitSeconds = std::min(RECEIVE_POLL_SECONDS, (double)(nextTick - Udp::now_ns()) / 1e9);
			if (waitSeconds > 0.0) {
				co_await delay(waitSeconds);
			}
			nowNanoseconds = Udp::now_ns();
		}
		udp->poll_until(Udp::now_ns(), *world);
		double simulateBefore = world->sim_ms;
		double fanoutBefore = world->fan_ms;
		uint64_t bytesBefore = world->bytes;
		int64_t stepStart = Udp::now_ns();
		co_await world->step();
		metrics->tickStep.addMeasurement((double)(Udp::now_ns() - stepStart) / 1e9);
		metrics->tickSimulate.addMeasurement((world->sim_ms - simulateBefore) / 1e3);
		metrics->tickFanout.addMeasurement((world->fan_ms - fanoutBefore) / 1e3);
		metrics->bytesSent += (int64_t)(world->bytes - bytesBefore);
		world->sim_ms = world->fdb_ms = world->fan_ms = 0;
		world->bytes = 0;
		++metrics->ticks;
		addGrowth(metrics->stateRecords, udp->stats.state_records.load(), previousStateRecords);
		addGrowth(metrics->datagramsSent, udp->stats.dgrams_out.load(), previousDatagrams);
		addGrowth(metrics->sessionsAccepted, udp->stats.accepted.load(), previousAccepted);
		addGrowth(metrics->sessionsClosed, udp->stats.closed.load(), previousClosed);
		nextTick += tickNanoseconds;
		nowNanoseconds = Udp::now_ns();
		if (nowNanoseconds > nextTick) {
			++metrics->lateTicks;
			if (nowNanoseconds - nextTick > CATCH_UP_LIMIT_NANOSECONDS) {
				TraceEvent(SevWarnAlways, "TidepoolTickCatchUpAbandoned")
				    .detail("Tick", world->tick)
				    .detail("BehindNanoseconds", nowNanoseconds - nextTick);
				nextTick = nowNanoseconds;
			}
		}
	}
}

} // namespace

namespace tidepool {

Future<Void> run(int argc, char** argv, const std::string& clusterFile) {
	const char* seedText = std::getenv("HOTSPOT_SEED");
	uint64_t seed = seedText ? std::strtoull(seedText, nullptr, 10) : 1;
	int port = std::atoi(argumentValue(argc, argv, "--port", "7000"));
	int portCount = std::atoi(argumentValue(argc, argv, "--ports", "16"));
	std::string dataDirectory = argumentValue(argc, argv, "--data", "data");
	std::string terrainPath = argumentValue(argc, argv, "--terrain", "terrain.txt");
	std::string traceDirectory = argumentValue(argc, argv, "--trace-directory", ".");
	// Instanceable copies (Slice 1b): one process owns one slice of the ports and the block id range
	// [proc*BLOCK_STRIDE, (proc+1)*BLOCK_STRIDE); copies coordinate only through FDB transactions (strict
	// serializability), never a barrier. --nproc 1 / --proc 0 is the single-process default.
	int proc = std::atoi(argumentValue(argc, argv, "--proc", "0"));
	int nproc = std::atoi(argumentValue(argc, argv, "--nproc", "1"));
	// RZ.2 relay control: --no-relay 1 keeps this copy from reading peers' entities as ghosts, so its clients see
	// no cross-copy sighting -- the planted control the relay gate proves fails in the same run.
	bool noRelay = std::string(argumentValue(argc, argv, "--no-relay", "0")) != "0";
	rlimit fileLimit;
	if (getrlimit(RLIMIT_NOFILE, &fileLimit) == 0 && fileLimit.rlim_cur < fileLimit.rlim_max) {
		fileLimit.rlim_cur = fileLimit.rlim_max;
		setrlimit(RLIMIT_NOFILE, &fileLimit);
	}
	setNetworkOption(FDBNetworkOptions::TRACE_ENABLE, StringRef(traceDirectory));
	UID serverId = deterministicRandom()->randomUniqueID();
	if (nproc < 1 || proc < 0 || proc >= nproc) {
		TraceEvent(SevError, "TidepoolBadProc", serverId).detail("Proc", proc).detail("Nproc", nproc);
		co_return;
	}

	TerrainMap map;
	try {
		load_core(dataDirectory + "/core.json");
		load_game(dataDirectory + "/game_data.json");
		map = terrainPath == "none" ? TerrainMap::open_map() : TerrainMap::load(terrainPath);
	} catch (std::exception& error) {
		TraceEvent(SevError, "TidepoolDataLoadFailed", serverId)
		    .detail("DataDirectory", dataDirectory)
		    .detail("Terrain", terrainPath)
		    .detail("Reason", error.what());
		co_return;
	}
	// createDatabase takes the name of a cluster *file*, not the connection string fdbserver resolved from
	// it, so the role reads -C itself rather than using what the server passed down.
	std::string clusterFileName =
	    argumentValue(argc, argv, "--cluster-file", argumentValue(argc, argv, "-C", clusterFile.c_str()));

	FdbLayer fdb; // opened inside runTicks, on the network thread (createDatabase requires it)
	Udp udp;
	if (!udp.start("0.0.0.0", (uint16_t)port, portCount)) {
		TraceEvent(SevError, "TidepoolUdpBindFailed", serverId).detail("Port", port).detail("Ports", portCount);
		co_return;
	}
	TraceEvent("TidepoolServerStart", serverId)
	    .detail("FirstPort", port)
	    .detail("LastPort", port + portCount - 1)
	    .detail("HotspotSeed", seed)
	    .detail("Terrain", terrainPath)
	    .detail("FreeLayers", map.free)
	    .detail("HotspotLayers", map.hot)
	    .detail("World", "Fdb")
	    .detail("ClusterFile", clusterFile)
	    .detail("Proc", proc)
	    .detail("Nproc", nproc);
	TickPool inlineLoops(1);
	World world(seed, std::move(map), udp, fdb, inlineLoops, 16, 0, false);
	// This copy's slice: the world namespaces its blocks, gates the shared tick row on proc 0, and
	// owner-partitions its player id space so ids are globally unique across copies (the relay ghost keys on them).
	world.set_instance(proc, nproc);
	world.relay_enabled_ = !noRelay;
	ServerMetrics metrics(serverId, &world);
	// The world's rows outlive this frame, and the loop outlives the world: the role runs until the process
	// is asked to stop, so this awaits a future that never completes and keeps fdb, udp and world alive.
	co_await runTicks(&world, &udp, &metrics, &fdb, clusterFileName, serverId);
	co_return;
}

} // namespace tidepool
