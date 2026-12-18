// The world: Tidepool's game (crates/server/src/game.rs) on one thread, its
// rows kept in FoundationDB (fdb_layer.hpp). One tick: handle messages as they
// arrive, simulate, grid, commit the tick's rows, then fan out frames.
#pragma once
#include "../tidecore/core.hpp"
#include "../../fdb/fdb_layer.hpp"
#include "../../morton/morton_tree.hpp"
#include "../tidepool/tidepool.hpp"
#include "../tickpool/tick_pool.hpp"
#include "../udp/udp.hpp"
#include <array>
#include <optional>
#include <unordered_map>
#include <unordered_set>

struct Cast {
	float bx, by;
	uint8_t zone;
	uint16_t species;
	uint32_t wh;
	uint8_t band;
	double difficulty;
	bool frenzy;
	size_t stock_cell;
	uint32_t window_ms;
	uint8_t phase;
	uint32_t nibbles[2];
	uint8_t nib_count, nib_sent;
	uint32_t bite_tick, hook_until, deadline, seed;
	std::optional<rules::FightParams> params;
	uint32_t fight_start;
};

struct Player {
	Session* sess;
	uint64_t cents = 0, use_total = 0;
	uint8_t boat_level = 0;
	std::array<double, NUM_STATS> stats{}, eff{};
	uint32_t boxes_bought[3]{}, since_epic[3]{}, since_leg[3]{};
	bool has_box = false;
	uint8_t box_tier = 0;
	std::array<std::tuple<uint8_t, uint8_t, double>, 3> box_cards{};
	std::vector<std::tuple<uint16_t, uint32_t, uint64_t>> cooler;
	uint32_t dex_mask = 0;
	std::vector<uint32_t> best_wh;
	std::pair<float, float> dir{ 0, 0 };
	std::optional<Cast> cast;
	uint32_t chat_ready = 0;
	std::optional<uint32_t> last_use;
};

struct View {
	std::vector<std::pair<uint32_t, uint32_t>> vis, vis_new;
	Buf out, unrel, events;
};

