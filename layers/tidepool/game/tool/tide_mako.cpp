// tide_mako: a load client specialised to tidepool's fabric, the way FoundationDB's
// mako is to flat keys. It writes the canonical ("tidepool","ent",morton,owner,gid)
// rows from fabric.hpp (so its rows are byte-identical to tidepool_server's, by
// spec), at a set entity density and tick cadence. It reports the way the server
// and every FoundationDB role do -- a LatencySample (a DDSketch logging P50..P99.9
// each interval) and a final TraceEvent of counts, in trace.*.json -- not stdout;
// stdout carries only the gate token. It is a NativeAPI/Flow program on one
// g_network -- concurrency is awaited futures, not threads -- so the commit latency
// the sample records is the real commit future's wall time, not the cluster's
// coarse status-json probe. Single shard: one owner, the MMO-competition's claim.
//
// Scope of any number it prints is the caller's to record: machine, storage engine
// and build. This binary measures; it never infers.
#include "../server/fabric.hpp"

#include "fdbclient/NativeAPI.h"
#include "fdbrpc/Stats.h"
#include "flow/ApiVersion.h"
#include "flow/Platform.h"
#include "flow/Trace.h"
#include "flow/genericactors.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

const char* argumentValue(int argc, char** argv, const char* name, const char* fallback) {
	for (int index = 1; index + 1 < argc; index++) {
		if (std::string(argv[index]) == name) {
			return argv[index + 1];
		}
	}
	return fallback;
}

// A small deterministic generator so a run is reproducible from its seed.
uint64_t splitmix64(uint64_t& state) {
	state += 0x9E3779B97F4A7C15ULL;
	uint64_t z = state;
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
	return z ^ (z >> 31);
}

// 21 bits of one axis spread for a 3D Morton code, so an ent key orders by region.
uint64_t mortonSpread(uint64_t value) {
	value &= 0x1FFFFF;
	value = (value | value << 32) & 0x1F00000000FFFFULL;
	value = (value | value << 16) & 0x1F0000FF0000FFULL;
	value = (value | value << 8) & 0x100F00F00F00F00FULL;
	value = (value | value << 4) & 0x10C30C30C30C30C3ULL;
	value = (value | value << 2) & 0x1249249249249249ULL;
	return value;
}
uint64_t morton3d(uint32_t x, uint32_t y, uint32_t z) {
	return mortonSpread(x) | (mortonSpread(y) << 1) | (mortonSpread(z) << 2);
}

constexpr int64_t CELL_MICROMETRES = 1'000'000; // one-metre cells for the key and the guard range

struct Options {
	std::string clusterFile;
	int entities = 2000;
	int owner = 0;
	int committers = 8;
	int batch = 50;
	double seconds = 10.0;
	double targetHz = 0.0; // 0 = unpaced (find the ceiling); >0 = pace each committer
	uint64_t seed = 1;
	bool guard = true; // the per-batch cell conflict range (set false for a no-conflict control)
	int narrowCell = -1; // >=0 forces every batch onto one cell: a contention control
	std::string traceDirectory = ".";
	double logInterval = 1.0; // the LatencySample / counter logging interval, seconds
	double accuracy = 0.01; // the DDSketch relative accuracy, as the server's latency samples use
};

struct Shared {
	Options options;
	Database database;
	double deadline = 0.0;
	int64_t nextEntity = 0; // round-robin cursor over the entity space
	LatencySample* commitLatency = nullptr; // the native per-commit latency sketch, logged to the trace
	int64_t commits = 0;
	int64_t conflicts = 0;
	int64_t mutations = 0;
	int64_t failures = 0;
};

