// The FoundationDB layer (RFD66606-6003): the world's rows live in FDB under the
// tuple subspace ("tidepool"). A tick is a set of block transactions: each block
// of players (a contiguous run of the spatial grid) sets its changed rows in its
// own strict-serializable transaction, built and committed on its own core.
// Blocks of one colour commit at the same time; every key a block writes is
// also a read-conflict range, so if two blocks of one colour ever touch the
// same row FDB refuses one of them (not_committed): the colouring is checked by
// FDB itself. Colours commit one after another; the tick's frames go out only
// after every block has committed.
//
// The client is NativeAPI (the Flow C++ client) on the server's own g_network,
// not the C API: the server is a single-threaded Flow process, so the commit
// path is awaited (Future), never blocked. Keys are the real FDB Tuple layer
// (fdbclient/Tuple.h), so another layer -- a Python sibling over the same
// cluster -- packs the identical ("tidepool", kind, id) key.
#pragma once
#include "fdbclient/NativeAPI.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

class FdbLayer;

class BlockTxn {
public:
	// A block's rows: one value, ("tidepool", "block", b) = n x (u32 id, 32-byte row).
	void set_block(uint32_t b, std::string packed);
	// Clear the block keys from b on (blocks no longer cut this tick).
	void clear_blocks_from(uint32_t b);
	// Clear a contiguous block-id range [lo, hi) (a process's own blocks only in multi-process).
	void clear_block_range(uint32_t lo, uint32_t hi);
	// The block owns cells [lo, hi]: one read and one write conflict range over
	// ("tidepool", "cell", lo..hi), so two blocks of one colour that share a
	// cell conflict, and FDB refuses the later one.
	void guard_cells(int proc, uint32_t lo, uint32_t hi);
	// The fabric entity row (("tidepool","ent",morton,owner,gid) -> the stock-readable EntityPacket attributes,
	// encoded by fabric.hpp): Morton-keyed so a zone's set and a halo band are range reads. One key an entity;
	// an entity that changes cell clears its old Morton key as it sets the new one, or a stale row lingers.
	void set_ent(uint32_t morton, uint32_t owner, uint32_t gid, const std::string& value);
	void clear_ent(uint32_t morton, uint32_t owner, uint32_t gid);
	void set_name(uint32_t id, const std::string& name);
	void clear_name(uint32_t id);
	void set_tick(const uint8_t* row, size_t n);
	bool empty() const { return ops_.empty() && ranges_.empty(); }
	size_t size() const { return ops_.size(); }
	void clear() { ops_.clear(), ranges_.clear(); }

	struct Op {
		bool clear; // with a non-empty val: clear the range [key, val)
		std::string key, val;
	};

private:
	friend class FdbLayer;
	std::vector<Op> ops_;
	std::vector<std::pair<std::string, std::string>> ranges_; // read+write conflict ranges
	std::shared_ptr<Transaction> tr_; // the in-flight transaction (created by start)
	Future<Void> commit_; // its commit, awaited by finish
	int64_t rv_ = -1; // the colour read version this block committed at (-1: none)
};

// A fabric entity row read back: the key fields (Morton, owner, gid), parsed from the tuple key because gid and
// owner live only there, and the still-encoded value for the caller to decode with the fabric codec.
struct EntRow {
	uint32_t morton = 0;
	uint32_t owner = 0;
	uint32_t gid = 0;
	std::string value;
};

class FdbLayer {
public:
	// Opens the cluster file ("" = the default cluster file) through NativeAPI.
	// The server has already called setupNetwork(); this only creates the Database
	// (a lazy connection), so it is synchronous and needs no network thread of its own.
	bool open(const std::string& cluster_file, int buggify_pct = 0);
	// Clear the subspace: each run starts a fresh world at tick 0.
	Future<Void> reset();
	// Commit a tick-sized load (256 rows) every 50 ms until min_s have passed and
	// the last `streak` commits each took under max_ms, or until max_s; then
	// clear it. A fresh cluster's one-off stalls happen here, not in play.
	struct Warm {
		double secs, worst_ms;
		int commits;
		bool settled;
	};
	Future<Warm> warm(double min_s, double max_s, int streak, double max_ms);
	// The snapshot a colour's blocks all read: one read version for the colour
	// (taken after the previous colour committed). With it, two blocks of one
	// colour that write the same row always conflict, whatever their timing.
	Future<int64_t> read_version();
	// Build and issue a block's commit at read version rv (rv < 0: the client's own
	// read version). Non-blocking: it stages the mutations and conflict ranges and
	// kicks off commit(); finish awaits the result.
	void start(BlockTxn& b, int64_t rv);
	Future<bool> finish(BlockTxn& b); // false: conflict-refused or given up after retries
	std::atomic<uint64_t> commits{ 0 }, failures{ 0 }, rows{ 0 }, colour_conflicts{ 0 };
	// Fault lanes. retries: errors FDB returned that were retried; gave_up:
	// commits abandoned after their retries (their rows are lost); timeouts:
	// commits that missed commit_timeout_ms (also counted in gave_up, never
	// in retries). A timed-out commit can still land, so the block's next
	// commit may conflict once (1020) per timeout.
	std::atomic<uint64_t> retries{ 0 }, gave_up{ 0 }, injected{ 0 }, timeouts{ 0 };
	int inject_every = 0; // gold lane: fail every Nth commit attempt ourselves (1020)
	bool no_retry = false; // never retry a failed commit
	int64_t commit_timeout_ms = 40; // a tick's transaction (retries included) must land inside this
	// RFD66606-6009 latency gate: how long the tick may still block on FDB
	// (ns). Negative: no gate. (With the awaited NativeAPI path the tick yields
	// rather than blocks; the gate is enforced with timeoutError in finish.)
	int64_t wait_left_ns = -1;
	// The highest version this layer's commits landed at, and when (steady clock ns): a valid read version for the
	// next commits (they read nothing another writer wrote after it), with no read-version round trip.
	int64_t committed_max = -1, committed_at_ns = 0;
	// Read a block's rows back (all its chunks, in order) at a fresh read
	// version. false: FDB would not answer, even after retries.
	Future<bool> read_block(uint32_t b, std::string& out);
	// Read every block's rows back (the whole world) at a fresh read version. false: FDB would not answer.
	int64_t world_read_ms = 10; // step 10a: a one-shot read bounded well under the 40 ms a tick may block
	Future<bool> read_world(std::string& out);
	// Read the fabric entity subspace (("tidepool","ent",*)) as parsed rows, read-only (a snapshot: never feeds a
	// write). The relay/halo read -- a copy materialises peers' entities as ghosts from it. false: FDB did not answer.
	Future<bool> read_ents(std::vector<EntRow>& out);

private:
	// Stage a block's mutations and conflict ranges onto its transaction (also on
	// retry, after onError resets it). Every set key is added as a read-conflict
	// range too, so two blocks of one colour writing the same key are refused.
	void applyMutations(BlockTxn& b);
	Database db_;
	uint64_t attempts_seen_ = 0;
};

// The tuple encoding of ("tidepool", kind, id) and ("tidepool", kind).
std::string tuple_key(const char* kind, int64_t id = -1);