class World : public NetHandler {
public:
	// blocks: how many spatial blocks a tick's FDB writes split into (the answer
	// never depends on the core count, only the commit partition does)
	// reach: how far (in 25-unit cells) one player's tick may write; blocks
	// closer than that get different colours. plant: every block also writes one
	// shared row (the planted lane: FDB must refuse same-colour blocks).
	World(uint64_t seed, TerrainMap map, Udp& udp, FdbLayer& fdb, TickPool& pool, int blocks, int reach, bool plant);
	void on_open(Session* s) override;
	bool on_msg(Session* s, const CMsg& m) override;
	void on_close(Session* s) override;
	// Set this copy's instance slice (proc of nproc) and owner-partition its player id space so ids are globally
	// unique across copies. Call once before the first tick.
	void set_instance(int proc, int nproc);
	// One tick after its messages: simulate, grid, commit rows, fan out. Awaited: the commit is a Future.
	Future<Void> step();
	// Prepare FDB before the first tick (proc 0 clears the subspace for a fresh world at tick 0).
	Future<Void> prepareStorage();
	uint32_t tick = 0;
	size_t online = 0;
	double sim_ms = 0, fdb_ms = 0, fan_ms = 0;
	uint64_t bytes = 0;
	int colours = 1, blocks_used = 0;
	int audit_ = 0; // read the blocks back every audit_ ticks (0 = off)
	uint64_t audited = 0, audit_mismatch = 0, audit_unread = 0, skipped_ticks = 0, unflushed = 0;
	uint32_t plant_slow_ = 0; // planted lane: N hash rounds a live player a tick, serial (probe calibration)
	volatile uint64_t plant_sink_ = 0;
	bool plant_dup_ = false; // planted lane: each block's first player written twice at one tick, one byte apart
	bool spawn_gather_ = false; // stress: every player spawns within 20 units of (gather_x_, gather_y_)
	double gather_x_ = 0, gather_y_ = 0;
	bool send_on_failure_ = false; // planted lane: the old, less strict behaviour
	// Planted defect for the gold check (tools/gold): 1 in N player pairs never
	// see each other, the same pairs both ways. 0: off.
	uint32_t plant_split_ = 0;
	bool plant_unflushed_ = false; // planted defect: one tick thread never flushes its send queue (tools/lanes)
	bool world_from_fdb_ = false; // step 10a: read the whole world back from FDB each tick and check it against memory
	double world_ms = 0; // ms a tick spent reading the world from FDB
	uint64_t world_miss = 0; // rows from FDB that did not match memory (must be 0 with one process)
	bool split_pair(uint32_t a, uint32_t b) const {
		uint64_t lo = a < b ? a : b, hi = a < b ? b : a, z = (lo << 32 | hi) * 0x9E3779B97F4A7C15ull;
		return (z >> 33) % plant_split_ == 0;
	}
	// History mode (round 3, after Hell Casino): no per-pair visibility state. A viewer surveys every FAR_EVERY ticks
	// (and on arrival); a player is visible at a survey when within 150, or within 155 and visible at the previous
	// survey, which is computed from the last HIST ticks' positions and the survey's band list (members beyond 150).
	// Other ticks send members of the last survey within 50. tools/sim/history_vis.cpp checks the rule.
	int history_vis_ = 0; // 1: history surveys; 3: node visibility (round 4 level 3, tools/sim/node_vis.cpp)
	std::vector<uint32_t> born_; // node mode: the tick each slot's player arrived
	std::vector<uint32_t> nborn_; // node mode: the newest arrival in each tree node
	std::vector<std::vector<std::pair<uint32_t, uint32_t>>> nenters_; // node mode: near enters since the survey
	std::vector<uint32_t> nenters_id_;
	struct Gone {
		uint32_t slot, id, tick;
	};
	std::vector<Gone> vgone_; // node mode: who left, for HIST ticks
	bool was_within(uint32_t s, size_t v, uint32_t vid, uint32_t q, uint32_t id) const;
	static constexpr uint32_t HIST = 5;
	struct Snap {
		uint32_t tick = UINT32_MAX;
		std::vector<float> x, y; // by slot
		std::vector<uint32_t> id; // by slot, 0 when the slot is free
		std::vector<uint32_t> items, gid; // Morton order
		std::vector<float> px, py;
		MortonTree tree;
	};
	std::array<Snap, HIST> hist_;
	struct Survey {
		uint32_t tick = UINT32_MAX, id = 0;
		float x = 0, y = 0;
		std::vector<std::pair<uint32_t, uint32_t>> band; // sorted (slot, id)
	};
	std::vector<Survey> survey_;
	std::vector<uint32_t> due1_; // all ones: scan_run2 keeps every player within 155
	void snapshot();
	bool member(const Survey& s, uint32_t q, uint32_t id) const;
	bool fdb_rv_chain_ = false; // FDB tuning (round 4): read versions from our own commit versions
	bool frames_wait_ = true; // false (RFD66606-6009): send frames without waiting for, or claiming, the commit
	int fdb_budget_ms_ = 0; // RFD66606-6009: ms a tick may block on FDB in all (0: no gate)
	bool early_release_ = false; // planted lane: a source drops a crossing player without waiting for its destination
	// The braid: players crossing between blocks this tick, the copies sources
	// kept until their destination was confirmed, and the --audit's world check
	// (a confirmed player missing from FDB, or FDB's newest copy not the confirmed one).
	uint64_t crossings = 0, kept = 0, released = 0, audit_lost = 0, audit_stale = 0, audit_split = 0;
	// Multi-process (tick-inventory #30): one process a slice of the ports, each its own FDB client, the world
	// shared through FDB. proc_ owns its players; the others' players are read back from FDB as read-only ghosts.
	int proc_ = 0, nproc_ = 1;
	bool relay_enabled_ = true; // RZ.2: read peers' entities as ghosts each tick; --no-relay disables it (control)
	static constexpr uint32_t BLOCK_STRIDE = 1u
	                                         << 24; // each process's block ids live in [proc*STRIDE, (proc+1)*STRIDE)

private:
	Udp& udp_;
	FdbLayer& fdb_;
	TickPool& pool_;
	int blocks_, reach_;
	int64_t colour_rv_ = -1;
	std::vector<size_t> in_flight_; // the last colour's blocks, committing during build_views
	bool commit_ok_ = true; // every earlier colour of this tick committed
	std::vector<std::string> last_packed_; // each block's last committed rows, for --audit
	// The braid (interactor-avbd-guest's contacts, ported). A player's home is
	// the block whose committed FDB value holds its newest confirmed row
	// (home_rec_, stamped with its tick); -1 before its first commit. A player
	// whose block this tick is not its home is a crossing: a contact between
	// the two blocks, which therefore get different colours. Blocks commit in
	// (colour, index) order, so when the source packs, it knows whether an
	// earlier-coloured destination committed: then it releases the player,
	// else it keeps the confirmed copy (FDB may hold two copies; the newer
	// stamp wins, and none is ever missing). After the commits, the dual step
	// moves each confirmed player's home.
	std::vector<int> home_, cur_, block_ok_;
	std::vector<std::array<uint8_t, 40>> home_rec_, pend_rec_; // confirmed, and written this tick
	std::vector<std::vector<uint32_t>> held_; // per block: crossing players whose home it is
	int blocks_total_ = 0; // blocks written this tick: the cut ones, and any still homing a player
	bool plant_;
	std::vector<uint64_t> bkeys_; // the tick's blocks: players sorted by cell before they move
	std::vector<BlockTxn> txns_;
	std::vector<int> block_colour_;
	std::vector<size_t> block_start_, live_;
	struct Scratch {
		std::vector<uint64_t> stamp;
		uint32_t gen = 0;
		std::vector<uint32_t> sends, enters, chat_from;
		std::vector<uint32_t> sends_k; // the sent players' Morton-sorted indices, for copying runs of srec_
		std::vector<std::pair<uint32_t, std::pair<int8_t, int8_t>>> bobs;
		std::vector<uint32_t> words; // scan_run's output for one viewer
		std::vector<uint32_t> scan_tmp; // scan_run2's per-candidate words for one run
		std::vector<uint32_t> words2; // split scan: the due pass's words
		std::vector<uint32_t> leaves; // history mode: ids that leave this tick
		std::vector<std::pair<uint32_t, uint32_t>> band; // history mode: this survey's members beyond 150
		Tx tx;
		uint64_t bytes = 0;
	};
	std::vector<Scratch> scratch_;
	// split scan (round 4): this tick's due players in Morton order with a tree, so a viewer scans everyone within
	// 50 and only the due quarter within 155 (the same words as one full scan)
	bool split_scan_ = true;
	std::vector<uint32_t> dk_, dqx_, dqy_, dzero_, dones_;
	std::vector<float> dpx_, dpy_;
	MortonTree dtree_;
	void build_due_tree();
	std::vector<uint64_t> sort_seq_; // encode_and_grid: the radix sort's other buffer
	std::vector<uint32_t> radix_cnt_; // encode_and_grid: per-slice bucket counts, then offsets
	void radix_sort_morton(std::vector<uint64_t>& k, std::vector<uint64_t>& tmp);
	void build_view_history(size_t v, Scratch& sc);
	void emit_view(size_t v, Scratch& sc);
	void build_view_node(size_t v, Scratch& sc);
	TerrainMap map_;
	SplitMix64 rng_;
	// hot per-slot arrays
	std::vector<bool> alive_;
	std::vector<uint32_t> ids_, next_event_, move_seq_, chat_idx_;
	std::vector<float> xs_, ys_;
	std::vector<uint8_t> states_, prev_states_, boat_lv_, layers_;
	std::vector<std::pair<int8_t, int8_t>> bob_;
	std::vector<std::string> names_;
	std::vector<std::pair<float, float>> dirs_;
	std::vector<std::array<uint8_t, STATE_RECORD>> recs_;
	std::vector<std::array<uint8_t, STATE_RECORD>>
	    srec_; // this tick's wire rows in Morton order (index k): runs copy whole
	std::vector<bool> changed_;
	std::vector<std::optional<Player>> players_;
	std::vector<View> views_;
	std::vector<bool> row_new_;
	std::vector<uint32_t> gone_; // ids to clear in FDB this tick
	std::vector<size_t> free_;
	uint32_t next_id_ = 1;
	std::unordered_map<uint32_t, size_t> conn_slot_;
	std::unordered_map<uint32_t, std::pair<Session*, uint32_t>> pending_;
	std::unordered_set<uint32_t> owned_ids_; // ids of our own players (skipped in the union read)
	std::unordered_map<uint32_t, size_t> ghost_slot_; // other processes' players by id -> slot
	std::vector<uint32_t> ghost_tick_; // per slot: the tick a ghost was last materialised
	std::vector<uint32_t> prow_gone_; // departed ids whose per-player row must be cleared
	std::vector<int64_t> ent_morton_; // per slot: the Morton code its fabric ent row is keyed under, -1 if none
	std::vector<std::pair<uint32_t, uint32_t>> ent_gone_; // departed (gid, Morton) whose fabric ent row must be cleared
	std::vector<std::pair<uint32_t, const uint8_t*>> prow_rows_; // this tick's owned rows to publish
	// grid
	std::vector<uint32_t> start_, items_, gid_, chatters_;
	std::vector<uint32_t> qx_, qy_, due_; // the sorted players in 1/64 units and due this tick, for scan_run
	MortonTree tree_; // over the Morton-sorted players, rebuilt each tick (encode_and_grid)
	std::vector<uint64_t> keys_;
	std::vector<float> px_, py_;
	std::vector<uint8_t> fl_;
	std::vector<float> stock_;
	HotspotPath big_;
	uint64_t big_k_ = 0;
	struct ZoneFrenzy {
		bool active = false;
		float x = 0, y = 0;
		uint32_t end = 0, next_start = 0;
	} zone_frenzy_[2];
	std::vector<uint32_t> server_best_;
	std::vector<std::string> chats_;
	Buf bcast_, last_world_;
	bool world_dirty_ = true;