// Build and commit one batch of ent rows as a single transaction; on conflict,
// count it and retry (bounded). Returns when the batch commits or gives up.
Future<Void> commitBatch(Shared* shared, int64_t firstEntity) {
	Transaction transaction(shared->database);
	int attempts = 0;
	for (;;) {
		Error captured;
		bool caught = false;
		try {
			const Options& options = shared->options;
			uint32_t cellLow = 0xFFFFFFFF;
			uint32_t cellHigh = 0;
			for (int i = 0; i < options.batch; ++i) {
				const uint32_t gid = static_cast<uint32_t>((firstEntity + i) % options.entities) + 1;
				uint64_t rng = shared->options.seed ^ (static_cast<uint64_t>(gid) << 20) ^
				               (static_cast<uint64_t>(shared->commits) << 1);
				fabric::Packet packet;
				packet.gid = gid;
				packet.position[0] = static_cast<int64_t>(splitmix64(rng) % 2'000'000'000);
				packet.position[1] = static_cast<int64_t>(splitmix64(rng) % 2'000'000'000);
				packet.position[2] = static_cast<int64_t>(splitmix64(rng) % 2'000'000'000);
				packet.velocity[0] = static_cast<int16_t>(splitmix64(rng));
				packet.rotation[0] = static_cast<int16_t>(splitmix64(rng));
				packet.classOwner =
				    (1u << 24) | static_cast<uint32_t>(options.owner); // avatar, the single shard's owner
				const std::optional<fabric::hlc::Clock> advanced =
				    fabric::hlc::send(fabric::hlc::Clock{ static_cast<uint64_t>(now() * 1000.0), 0 }, 0);
				packet.hlc = fabric::hlc::pack(advanced.value_or(fabric::hlc::Clock{ 0, 0 }));

				const uint32_t cellX = static_cast<uint32_t>(packet.position[0] / CELL_MICROMETRES) & 0x1FFFFF;
				const uint32_t cellY = static_cast<uint32_t>(packet.position[1] / CELL_MICROMETRES) & 0x1FFFFF;
				const uint32_t cellZ = static_cast<uint32_t>(packet.position[2] / CELL_MICROMETRES) & 0x1FFFFF;
				const uint64_t morton = morton3d(cellX, cellY, cellZ);
				const uint32_t cell =
				    options.narrowCell >= 0 ? static_cast<uint32_t>(options.narrowCell) : (gid % 4096);
				cellLow = std::min(cellLow, cell);
				cellHigh = std::max(cellHigh, cell);

				Tuple key;
				key.append(StringRef("tidepool"), true);
				key.append(StringRef("ent"), true);
				key.append(static_cast<int64_t>(morton));
				key.append(static_cast<int64_t>(options.owner));
				key.append(static_cast<int64_t>(gid));
				const std::string keyBytes = key.pack().toString();
				const std::string value = fabric::encodeEntityValue(packet);
				transaction.set(
				    KeyRef(reinterpret_cast<const uint8_t*>(keyBytes.data()), static_cast<int>(keyBytes.size())),
				    ValueRef(reinterpret_cast<const uint8_t*>(value.data()), static_cast<int>(value.size())));
			}
			if (shared->options.guard && cellLow <= cellHigh) {
				// The cell guard range is owner-partitioned so disjoint owners (distinct zones, each owning its
				// own key range) never collide on a shared cell id: same-owner same-cell commits still conflict,
				// cross-owner commits do not. Without the owner the resolver serialized unrelated zones.
				Tuple low;
				low.append(StringRef("tidepool"), true);
				low.append(static_cast<int64_t>(shared->options.owner));
				low.append(StringRef("cell"), true);
				low.append(static_cast<int64_t>(cellLow));
				Tuple high;
				high.append(StringRef("tidepool"), true);
				high.append(static_cast<int64_t>(shared->options.owner));
				high.append(StringRef("cell"), true);
				high.append(static_cast<int64_t>(cellHigh) + 1);
				const std::string lowBytes = low.pack().toString();
				const std::string highBytes = high.pack().toString();
				const KeyRangeRef range(
				    KeyRef(reinterpret_cast<const uint8_t*>(lowBytes.data()), static_cast<int>(lowBytes.size())),
				    KeyRef(reinterpret_cast<const uint8_t*>(highBytes.data()), static_cast<int>(highBytes.size())));
				transaction.addReadConflictRange(range);
				transaction.addWriteConflictRange(range);
			}
			const double startTime = now();
			co_await transaction.commit();
			const double elapsed = now() - startTime;
			shared->commitLatency->addMeasurement(elapsed);
			shared->commits += 1;
			shared->mutations += shared->options.batch;
			co_return;
		} catch (Error& error) {
			captured = error;
			caught = true;
		}
		if (caught) {
			if (captured.code() == error_code_not_committed) {
				shared->conflicts += 1;
			}
			if (++attempts > 20) {
				shared->failures += 1;
				co_return;
			}
			co_await transaction.onError(captured);
		}
	}
}

// One committer: pull the next batch, commit it, optionally pace, until the deadline.
Future<Void> runCommitter(Shared* shared) {
	while (now() < shared->deadline) {
		const int64_t first = shared->nextEntity;
		shared->nextEntity += shared->options.batch;
		co_await commitBatch(shared, first);
		if (shared->options.targetHz > 0.0) {
			co_await delay(1.0 / shared->options.targetHz);
		}
	}
	co_return;
}

Future<Void> runMako(Shared* shared) {
	// Yield once so the body resumes on the network thread: the prefix of this coroutine runs
	// synchronously at the call site in main, before runNetwork() starts the network, and
	// createDatabase (like any NativeAPI call) must be on the network thread.
	co_await delay(0);
	const UID id = deterministicRandom()->randomUniqueID();
	try {
		shared->database = Database::createDatabase(shared->options.clusterFile, ApiVersion::LATEST_VERSION);
	} catch (Error& error) {
		TraceEvent(SevError, "TideMakoOpenFailed", id).detail("Reason", error.what());
		std::printf("TIDE_MAKO_FAIL\n");
		g_network->stop();
		co_return;
	}

	// The native report: a LatencySample logs the commit-latency percentiles to the trace each interval,
	// and a CounterCollection logs the counts, exactly as tidepool_server and every FDB role do.
	LatencySample commitLatency("TideMakoCommit", id, shared->options.logInterval, shared->options.accuracy);
	shared->commitLatency = &commitLatency;
	CounterCollection counters("TideMako", id.toString());
	Counter commitCounter("Commits", counters);
	Counter mutationCounter("Mutations", counters);
	Counter conflictCounter("Conflicts", counters);
	const Future<Void> counterLogger =
	    counters.traceCounters("TideMakoMetrics", id, shared->options.logInterval, "TideMakoMetrics");

	const double startTime = now();
	shared->deadline = startTime + shared->options.seconds;
	std::vector<Future<Void>> committers;
	for (int i = 0; i < shared->options.committers; ++i) {
		committers.push_back(runCommitter(shared));
	}
	co_await waitForAll(committers);
	const double wallSeconds = now() - startTime;

	commitCounter += shared->commits;
	mutationCounter += shared->mutations;
	conflictCounter += shared->conflicts;
	const double commitsPerSecond = wallSeconds > 0.0 ? shared->commits / wallSeconds : 0.0;
	const double mutationsPerSecond = wallSeconds > 0.0 ? shared->mutations / wallSeconds : 0.0;
	const double conflictRate = (shared->commits + shared->conflicts) > 0
	                                ? static_cast<double>(shared->conflicts) / (shared->commits + shared->conflicts)
	                                : 0.0;

	// The final summary event: counts and throughput for the run. The latency percentiles are the
	// TideMakoCommit events the sample has been logging; the gate reads a steady-state interval of those.
	TraceEvent("TideMakoReport", id)
	    .detail("WallSeconds", wallSeconds)
	    .detail("Entities", shared->options.entities)
	    .detail("Committers", shared->options.committers)
	    .detail("Batch", shared->options.batch)
	    .detail("TargetHz", shared->options.targetHz)
	    .detail("Guard", shared->options.guard)
	    .detail("Commits", shared->commits)
	    .detail("Mutations", shared->mutations)
	    .detail("Conflicts", shared->conflicts)
	    .detail("Failures", shared->failures)
	    .detail("CommitsPerSecond", commitsPerSecond)
	    .detail("MutationsPerSecond", mutationsPerSecond)
	    .detail("ConflictRate", conflictRate);

	shared->commitLatency = nullptr;
	std::printf(shared->failures == 0 ? "TIDE_MAKO_OK\n" : "TIDE_MAKO_FAIL\n");
	g_network->stop();
	co_return;
}

} // namespace

int main(int argc, char** argv) {
	Shared shared;
	Options& options = shared.options;
	options.clusterFile = argumentValue(argc, argv, "--cluster-file", "");
	options.entities = std::atoi(argumentValue(argc, argv, "--entities", "2000"));
	options.owner = std::atoi(argumentValue(argc, argv, "--owner", "0"));
	options.committers = std::atoi(argumentValue(argc, argv, "--committers", "8"));
	options.batch = std::atoi(argumentValue(argc, argv, "--batch", "50"));
	options.seconds = std::atof(argumentValue(argc, argv, "--seconds", "10"));
	options.targetHz = std::atof(argumentValue(argc, argv, "--target-hz", "0"));
	options.seed = std::strtoull(argumentValue(argc, argv, "--seed", "1"), nullptr, 10);
	options.guard = std::string(argumentValue(argc, argv, "--guard", "1")) != "0";
	options.narrowCell = std::atoi(argumentValue(argc, argv, "--narrow-cell", "-1"));
	options.traceDirectory = argumentValue(argc, argv, "--trace-directory", ".");
	options.logInterval = std::atof(argumentValue(argc, argv, "--log-interval", "1"));
	options.accuracy = std::atof(argumentValue(argc, argv, "--accuracy", "0.01"));
	if (options.entities < 1 || options.batch < 1 || options.committers < 1) {
		std::printf("TIDE_MAKO_FAIL\n");
		return 2;
	}

	platformInit();
	setNetworkOption(FDBNetworkOptions::TRACE_FORMAT, StringRef("json"));
	setNetworkOption(FDBNetworkOptions::TRACE_ENABLE, StringRef(options.traceDirectory));
	setupNetwork();
	const Future<Void> driver = runMako(&shared);
	runNetwork();
	return shared.failures == 0 ? 0 : 1;
}