	size_t acquire_slot(); // a slot with every per-slot array sized, for an owned player or a relay ghost
	void add_player(Session* s, const std::string& name);
	void remove_player(size_t slot);
	void ghost_materialize(uint32_t gid, float x, float y); // place/refresh a peer entity as a ghost (RZ.2 relay)
	void ghost_free(uint32_t gid); // release a ghost slot (not online, not the ent-clear lists)
	Future<Void> relay_read(); // read peers' fabric ent rows and materialise them as ghosts (RZ.2 relay)
	void handle(size_t slot, const CMsg& m);
	void reject(size_t slot, uint8_t opc, uint8_t r);
	template <class F>
	void fish_event(size_t slot, F f);
	template <class F>
	void send_wallet(size_t slot, uint8_t kind, F extra);
	void send_wallet(size_t slot, uint8_t kind) {
		send_wallet(slot, kind, [](Buf&) {});
	}
	void feed(uint8_t typ, size_t slot, uint16_t species, uint32_t wh, uint8_t band, uint8_t extra);
	void set_activity(size_t slot, uint8_t act);
	void escape(size_t slot, uint8_t reason);
	void clear_cast(size_t slot);
	void sweep_pending();
	void on_use(size_t slot, uint32_t seq);
	void on_layer(size_t slot, uint8_t layer);
	void update_vessel(size_t slot);
	uint8_t fishing_level(size_t slot) const;
	void on_move(size_t slot, uint32_t seq, float dx, float dy);
	void on_cast(size_t slot, float x, float y);
	bool in_frenzy(uint8_t zone, float x, float y) const;
	void on_hook(size_t slot);
	void on_fight_end(size_t slot, const std::vector<uint16_t>& toggles);
	void record_catch(size_t slot, const Cast& c, bool flagged);
	bool at_town(size_t slot) const;
	std::optional<std::pair<uint16_t, uint64_t>> sell_all(size_t slot);
	void on_sell(size_t slot);
	void on_buy_boat(size_t slot, uint8_t level);
	void on_open_box(size_t slot, uint8_t tier);
	void on_pick(size_t slot, uint8_t index);
	void on_chat(size_t slot, const std::string& text);
	void simulate();
	size_t alloc_ghost_slot(uint32_t id);
	void colour_blocks();
	void run_block(size_t b);
	void encode_and_grid();
	Future<Void> commit_start();
	Future<bool> commit_finish();
	void build_views();
	void send_views();
	void build_view(size_t v, Scratch& sc);
};
