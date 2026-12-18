#include <unordered_map>
#include "world.hpp"
#include "fabric.hpp"
#include "../../morton/morton_tree.hpp"
// scan_run_gen.h is C11 (uint32_t *restrict buffers); C++ spells restrict __restrict.
#define restrict __restrict
extern "C" {
#include "../../morton/scan_run_gen.h"
#include "../../morton/row_gen.h"
}
#undef restrict
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

constexpr uint32_t TICK_HZ = 20;
constexpr float AOI = 150.0f, AOI_KEEP = 155.0f, NEAR = 50.0f, CELL = 25.0f;
constexpr uint32_t FAR_EVERY = 4;
constexpr size_t GRID = 400, STOCK_GRID = 100, DENSITY = 32, LEAVE_UDP_IDS = 300, BOBBERS_MAX = 200;
constexpr double STOCK_CELL = 100.0;
constexpr uint32_t NO_INDEX = UINT32_MAX;
constexpr uint8_t FL_CHANGED = 1, FL_CHAT = 2, FL_DUE = 4;

static double ms_since(std::chrono::steady_clock::time_point t) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

static std::pair<size_t, size_t> cell_xy(float x, float y) {
	return { std::min((size_t)(x / CELL), GRID - 1), std::min((size_t)(y / CELL), GRID - 1) };
}

// A cell's key is its Morton code (x in the even bits, y in the odd): sorted by it, the players of a square of
// cells are one run, so the blocks cut from the sorted players are Morton ranges, compact instead of row strips
// (tools/aoi: straddling pairs 60 to 36 in 2D). GRID is 400, so 9 bits an axis and MCELLS codes.
constexpr size_t MBITS = 9, MCELLS = (size_t)1 << (2 * MBITS);
static_assert(GRID <= ((size_t)1 << MBITS), "a cell coordinate fits MBITS bits");
static uint32_t morton(size_t cx, size_t cy) {
	return morton2d((uint32_t)cx, (uint32_t)cy);
}
static std::pair<size_t, size_t> unmorton(uint32_t m) {
	uint32_t x, y;
	morton2d_inverse(m, x, y);
	return { x, y };
}

// A coordinate in 1/64 units, as scan_run takes it (GarrisonScan.lean: rounded, so a distance moves by at most
// 0.0111; the thresholds there lean safe).
static uint32_t quantize(float x) {
	float s = x * 64.0f;
	return s <= 0.0f ? 0u : s >= 640000.0f ? 640000u : (uint32_t)lrintf(s);
}

static size_t stock_cell(float x, float y) {
	size_t cx = std::min((size_t)((double)x / STOCK_CELL), STOCK_GRID - 1);
	size_t cy = std::min((size_t)((double)y / STOCK_CELL), STOCK_GRID - 1);
	return cy * STOCK_GRID + cx;
}

static uint64_t now_nanos() {
	timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static std::string trim(const std::string& s) {
	size_t a = 0, b = s.size();
	while (a < b && std::isspace((unsigned char)s[a]))
		a++;
	while (b > a && std::isspace((unsigned char)s[b - 1]))
		b--;
	return s.substr(a, b - a);
}

static std::string clean_name(const std::string& name, uint32_t id) {
	std::string n;
	for (char c : trim(name))
		if (std::isalnum((unsigned char)c) || c == ' ' || c == '_' || c == '-' || c == '.')
			n += c;
	n = trim(n);
	if (n.empty() || n.size() > game().world.name_max_bytes)
		return "angler" + std::to_string(id);
	return n;
}

World::World(uint64_t seed, TerrainMap map, Udp& udp, FdbLayer& fdb, TickPool& pool, int blocks, int reach, bool plant)
  : udp_(udp), fdb_(fdb), pool_(pool), blocks_(blocks < 1 ? 1 : blocks), reach_(reach), plant_(plant),
    scratch_((size_t)pool.threads()), map_(std::move(map)), rng_{ seed ^ 0xA5A55A5ADEADBEEFull ^ now_nanos() },
    start_(MCELLS + 1, 0), stock_(STOCK_GRID * STOCK_GRID, 1.0f), big_(seed, map_),
    server_best_(game().species.size(), 0) {
	for (auto& z : zone_frenzy_)
		z.next_start = 600 + rng_.below(1200);
}

// ---- players ----

// A slot with every per-slot array sized for it, for the caller to fill. Shared by add_player and the relay
// ghost so the two never diverge in what they size.
size_t World::acquire_slot() {
	size_t slot;
	if (!free_.empty()) {
		slot = free_.back();
		free_.pop_back();
	} else {
		slot = alive_.size();
		alive_.push_back(false);
		ids_.push_back(0), xs_.push_back(0), ys_.push_back(0), states_.push_back(0), prev_states_.push_back(0);
		bob_.push_back({ 0, 0 }), next_event_.push_back(NO_INDEX), move_seq_.push_back(0), names_.emplace_back();
		boat_lv_.push_back(0), layers_.push_back(0), dirs_.push_back({ 0, 0 }), chat_idx_.push_back(NO_INDEX);
		recs_.push_back({}), changed_.push_back(false), players_.emplace_back(), views_.emplace_back();
		row_new_.push_back(false);
		ent_morton_.push_back(-1);
		home_.push_back(-1), cur_.push_back(-1), home_rec_.push_back({}), pend_rec_.push_back({});
	}
	return slot;
}

// Owner-partition the id space (proc in the high 8 bits) so ids are globally unique across copies: a ghost
// keeps the peer's own id, colliding with neither this copy's players nor the wire. proc 0 still starts at 1.
void World::set_instance(int proc, int nproc) {
	proc_ = proc;
	nproc_ = nproc;
	next_id_ = ((uint32_t)proc << 24) + 1;
}

void World::add_player(Session* s, const std::string& name) {
	size_t slot = acquire_slot();
	uint32_t id = next_id_++;
	double x = 0, y = 0;
	for (int i = 0; spawn_gather_ && i < 64; i++) { // stress: every player at one gathering point (--spawn-gather)
		x = gather_x_ + (rng_.f64() - 0.5) * 40.0, y = gather_y_ + (rng_.f64() - 0.5) * 40.0;
		if (map_.allowed_at((float)x, (float)y, coast::LAYER_FOOT))
			goto placed;
	}
	for (int i = 0; i < 64; i++) {
		y = 200.0 + rng_.f64() * 9600.0;
		x = coast::coast_x(y) - 10.0 - rng_.f64() * 60.0;
		if (map_.allowed_at((float)x, (float)y, coast::LAYER_FOOT))
			break;
		if (map_.allowed_at((float)x - 25.0f, (float)y, coast::LAYER_FOOT)) {
			x -= 25.0;
			break;
		}
	}
placed:
	alive_[slot] = true;
	ids_[slot] = id;
	xs_[slot] = (float)x, ys_[slot] = (float)y;
	states_[slot] = prev_states_[slot] = pack_state(coast::VESSEL_FOOT, ACT_IDLE);
	bob_[slot] = { 0, 0 };
	next_event_[slot] = NO_INDEX;
	move_seq_[slot] = 0;
	names_[slot] = clean_name(name, id);
	boat_lv_[slot] = 0;
	layers_[slot] = coast::LAYER_FOOT;
	dirs_[slot] = { 0, 0 };
	chat_idx_[slot] = NO_INDEX;
	row_new_[slot] = true;
	ent_morton_[slot] = -1; // no fabric row written for this freshly placed player yet
	home_[slot] = -1;
	if (born_.size() <= slot)
		born_.resize(slot + 1, 0);
	born_[slot] = tick;
	View& v = views_[slot];
	v.vis.clear(), v.out.clear(), v.events.clear(), v.unrel.clear();
	Player p;
	p.sess = s;
	p.best_wh.assign(game().species.size(), 0);
	players_[slot] = std::move(p);
	conn_slot_[s->conn] = slot;
	owned_ids_.insert(id);
	online++;
	Buf& ev = views_[slot].events;
	size_t a = begin(ev, op::S_WELCOME);
	put(ev, id), put(ev, tick), put(ev, (float)x), put(ev, (float)y), put_str(ev, names_[slot]);
	end(ev, a);
	a = begin(ev, op::S_HOTSPOT);
	put(ev, tick), put(ev, (float)big_.x), put(ev, (float)big_.y), put(ev, (float)core().radius);
	end(ev, a);
	send_wallet(slot, fish::W_UPDATE);
	views_[slot].events.insert(views_[slot].events.end(), last_world_.begin(), last_world_.end());
}

void World::remove_player(size_t slot) {
	if (players_[slot])
		conn_slot_.erase(players_[slot]->sess->conn);
	players_[slot].reset();
	gone_.push_back(ids_[slot]);
	prow_gone_.push_back(ids_[slot]);
	if (ent_morton_[slot] >= 0) { // clear its fabric row at the Morton it last held, then forget it
		ent_gone_.push_back({ ids_[slot], (uint32_t)ent_morton_[slot] });
		ent_morton_[slot] = -1;
	}
	owned_ids_.erase(ids_[slot]);
	if (history_vis_ == 3)
		vgone_.push_back({ (uint32_t)slot, ids_[slot], tick });
	alive_[slot] = false;
	home_[slot] = -1; // its home block drops it at its next commit
	ids_[slot] = 0;
	next_event_[slot] = NO_INDEX;
	chat_idx_[slot] = NO_INDEX;
	View& v = views_[slot];
	v.vis.clear(), v.out.clear(), v.events.clear(), v.unrel.clear();
	free_.push_back(slot);
	online--;
}

// Place or refresh a ghost: a peer's entity as a slot this copy's viewers see but that it never simulates or
// writes (no Player, so colour_blocks skips it). The 13-byte record is filled as run_block fills an owned one.
void World::ghost_materialize(uint32_t gid, float x, float y) {
	std::unordered_map<uint32_t, size_t>::iterator found = ghost_slot_.find(gid);
	size_t slot;
	if (found != ghost_slot_.end()) {
		slot = found->second;
	} else {
		slot = acquire_slot();
		ghost_slot_[gid] = slot;
		names_[slot].clear(); // the fabric row carries no name
		if (born_.size() <= slot) {
			born_.resize(slot + 1, 0);
		}
		born_[slot] = tick;
	}
	alive_[slot] = true;
	players_[slot].reset();
	ids_[slot] = gid;
	xs_[slot] = x, ys_[slot] = y;
	states_[slot] = prev_states_[slot] = pack_state(coast::VESSEL_FOOT, ACT_IDLE);
	layers_[slot] = coast::LAYER_FOOT;
	boat_lv_[slot] = 0;
	move_seq_[slot] = 0;
	dirs_[slot] = { 0.0f, 0.0f };
	chat_idx_[slot] = NO_INDEX;
	next_event_[slot] = NO_INDEX;
	row_new_[slot] = false;
	changed_[slot] = false;
	ent_morton_[slot] = -1;
	home_[slot] = -1;
	std::array<uint8_t, STATE_RECORD>& record = recs_[slot];
	std::memcpy(&record[0], &gid, 4);
	std::memcpy(&record[4], &x, 4);
	std::memcpy(&record[8], &y, 4);
	record[12] = states_[slot];
}

// Release a ghost's slot. Unlike remove_player it leaves online and the ent-clear lists alone: a ghost was never
// an owned player, and its ent row belongs to the copy that owns it.
void World::ghost_free(uint32_t gid) {
	std::unordered_map<uint32_t, size_t>::iterator found = ghost_slot_.find(gid);
	if (found == ghost_slot_.end()) {
		return;
	}
	size_t slot = found->second;
	ghost_slot_.erase(found);
	alive_[slot] = false;
	players_[slot].reset();
	ent_morton_[slot] = -1;
	ids_[slot] = 0;
	View& view = views_[slot];
	view.vis.clear(), view.out.clear(), view.events.clear(), view.unrel.clear();
	free_.push_back(slot);
}

// The relay/halo read (RZ.2): a copy reads peers' committed fabric rows and shows them to its own viewers as
// ghosts, newest per gid by HLC. Read-only, so it never feeds a write. A lone copy has no peers and does nothing.
Future<Void> World::relay_read() {
	if (nproc_ <= 1 || !relay_enabled_) {
		co_return;
	}
	std::vector<EntRow> rows;
	bool read = co_await fdb_.read_ents(rows);
	if (!read) {
		co_return;
	}
	std::unordered_map<uint32_t, fabric::Packet> newest; // the freshest row per peer gid; our own are not ghosts
	for (EntRow& row : rows) {
		if (row.owner == (uint32_t)proc_) {
			continue;
		}
		fabric::Packet packet =
		    fabric::decodeEntityValue(StringRef((const uint8_t*)row.value.data(), (int)row.value.size()), row.gid);
		std::unordered_map<uint32_t, fabric::Packet>::iterator held = newest.find(row.gid);
		// The packed HLC orders as the Clock does (pack is monotone), so the u64 compares directly.
		if (held == newest.end() || held->second.hlc < packet.hlc) {
			newest[row.gid] = packet;
		}
	}
	std::unordered_set<uint32_t> present;
	for (std::pair<const uint32_t, fabric::Packet>& peer : newest) {
		float x = (float)((double)peer.second.position[0] / 1000.0); // micrometres back to the provisional unit
		float y = (float)((double)peer.second.position[1] / 1000.0);
		ghost_materialize(peer.first, x, y);
		present.insert(peer.first);
	}
	// A ghost the read no longer carries has left this copy's view: its owner cleared or stopped publishing it.
	std::vector<uint32_t> departed;
	for (std::pair<const uint32_t, size_t>& ghost : ghost_slot_) {
		if (present.count(ghost.first) == 0) {
			departed.push_back(ghost.first);
		}
	}
	for (uint32_t gid : departed) {
		ghost_free(gid);
	}
	co_return;
}

void World::on_open(Session* s) {
	pending_[s->conn] = { s, tick };
}

void World::on_close(Session* s) {
	pending_.erase(s->conn);
	auto it = conn_slot_.find(s->conn);
	if (it != conn_slot_.end())
		remove_player(it->second);
}

bool World::on_msg(Session* s, const CMsg& m) {
	auto it = conn_slot_.find(s->conn);
	if (it != conn_slot_.end()) {
		handle(it->second, m);
		return true;
	}
	auto pit = pending_.find(s->conn);
	if (pit == pending_.end())
		return true;
	pending_.erase(pit);
	if (m.kind == op::C_HELLO) {
		add_player(s, m.text);
		return true;
	}
	return false; // anything but HELLO first: drop
}

void World::sweep_pending() {
	if (tick % TICK_HZ != 0)
		return;
	for (auto it = pending_.begin(); it != pending_.end();) {
		if (tick - it->second.second >= 5 * TICK_HZ) {
			it->second.first->kill = true;
			it = pending_.erase(it);
		} else
			++it;
	}
}

void World::reject(size_t slot, uint8_t opc, uint8_t r) {
	Buf& ev = views_[slot].events;
	size_t a = begin(ev, op::S_REJECT);
	ev.push_back(opc), ev.push_back(r);
	end(ev, a);
}

template <class F>
void World::fish_event(size_t slot, F f) {
	Buf& ev = views_[slot].events;
	size_t a = begin(ev, op::S_FISH);
	f(ev);
	end(ev, a);
}

template <class F>
void World::send_wallet(size_t slot, uint8_t kind, F extra) {
	const Player& p = *players_[slot];
	const Game& g = game();
	Buf& ev = views_[slot].events;
	size_t a = begin(ev, op::S_WALLET);
	put(ev, p.cents);
	ev.push_back((uint8_t)p.cooler.size());
	ev.push_back(g.boats[p.boat_level].cooler);
	ev.push_back(p.boat_level);
	ev.push_back(state_vessel(states_[slot]));
	for (int i = 0; i < 3; i++)
		put<uint16_t>(ev, (uint16_t)p.boxes_bought[i]);
	for (int i = 0; i < 3; i++)
		ev.push_back((uint8_t)std::min<uint32_t>(p.since_epic[i], 255));
	for (int i = 0; i < 3; i++)
		ev.push_back((uint8_t)std::min<uint32_t>(p.since_leg[i], 255));
	for (int i = 0; i < NUM_STATS; i++)
		put(ev, p.stats[i]);
	put(ev, p.dex_mask);
	if (p.has_box) {
		ev.push_back(1), ev.push_back(p.box_tier);
		for (auto& [s, r, b] : p.box_cards)
			ev.push_back(s), ev.push_back(r), put(ev, b);
	} else
		ev.push_back(0);
	ev.push_back(kind);
	extra(ev);
	end(ev, a);
}

void World::feed(uint8_t typ, size_t slot, uint16_t species, uint32_t wh, uint8_t band, uint8_t extra) {
	Buf& b = bcast_;
	size_t a = begin(b, op::S_FEED);
	b.push_back(typ);
	if (slot == SIZE_MAX)
		put<uint32_t>(b, 0), put_str(b, "");
	else
		put(b, ids_[slot]), put_str(b, names_[slot]);
	put(b, species), put(b, wh), b.push_back(band), b.push_back(extra);
	end(b, a);
}

void World::set_activity(size_t slot, uint8_t act) {
	states_[slot] = pack_state(state_vessel(states_[slot]), act);
}

void World::escape(size_t slot, uint8_t reason) {
	auto& c = players_[slot]->cast;
	if (!c)
		return;
	uint16_t sp = 0xFFFF;
	uint8_t band = 0xFF;
	if (c->phase >= ACT_BITING)
		sp = c->species, band = c->band;
	clear_cast(slot);
	fish_event(slot, [&](Buf& e) { e.push_back(fish::ESCAPED), e.push_back(reason), put(e, sp), e.push_back(band); });
}

void World::clear_cast(size_t slot) {
	if (players_[slot])
		players_[slot]->cast.reset();
	next_event_[slot] = NO_INDEX;
	bob_[slot] = { 0, 0 };
	set_activity(slot, ACT_IDLE);
}

void World::handle(size_t slot, const CMsg& m) {
	switch (m.kind) {
	case op::C_HELLO:
		return reject(slot, op::C_HELLO, reason::BAD_STATE);
	case op::C_MOVE:
		return on_move(slot, m.seq, m.x, m.y);
	case op::C_USE:
		return on_use(slot, m.seq);
	case op::C_LAYER:
		return on_layer(slot, m.u8);
	case op::C_CAST:
		return on_cast(slot, m.x, m.y);
	case op::C_HOOK:
		return on_hook(slot);
	case op::C_FIGHT_END:
		return on_fight_end(slot, m.toggles);
	case op::C_SELL:
		return on_sell(slot);
	case op::C_BUY_BOAT:
		return on_buy_boat(slot, m.u8);
	case op::C_OPEN_BOX:
		return on_open_box(slot, m.u8);
	case op::C_PICK:
		return on_pick(slot, m.u8);
	case op::C_CHAT:
		return on_chat(slot, m.text);
	}
}

// ---- core: USE, LAYER, MOVE ----

void World::on_use(size_t slot, uint32_t seq) {
	const Core& c = core();
	Player& p = *players_[slot];
	if (p.last_use && tick - *p.last_use < c.cooldown_ticks)
		return reject(slot, op::C_USE, reason::TOO_SOON);
	p.last_use = tick;
	size_t i = c.roll(rng_.f64());
	p.cents += c.outcomes[i].reward;
	p.use_total += c.outcomes[i].reward;
	Buf& ev = views_[slot].events;
	size_t a = begin(ev, op::S_RESULT);
	put(ev, seq), put(ev, (uint16_t)i), put(ev, p.use_total);
	end(ev, a);
	send_wallet(slot, fish::W_UPDATE);
}

void World::on_layer(size_t slot, uint8_t layer) {
	if (!map_.allowed_at(xs_[slot], ys_[slot], layer))
		return reject(slot, op::C_LAYER, reason::LAYER);
	if (!map_.is_free(layer) && layer > coast::boat_layer(boat_lv_[slot]))
		return reject(slot, op::C_LAYER, reason::LAYER_LOCKED);
	uint8_t old = layers_[slot];
	if (layer == old)
		return;
	layers_[slot] = layer;
	if (players_[slot]->cast)
		escape(slot, fish::ESC_MOVED);
	update_vessel(slot);
	if (old != coast::LAYER_FOOT && layer == coast::LAYER_FOOT) {
		if (auto s = sell_all(slot)) {
			auto [n, total] = *s;
			return send_wallet(slot, fish::W_SOLD, [&](Buf& e) { put(e, n), put(e, total); });
		}
	}
	send_wallet(slot, fish::W_UPDATE);
}

void World::update_vessel(size_t slot) {
	states_[slot] = pack_state(coast::vessel_of_layer(layers_[slot]), state_act(states_[slot]));
}

uint8_t World::fishing_level(size_t slot) const {
	return layers_[slot] != coast::LAYER_FOOT ? layers_[slot] - coast::LAYER_SKIFF : 0;
}

void World::on_move(size_t slot, uint32_t seq, float dx, float dy) {
	auto dir = unit_dir(dx, dy);
	move_seq_[slot] = seq;
	dirs_[slot] = dir;
	Player& p = *players_[slot];
	p.dir = dir;
	if ((dir.first != 0 || dir.second != 0) && p.cast)
		escape(slot, fish::ESC_MOVED);
}

// ---- Tidepool: fishing ----

void World::on_cast(size_t slot, float x, float y) {
	const Game& g = game();
	float px = xs_[slot], py = ys_[slot];
	uint8_t level = fishing_level(slot);
	const Player& p = *players_[slot];
	int err = -1;
	if (p.cast || p.dir.first != 0 || p.dir.second != 0)
		err = reason::BAD_STATE;
	else if (p.cooler.size() >= g.boats[p.boat_level].cooler)
		err = reason::COOLER_FULL;
	else if (std::sqrt((x - px) * (x - px) + (y - py) * (y - py)) > (float)g.world.cast_range)
		err = reason::OUT_OF_RANGE;
	else if (!coast::in_bounds(x, y) || !coast::is_open_water(x, y))
		err = reason::NOT_WATER;
	else if (coast::zone_at(x, y) > level)
		err = reason::ZONE_LOCKED;
	if (err >= 0)
		return reject(slot, op::C_CAST, (uint8_t)err);
	uint8_t zone = coast::zone_at(x, y);
	bool frenzy = in_frenzy(zone, x, y);
	double luck = p.eff[STAT_LUCK], bite_eff = p.eff[STAT_BITE];
	double bestk = INFINITY;
	uint16_t best = 0;
	for (auto& s : g.species) {
		if (s.zone != zone)
			continue;
		double w = rules::species_weight(s, luck, frenzy);
		double k = -std::log(1.0 - rng_.f64()) / w;
		if (k < bestk)
			bestk = k, best = s.id;
	}
	const GSpecies& sp = g.species[best];
	double u = rng_.f64(), a = rng_.f64(), b = rng_.f64();
	auto [wh, band] = rules::roll_weight(sp, luck, u, a, b);
	double difficulty = rules::fight_difficulty(sp, (double)wh / 100.0);
	size_t cell = stock_cell(x, y);
	bool structure = rules::on_structure(x, y);
	double delay = rules::bite_delay_s(rng_.f64(), bite_eff, (double)stock_[cell], frenzy, structure);
	uint32_t bite_tick = tick + (uint32_t)std::ceil(delay * TICK_HZ);
	uint8_t n_nib = (uint8_t)rng_.below(3);
	uint32_t nib[2] = { NO_INDEX, NO_INDEX };
	for (int i = 0; i < n_nib; i++) {
		double t = delay * (0.3 + 0.55 * rng_.f64());
		nib[i] = tick + (uint32_t)std::max(std::ceil(t * TICK_HZ), 1.0);
	}
	if (nib[1] < nib[0])
		std::swap(nib[0], nib[1]);
	Cast c{ x,
		    y,
		    zone,
		    sp.id,
		    wh,
		    band,
		    difficulty,
		    frenzy,
		    cell,
		    rules::hook_window_ms(sp),
		    ACT_WAITING,
		    { nib[0], nib[1] },
		    n_nib,
		    0,
		    bite_tick,
		    0,
		    0,
		    0,
		    std::nullopt,
		    0 };
	next_event_[slot] = n_nib > 0 ? std::min(nib[0], bite_tick) : bite_tick;
	players_[slot]->cast = c;
	bob_[slot] = { (int8_t)std::clamp(std::round(x - px), -127.0f, 127.0f),
		           (int8_t)std::clamp(std::round(y - py), -127.0f, 127.0f) };
	set_activity(slot, ACT_WAITING);
	fish_event(slot, [&](Buf& e) {
		e.push_back(fish::CAST_OK), put(e, x), put(e, y), e.push_back(zone), e.push_back(frenzy);
	});
}

bool World::in_frenzy(uint8_t zone, float x, float y) const {
	const Game& g = game();
	if (zone == 0) {
		float r = (float)g.world.big_frenzy_radius, fx = (float)big_.x, fy = (float)big_.y;
		return (x - fx) * (x - fx) + (y - fy) * (y - fy) <= r * r;
	}
	const ZoneFrenzy& z = zone_frenzy_[zone - 1];
	if (z.active) {
		float r = (float)g.world.zone_frenzy_radius;
		return (x - z.x) * (x - z.x) + (y - z.y) * (y - z.y) <= r * r;
	}
	return false;
}

void World::on_hook(size_t slot) {
	Player& p = *players_[slot];
	if (!p.cast)
		return reject(slot, op::C_HOOK, reason::BAD_STATE);
	Cast& c = *p.cast;
	if (c.phase == ACT_WAITING) {
		clear_cast(slot);
		fish_event(slot, [](Buf& e) { e.push_back(fish::SPOOKED); });
	} else if (c.phase == ACT_BITING && tick <= c.hook_until) {
		const GSpecies& sp = game().species[c.species];
		auto params = rules::fight_params(sp, c.difficulty, p.eff[STAT_ROD], p.eff[STAT_REEL], p.eff[STAT_LINE]);
		uint32_t seed = (uint32_t)(rng_.next() >> 32);
		c.phase = ACT_FIGHTING;
		c.seed = seed;
		c.params = params;
		c.fight_start = tick;
		next_event_[slot] = tick + rules::FIGHT_TIMEOUT_S * TICK_HZ;
		set_activity(slot, ACT_FIGHTING);
		fish_event(slot, [&](Buf& e) {
			e.push_back(fish::FIGHT), put(e, seed), e.push_back(params.style), put(e, params.h), put(e, params.fill);
			put(e, params.drain), put(e, params.sc), put(e, params.rs), put(e, params.max_ticks);
		});
	} else if (c.phase == ACT_BITING) {
		clear_cast(slot);
		fish_event(slot, [](Buf& e) { e.push_back(fish::MISSED); });
	} else
		reject(slot, op::C_HOOK, reason::BAD_STATE);
}

void World::on_fight_end(size_t slot, const std::vector<uint16_t>& toggles) {
	Player& p = *players_[slot];
	if (!p.cast || p.cast->phase != ACT_FIGHTING)
		return reject(slot, op::C_FIGHT_END, reason::BAD_STATE);
	Cast c = *p.cast;
	const rules::FightParams& params = *c.params;
	for (size_t i = 1; i < toggles.size(); i++)
		if (toggles[i] <= toggles[i - 1])
			return reject(slot, op::C_FIGHT_END, reason::BAD_INPUT);
	if (!toggles.empty() && toggles.back() >= params.max_ticks)
		return reject(slot, op::C_FIGHT_END, reason::BAD_INPUT);
	auto [landed, ticks] = fight_replay(c.seed, params, toggles);
	double elapsed = (double)(tick - c.fight_start) / TICK_HZ;
	int bad = rules::fight_time_ok(ticks, elapsed);
	if (bad >= 0)
		return escape(slot, (uint8_t)bad);
	if (!landed)
		return escape(slot, fish::ESC_LOST);
	clear_cast(slot);
	record_catch(slot, c, rules::looks_inhuman(toggles.size(), ticks));
}

void World::record_catch(size_t slot, const Cast& c, bool flagged) {
	const Game& g = game();
	const GSpecies& sp = g.species[c.species];
	Player& p = *players_[slot];
	uint64_t value = rules::fish_value_cents(sp, c.wh, p.eff[STAT_MARKET]);
	uint64_t bounty = rules::bounty_cents(sp, c.wh);
	uint32_t bit = 1u << sp.id;
	bool first = (p.dex_mask & bit) == 0;
	p.dex_mask |= bit;
	bool pb = c.wh > p.best_wh[sp.id];
	if (pb)
		p.best_wh[sp.id] = c.wh;
	if (sp.price)
		p.cooler.emplace_back(sp.id, c.wh, value);
	else
		p.cents += bounty;
	uint64_t dex_reward = 0;
	if (first) {
		bool all = true;
		for (auto& s : g.species)
			if (s.zone == sp.zone && !(p.dex_mask & (1u << s.id)))
				all = false;
		if (all) {
			dex_reward = g.zones[sp.zone].dex_reward * 100;
			p.cents += dex_reward;
		}
	}
	float& st = stock_[c.stock_cell];
	st = std::max(st - (float)rules::STOCK_PER_CATCH, (float)rules::STOCK_MIN);
	uint8_t flags = (first ? fish::CF_FIRST : 0) | (c.frenzy ? fish::CF_FRENZY : 0) |
	                (!sp.price ? fish::CF_RELEASE : 0) | (flagged ? fish::CF_FLAGGED : 0) |
	                (pb ? fish::CF_PERSONAL_BEST : 0);
	uint16_t species = sp.id;
	uint32_t wh = c.wh;
	uint8_t band = c.band;
	fish_event(slot, [&](Buf& e) {
		e.push_back(fish::CAUGHT), put(e, species), put(e, wh), e.push_back(band), put(e, value), put(e, bounty);
		put(e, dex_reward), e.push_back(flags);
	});
	send_wallet(slot, fish::W_UPDATE);
	if (!flagged) {
		if (band != rules::BAND_NORMAL || sp.rarity >= 2)
			feed(fish::FEED_CATCH, slot, species, wh, band, 0);
		if (wh > server_best_[species]) {
			bool had = server_best_[species] > 0;
			server_best_[species] = wh;
			if (had && band != rules::BAND_NORMAL)
				feed(fish::FEED_SERVER_BEST, slot, species, wh, band, 0);
		}
		if (dex_reward > 0)
			feed(fish::FEED_DEX, slot, 0, 0, 0, sp.zone);
	}
}

bool World::at_town(size_t slot) const {
	return state_vessel(states_[slot]) == coast::VESSEL_FOOT &&
	       coast::near_building(xs_[slot], ys_[slot], game().world.interact_radius);
}

std::optional<std::pair<uint16_t, uint64_t>> World::sell_all(size_t slot) {
	Player& p = *players_[slot];
	if (p.cooler.empty())
		return std::nullopt;
	uint64_t total = 0;
	for (auto& f : p.cooler)
		total += std::get<2>(f);
	uint16_t n = (uint16_t)p.cooler.size();
	p.cooler.clear();
	p.cents += total;
	return std::make_pair(n, total);
}

void World::on_sell(size_t slot) {
	if (!at_town(slot))
		return reject(slot, op::C_SELL, reason::NOT_AT_TOWN);
	auto s = sell_all(slot);
	if (!s)
		return reject(slot, op::C_SELL, reason::EMPTY);
	auto [n, total] = *s;
	send_wallet(slot, fish::W_SOLD, [&](Buf& e) { put(e, n), put(e, total); });
}

void World::on_buy_boat(size_t slot, uint8_t level) {
	const Game& g = game();
	bool town = at_town(slot);
	Player& p = *players_[slot];
	int err = -1;
	if (level >= g.boats.size() || level == 0)
		err = reason::BAD_INPUT;
	else if (!town)
		err = reason::NOT_AT_TOWN;
	else if (level <= p.boat_level)
		err = reason::ALREADY_OWNED;
	else if (level != p.boat_level + 1)
		err = reason::NEED_BOAT;
	else if (p.cents < g.boats[level].price * 100)
		err = reason::NO_MONEY;
	if (err >= 0)
		return reject(slot, op::C_BUY_BOAT, (uint8_t)err);
	p.cents -= g.boats[level].price * 100;
	p.boat_level = level;
	boat_lv_[slot] = level;
	update_vessel(slot);
	send_wallet(slot, fish::W_BOAT, [&](Buf& e) { e.push_back(level); });
	feed(fish::FEED_BOAT, slot, 0, 0, 0, level);
}

void World::on_open_box(size_t slot, uint8_t tier) {
	const Game& g = game();
	if (tier >= g.boxes.size())
		return reject(slot, op::C_OPEN_BOX, reason::BAD_INPUT);
	const GBox& b = g.boxes[tier];
	bool town = at_town(slot);
	Player& p = *players_[slot];
	size_t t = tier;
	uint64_t price = rules::box_price_cents(b, p.boxes_bought[t]);
	int err = -1;
	if (!town)
		err = reason::NOT_AT_TOWN;
	else if (p.has_box)
		err = reason::PENDING_BOX;
	else if (p.boat_level < b.boat_level)
		err = reason::NEED_BOAT;
	else if (b.max_bought && p.boxes_bought[t] >= *b.max_bought)
		err = reason::SOLD_OUT;
	else if (p.cents < price)
		err = reason::NO_MONEY;
	if (err >= 0)
		return reject(slot, op::C_OPEN_BOX, (uint8_t)err);
	auto odds = rules::box_odds(b, p.since_epic[t], p.since_leg[t]);
	bool first_box = p.boxes_bought[t] == 0;
	uint32_t se = p.since_epic[t], sl = p.since_leg[t];
	uint8_t tiers[3];
	for (auto& k : tiers)
		k = rules::tier_from_u(odds, rng_.f64());
	uint8_t best = *std::max_element(tiers, tiers + 3);
	if (best < 2 && se + 1 >= b.epic_pity)
		tiers[0] = 2;
	if (b.legendary_pity && best < 3 && sl + 1 >= *b.legendary_pity)
		tiers[0] = 3;
	if (first_box && best < 1 && tiers[0] == 0)
		tiers[0] = 1;
	size_t k = rng_.below(3);
	std::swap(tiers[0], tiers[k]);
	best = *std::max_element(tiers, tiers + 3);
	uint8_t stats[NUM_STATS] = { 0, 1, 2, 3, 4, 5 };
	for (int i = 0; i < 3; i++)
		std::swap(stats[i], stats[i + rng_.below((uint32_t)(NUM_STATS - i))]);
	for (int i = 0; i < 3; i++)
		p.box_cards[i] = { stats[i], tiers[i], rules::boost_amount(tiers[i], rng_.f64()) };
	p.cents -= price;
	p.boxes_bought[t]++;
	p.since_epic[t] = best >= 2 ? 0 : p.since_epic[t] + 1;
	p.since_leg[t] = best >= 3 ? 0 : p.since_leg[t] + 1;
	p.has_box = true;
	p.box_tier = tier;
	send_wallet(slot, fish::W_BOX, [&](Buf& e) { e.push_back(tier), put(e, price); });
	if (best == 3)
		feed(fish::FEED_LEGENDARY_BOX, slot, 0, 0, 0, tier);
}

void World::on_pick(size_t slot, uint8_t index) {
	Player& p = *players_[slot];
	if (!p.has_box)
		return reject(slot, op::C_PICK, reason::BAD_STATE);
	if (index > 2)
		return reject(slot, op::C_PICK, reason::BAD_INPUT);
	auto [stat, rarity, boost] = p.box_cards[index];
	(void)rarity;
	p.stats[stat] += boost;
	p.eff = rules::stat_effs(p.stats);
	p.has_box = false;
	send_wallet(slot, fish::W_PICKED, [&](Buf& e) { e.push_back(stat), put(e, boost); });
}

static bool has_control(const std::string& t) {
	for (size_t i = 0; i < t.size(); i++) {
		unsigned char c = (unsigned char)t[i];
		if (c < 0x20 || c == 0x7F)
			return true;
		if (c == 0xC2 && i + 1 < t.size() && (unsigned char)t[i + 1] >= 0x80 && (unsigned char)t[i + 1] <= 0x9F)
			return true;
	}
	return false;
}

void World::on_chat(size_t slot, const std::string& text) {
	const Game& g = game();
	std::string t = trim(text);
	if (t.empty() || t.size() > g.world.chat_max_bytes || has_control(t))
		return reject(slot, op::C_CHAT, reason::BAD_INPUT);
	Player& p = *players_[slot];
	if (tick < p.chat_ready || chat_idx_[slot] != NO_INDEX)
		return reject(slot, op::C_CHAT, reason::RATE);
	p.chat_ready = tick + g.world.chat_cooldown_ticks;
	chat_idx_[slot] = (uint32_t)chats_.size();
	chats_.push_back(t);
}

// ---- the tick ----

void World::simulate() {
	const Game& g = game();
	for (size_t s = 0; s < alive_.size(); s++) {
		if (next_event_[s] > tick || !alive_[s])
			continue;
		auto& cast = players_[s]->cast;
		if (!cast) {
			next_event_[s] = NO_INDEX;
			continue;
		}
		Cast& c = *cast;
		if (c.phase == ACT_WAITING) {
			if (c.nib_sent < c.nib_count && c.nibbles[c.nib_sent] <= tick && c.nibbles[c.nib_sent] < c.bite_tick) {
				c.nib_sent++;
				uint32_t next = c.nib_sent < c.nib_count ? std::min(c.nibbles[c.nib_sent], c.bite_tick) : c.bite_tick;
				next_event_[s] = std::max(next, tick + 1);
				fish_event(s, [](Buf& e) { e.push_back(fish::NIBBLE); });
			} else if (c.bite_tick <= tick) {
				c.phase = ACT_BITING;
				uint32_t w = c.window_ms;
				c.hook_until = tick + (w + rules::HOOK_GRACE_MS + 49) / 50;
				c.deadline = tick + (w + rules::BITE_TIMEOUT_EXTRA_MS + 49) / 50;
				next_event_[s] = c.deadline + 1;
				set_activity(s, ACT_BITING);
				fish_event(s, [&](Buf& e) { e.push_back(fish::BITE), put(e, (uint16_t)w); });
			} else {
				c.nib_sent = c.nib_count;
				next_event_[s] = c.bite_tick;
			}
		} else if (c.phase == ACT_BITING)
			escape(s, fish::ESC_SPAT);
		else
			escape(s, fish::ESC_TIMEOUT);
	}
	uint64_t k = tick / core().every_ticks;
	if (k != big_k_) {
		big_.seek(k, map_);
		big_k_ = k;
		world_dirty_ = true;
		size_t a = begin(bcast_, op::S_HOTSPOT);
		put(bcast_, tick), put(bcast_, (float)big_.x), put(bcast_, (float)big_.y), put(bcast_, (float)core().radius);
		end(bcast_, a);
		feed(fish::FEED_FRENZY, SIZE_MAX, 0, 0, 0, 0);
	}
	for (int z = 0; z < 2; z++) {
		ZoneFrenzy& zf = zone_frenzy_[z];
		if (zf.active) {
			if (tick >= zf.end) {
				zf.active = false;
				zf.next_start = tick + 3000 + rng_.below(2400);
				world_dirty_ = true;
			}
		} else if (tick >= zf.next_start) {
			double y = 300.0 + rng_.f64() * 9400.0;
			double x0 = z == 0 ? coast::coast_x(y) + 520.0 : 4520.0, x1 = z == 0 ? 4480.0 : 9700.0;
			double x = x0 + rng_.f64() * (x1 - x0);
			zf = { true, (float)x, (float)y, tick + g.world.zone_frenzy_ticks, zf.next_start };
			world_dirty_ = true;
			feed(fish::FEED_FRENZY, SIZE_MAX, 0, 0, 0, (uint8_t)(z + 1));
		}
	}
	if (tick % TICK_HZ == 0)
		for (float& s : stock_)
			if (s < 1.0f)
				s = std::min(s + (float)rules::STOCK_REGROW_PER_S, 1.0f);
	if (world_dirty_ || tick % g.world.density_every_ticks == 0) {
		world_dirty_ = false;
		uint8_t dens[DENSITY * DENSITY] = {};
		float cs = coast::WORLD / (float)DENSITY;
		for (size_t s = 0; s < alive_.size(); s++) {
			if (!alive_[s])
				continue;
			size_t cx = std::min((size_t)(xs_[s] / cs), DENSITY - 1), cy = std::min((size_t)(ys_[s] / cs), DENSITY - 1);
			uint8_t& d = dens[cy * DENSITY + cx];
			if (d < 255)
				d++;
		}
		size_t a = begin(bcast_, op::S_WORLD);
		put(bcast_, tick);
		struct Fr {
			uint8_t z;
			float x, y, r;
			uint32_t e;
		};
		std::vector<Fr> fr;
		fr.push_back({ 0,
		               (float)big_.x,
		               (float)big_.y,
		               (float)g.world.big_frenzy_radius,
		               ((uint32_t)big_k_ + 1) * g.world.big_frenzy_every_ticks });
		for (int z = 0; z < 2; z++)
			if (zone_frenzy_[z].active)
				fr.push_back({ (uint8_t)(z + 1),
				               zone_frenzy_[z].x,
				               zone_frenzy_[z].y,
				               (float)g.world.zone_frenzy_radius,
				               zone_frenzy_[z].end });
		bcast_.push_back((uint8_t)fr.size());
		for (auto& f : fr)
			bcast_.push_back(f.z), put(bcast_, f.x), put(bcast_, f.y), put(bcast_, f.r), put(bcast_, f.e);
		bcast_.insert(bcast_.end(), dens, dens + sizeof dens);
		end(bcast_, a);
		last_world_.assign(bcast_.begin() + (ptrdiff_t)a, bcast_.end());
	}
}

void World::encode_and_grid() {
	size_t n = alive_.size();
	keys_.resize(n);
	pool_.parallel_for(n, [&](size_t lo, size_t hi, int) {
		for (size_t i = lo; i < hi; i++) {
			if (!alive_[i]) {
				keys_[i] = UINT64_MAX;
				continue;
			}
			auto [cx, cy] = cell_xy(xs_[i], ys_[i]);
			keys_[i] = ((uint64_t)morton(cx, cy) << 32) | i;
		}
	});
	// One sort primitive with fixed work: a parallel LSD radix sort on the Morton half of each key, 4 passes of 8
	// bits. The keys come in slot order (key = morton << 32 | slot, dead slots all ones), and each pass is stable,
	// so the result is exactly the keys' full order. Each thread counts and scatters its own slice; the only
	// sequential step is the 256-by-threads prefix sum.
	radix_sort_morton(keys_, sort_seq_);
	size_t na = 0;
	for (size_t i = 0; i < alive_.size(); i++)
		na += alive_[i] ? 1 : 0; // owned + ghosts
	keys_.resize(na);
	size_t m = keys_.size();
	items_.resize(m), px_.resize(m), py_.resize(m), gid_.resize(m), fl_.resize(m);
	qx_.resize(m), qy_.resize(m), due_.resize(m), srec_.resize(m);
	pool_.parallel_for(m, [&](size_t lo, size_t hi, int) {
		for (size_t j = lo; j < hi; j++) {
			uint32_t q = (uint32_t)keys_[j];
			items_[j] = q, px_[j] = xs_[q], py_[j] = ys_[q], gid_[j] = ids_[q];
			srec_[j] = recs_[q];
			qx_[j] = quantize(xs_[q]), qy_[j] = quantize(ys_[q]), due_[j] = (tick + ids_[q]) % FAR_EVERY == 0;
			uint8_t f = 0;
			if (changed_[q])
				f |= FL_CHANGED;
			if (chat_idx_[q] != NO_INDEX)
				f |= FL_CHAT;
			if ((tick + ids_[q]) % FAR_EVERY == 0)
				f |= FL_DUE;
			fl_[j] = f;
		}
	});
	tree_.build((uint32_t)m, [&](uint32_t j) { return (uint32_t)(keys_[j] >> 32); }, px_.data(), py_.data());
	chatters_.clear(); // this tick's chatters: build_view reads chat from them, not from the phased scan
	for (size_t j = 0; j < m; j++)
		if (fl_[j] & FL_CHAT)
			chatters_.push_back(items_[j]);
	pool_.parallel_for(MCELLS + 1, [&](size_t lo, size_t hi, int) {
		size_t j = (size_t)(std::lower_bound(keys_.begin(), keys_.end(), (uint64_t)lo << 32) - keys_.begin());
		for (size_t c = lo; c < hi; c++) {
			while (j < m && (keys_[j] >> 32) < c)
				j++;
			start_[c] = (uint32_t)j;
		}
	});
}

// The FDB layer's blocks, after interactor-avbd-guest's block-coloured sweep.
// Before anyone moves, the players are sorted by cell and cut into K blocks of
// about equal size, each cut moved to a cell edge (a cell never spans two
// blocks). Blocks are coloured greedily in block order: a block takes the
// lowest colour that no earlier block within reach holds (reach in cells: how
// far one player's tick may write; blocks whose rows are farther apart cannot
// touch the same row). Colour by colour, every core runs blocks of that colour:
// each block moves its players, encodes them and commits its changed rows in
// its own FDB transaction. The answer depends on K and the reach, never on the
// core count. Tidepool's tick writes only the player's own row (reach 0), so
// blocks never conflict and all are colour 0; FDB checks that claim, because
// every key a block writes is also a read-conflict range (fdb_layer.hpp).
void World::colour_blocks() {
	size_t n = alive_.size();
	bkeys_.resize(n);
	pool_.parallel_for(n, [&](size_t lo, size_t hi, int) {
		for (size_t i = lo; i < hi; i++) {
			if (!alive_[i] || !players_[i]) { // ghosts are never written by us: they belong to another process
				bkeys_[i] = UINT64_MAX;
				continue;
			}
			auto [cx, cy] = cell_xy(xs_[i], ys_[i]);
			bkeys_[i] = ((uint64_t)morton(cx, cy) << 32) | i;
		}
	});
	std::sort(bkeys_.begin(), bkeys_.end());
	bkeys_.resize(online);
	size_t m = bkeys_.size();
	size_t k = std::max<size_t>(1, std::min<size_t>((size_t)blocks_, m));
	block_start_.clear();
	block_start_.push_back(0);
	for (size_t b = 1; b < k; b++) {
		size_t cut = m * b / k;
		while (cut < m && cut > 0 && (bkeys_[cut] >> 32) == (bkeys_[cut - 1] >> 32))
			cut++;
		if (cut > block_start_.back() && cut < m)
			block_start_.push_back(cut);
	}
	block_start_.push_back(m);
	blocks_used = (int)block_start_.size() - 1;
	// The braid's contacts: each player's block this tick against its home.
	// A block past the cut ones that still homes a player is written too (with
	// only the copies it keeps), so it is never cleared under a confirmed row.
	int total = blocks_used;
	for (size_t j = 0; j < m; j++) {
		size_t i = (uint32_t)bkeys_[j];
		if (home_[i] >= total)
			total = home_[i] + 1;
	}
	for (int b = 0; b < blocks_used; b++)
		for (size_t j = block_start_[(size_t)b]; j < block_start_[(size_t)b + 1]; j++)
			cur_[(uint32_t)bkeys_[j]] = b;
	while ((int)block_start_.size() <= total)
		block_start_.push_back(m);
	blocks_total_ = total;
	held_.resize((size_t)total);
	for (auto& h : held_)
		h.clear();
	std::vector<uint64_t> contact((size_t)total, 0);
	for (size_t j = 0; j < m; j++) {
		size_t i = (uint32_t)bkeys_[j];
		int h = home_[i], c = cur_[i];
		if (h < 0 || h == c)
			continue;
		crossings++;
		held_[(size_t)h].push_back((uint32_t)i);
		contact[(size_t)h] |= 1ull << c, contact[(size_t)c] |= 1ull << h;
	}
	block_colour_.assign((size_t)total, 0);
	// A block's cells' bounding box (blocks are Morton ranges, not row strips): two blocks may touch the same
	// row when their boxes are within the reach on both axes.
	struct Box {
		int64_t x0 = INT64_MAX, y0 = INT64_MAX, x1 = INT64_MIN, y1 = INT64_MIN;
	};
	std::vector<Box> box((size_t)total);
	if (reach_ > 0)
		for (size_t b = 0; b < (size_t)blocks_used; b++)
			for (size_t j = block_start_[b]; j < block_start_[b + 1]; j++) {
				auto [cx, cy] = unmorton((uint32_t)(bkeys_[j] >> 32));
				Box& x = box[b];
				x.x0 = std::min(x.x0, (int64_t)cx), x.x1 = std::max(x.x1, (int64_t)cx);
				x.y0 = std::min(x.y0, (int64_t)cy), x.y1 = std::max(x.y1, (int64_t)cy);
			}
	auto conflicts = [&](size_t a, size_t b) {
		if ((contact[a] >> b) & 1)
			return true; // a crossing joins them (the AVBD rule: no contact inside a colour)
		if (block_start_[a] == block_start_[a + 1] || block_start_[b] == block_start_[b + 1])
			return false;
		if (reach_ <= 0)
			return false; // each player writes only its own row; cells are never split
		const Box &p = box[a], &q = box[b];
		return p.x0 <= q.x1 + reach_ && q.x0 <= p.x1 + reach_ && p.y0 <= q.y1 + reach_ && q.y0 <= p.y1 + reach_;
	};
	colours = 1;
	for (size_t b = 0; b < (size_t)total; b++) {
		uint64_t taken = 0;
		for (size_t bb = 0; bb < b; bb++)
			if (conflicts(b, bb))
				taken |= 1ull << block_colour_[bb];
		int c = 0;
		while (c < 63 && ((taken >> c) & 1))
			c++;
		block_colour_[b] = c;
		colours = std::max(colours, c + 1);
	}
	block_ok_.assign((size_t)total, 0);
	if (txns_.size() < (size_t)total + 1)
		txns_.resize((size_t)total + 1);
	if (last_packed_.size() < (size_t)total)
		last_packed_.resize((size_t)total);
}

void World::run_block(size_t b) {
	struct Row {
		float x, y;
		uint8_t layer, state, boat, pad;
		uint32_t move_seq;
		uint64_t use_total, cents;
	};
	static_assert(sizeof(Row) == 32);
	BlockTxn& t = txns_[b];
	t.clear(); // the block's txn is reused every tick; stage only this tick's mutations, not the whole history
	std::string packed;
	packed.reserve((block_start_[b + 1] - block_start_[b] + held_[b].size()) * 40);
	for (size_t j = block_start_[b]; j < block_start_[b + 1]; j++) {
		size_t i = (uint32_t)bkeys_[j];
		auto [dx, dy] = dirs_[i];
		if (dx != 0.0f || dy != 0.0f)
			std::tie(xs_[i], ys_[i]) = step_terrain(map_, xs_[i], ys_[i], dx, dy, layers_[i]);
		auto& rec = recs_[i];
		std::memcpy(&rec[0], &ids_[i], 4);
		std::memcpy(&rec[4], &xs_[i], 4);
		std::memcpy(&rec[8], &ys_[i], 4);
		rec[12] = states_[i];
		changed_[i] = states_[i] != prev_states_[i];
		prev_states_[i] = states_[i];
		const Player& p = *players_[i];
		Row r{ xs_[i], ys_[i], layers_[i], states_[i], boat_lv_[i], 0, move_seq_[i], p.use_total, p.cents };
		// a row: id, the tick that wrote it (the newer copy wins), the state
		auto& out = pend_rec_[i];
		std::memcpy(&out[0], &ids_[i], 4);
		std::memcpy(&out[4], &tick, 4);
		std::memcpy(&out[8], &r, 32);
		packed.append((const char*)out.data(), 40);
		if (plant_dup_ &&
		    j == block_start_[b]) { // planted split brain: the block's first player twice at this tick, one byte apart
			std::array<uint8_t, 40> twin = out;
			twin[8] ^= 1;
			packed.append((const char*)twin.data(), 40);
		}
		if (row_new_[i]) {
			t.set_name(ids_[i], names_[i]);
			row_new_[i] = false;
		}
		// RZ.1: publish the entity as a stock-readable, Morton-keyed fabric row (fabric.hpp). Position maps game
		// units to micrometres (provisional 1 unit = 1 mm); the HLC advances with the tick; owner is this copy.
		// This is the authoritative set a halo/browser reads as EntityPackets. Because the Morton code is in the
		// key, a move to a new cell clears the prior key in the same commit, so no stale row survives the move.
		uint32_t cellMorton = (uint32_t)(bkeys_[j] >> 32);
		fabric::Packet entity;
		entity.gid = ids_[i];
		entity.position[0] = (int64_t)(xs_[i] * 1000.0);
		entity.position[1] = (int64_t)(ys_[i] * 1000.0);
		entity.classOwner = (1u << 24) | (uint32_t)proc_;
		entity.hlc = fabric::hlc::pack(fabric::hlc::Clock{ (uint64_t)tick, 0 });
		if (ent_morton_[i] >= 0 && (uint32_t)ent_morton_[i] != cellMorton) {
			t.clear_ent((uint32_t)ent_morton_[i], (uint32_t)proc_, ids_[i]);
		}
		t.set_ent(cellMorton, (uint32_t)proc_, ids_[i], fabric::encodeEntityValue(entity));
		ent_morton_[i] = (int64_t)cellMorton;
	}
	// The crossings this block homes: released when the destination comes
	// earlier in (colour, index) and committed, else kept until it has.
	for (uint32_t i : held_[b]) {
		size_t d = (size_t)cur_[i];
		bool earlier = block_colour_[d] < block_colour_[b]; // a contact never joins one colour
		if (early_release_ || (earlier && block_ok_[d])) {
			__atomic_add_fetch(&released, 1, __ATOMIC_RELAXED);
			continue;
		}
		__atomic_add_fetch(&kept, 1, __ATOMIC_RELAXED);
		packed.append((const char*)home_rec_[i].data(), 40);
	}
	// the block's rows as one value, and its cells as one conflict range
	if (audit_)
		last_packed_[b] = packed; // what this tick wrote, for the audit
	t.set_block((uint32_t)(proc_ * BLOCK_STRIDE + b),
	            std::move(packed)); // namespaced: another process never shares our block ids
	if (block_start_[b] < block_start_[b + 1])
		t.guard_cells(
		    proc_, (uint32_t)(bkeys_[block_start_[b]] >> 32), (uint32_t)(bkeys_[block_start_[b + 1] - 1] >> 32));
	if (plant_) {
		uint8_t one = 1;
		t.set_tick(&one, 1); // every block writes the same row: a colouring FDB must refuse
	}
	if (!t.empty())
		fdb_.start(t, colour_rv_);
}

// One tick's FDB step: the world transaction (the tick row, departed players)
// and the blocks, colour by colour. Every colour but the last commits before
// the next starts; the last colour's commits are left in flight, and
// commit_finish() waits for them. The layer builds the tick's views meanwhile,
// so the commit latency is hidden behind work; frames still go out only after
// the last commit.
Future<Void> World::commit_start() {
	fdb_.wait_left_ns = fdb_budget_ms_ > 0 ? (int64_t)fdb_budget_ms_ * 1000000 : -1; // RFD66606-6009 gate
	colour_blocks();
	BlockTxn& w = txns_[(size_t)blocks_total_];
	w.clear(); // reused every tick like the block txns: drop the prior tick's staged ops before staging this one's
	for (uint32_t id : gone_) {
		w.clear_name(id);
	}
	for (std::pair<uint32_t, uint32_t>& departed : ent_gone_) { // clear each at the Morton it last held, with its name
		w.clear_ent(departed.second, (uint32_t)proc_, departed.first);
	}
	ent_gone_.clear();
	w.clear_block_range((uint32_t)(proc_ * BLOCK_STRIDE + blocks_total_),
	                    (uint32_t)((proc_ + 1) * BLOCK_STRIDE)); // only our own stale blocks
	gone_.clear();
	uint8_t t[20];
	std::memcpy(t, &tick, 4);
	std::memcpy(t + 4, &big_.x, 8);
	std::memcpy(t + 12, &big_.y, 8);
	if (proc_ == 0)
		w.set_tick(t, sizeof t); // one writer for the shared tick row
	if (plant_)
		w.clear(); // the planted lane's shared row is the blocks' own
	if (!w.empty())
		fdb_.start(w, -1);
	in_flight_.clear();
	for (int c = 0; c < colours; c++) {
		std::vector<size_t> mine;
		for (size_t b = 0; b < (size_t)blocks_total_; b++)
			if (block_colour_[b] == c)
				mine.push_back(b);
		// the colour's snapshot: with --fdb-rv-chain, the newest version our own commits landed at (fresher than 2 s:
		// FDB keeps 5), so a colour after the first, and a tick after a committed one, skip the read-version round trip
		if (fdb_rv_chain_ && fdb_.committed_max >= 0 &&
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
		                .count() -
		            fdb_.committed_at_ns <
		        2'000'000'000LL)
			colour_rv_ = fdb_.committed_max;
		else
			colour_rv_ = co_await fdb_.read_version();
		pool_.parallel_for(mine.size(), [&](size_t lo, size_t hi, int) {
			for (size_t q = lo; q < hi; q++)
				run_block(mine[q]);
		});
		if (c + 1 < colours) {
			// Await this colour before the next reads its version, so a later colour sees the earlier's writes.
			for (size_t b : mine) {
				bool ok = txns_[b].empty() ? true : co_await fdb_.finish(txns_[b]);
				block_ok_[b] = ok;
				commit_ok_ &= ok;
			}
		} else
			in_flight_ = mine;
	}
	co_return;
}

Future<bool> World::commit_finish() {
	bool ok = commit_ok_;
	for (size_t b : in_flight_) {
		bool blockOk = txns_[b].empty() ? true : co_await fdb_.finish(txns_[b]);
		block_ok_[b] = blockOk;
		ok &= blockOk;
	}
	in_flight_.clear();
	// The dual step (per contact, after every block's outcome is known): a
	// player whose block committed is confirmed there, at this tick's row.
	for (int b = 0; b < blocks_used; b++) {
		if (!block_ok_[(size_t)b])
			continue;
		for (size_t j = block_start_[(size_t)b]; j < block_start_[(size_t)b + 1]; j++) {
			size_t i = (uint32_t)bkeys_[j];
			home_[i] = b;
			home_rec_[i] = pend_rec_[i];
		}
	}
	BlockTxn& w = txns_[(size_t)blocks_total_];
	if (!w.empty()) {
		bool worldOk = co_await fdb_.finish(w);
		ok &= worldOk;
	}
	commit_ok_ = true;
	fdb_.wait_left_ns = -1;
	co_return ok;
}

Future<Void> World::prepareStorage() {
	// A fresh world at tick 0: proc 0 clears the ("tidepool",) subspace before the first tick.
	if (proc_ == 0)
		co_await fdb_.reset();
	co_return;
}

// Fan-out: every view is its own, so each core builds a share (while the
// tick's last commits are in flight), then each core sends a share (after).
// Stable LSD radix sort of `k` by bits 32..63 (4 passes of 8 bits), `tmp` as the other buffer.
void World::radix_sort_morton(std::vector<uint64_t>& k, std::vector<uint64_t>& tmp) {
	const size_t n = k.size();
	tmp.resize(n);
	const size_t T = (size_t)std::max(1, pool_.threads());
	auto& cnt = radix_cnt_; // [T][256]
	cnt.assign(T * 256, 0);
	uint64_t *src = k.data(), *dst = tmp.data();
	for (int pass = 0; pass < 4; pass++) {
		const int sh = 32 + 8 * pass;
		std::fill(cnt.begin(), cnt.end(), 0);
		pool_.parallel_for(T, [&](size_t lo, size_t hi, int) { // slice t: [n * t / T, n * (t + 1) / T)
			for (size_t t = lo; t < hi; t++) {
				uint32_t* c = &cnt[t * 256];
				for (size_t i = n * t / T, e = n * (t + 1) / T; i < e; i++)
					c[(src[i] >> sh) & 255]++;
			}
		});
		uint32_t at = 0; // bucket-major, then slice: keeps the pass stable
		for (size_t d = 0; d < 256; d++)
			for (size_t t = 0; t < T; t++) {
				uint32_t c = cnt[t * 256 + d];
				cnt[t * 256 + d] = at;
				at += c;
			}
		pool_.parallel_for(T, [&](size_t lo, size_t hi, int) {
			for (size_t t = lo; t < hi; t++) {
				uint32_t* c = &cnt[t * 256];
				for (size_t i = n * t / T, e = n * (t + 1) / T; i < e; i++)
					dst[c[(src[i] >> sh) & 255]++] = src[i];
			}
		});
		std::swap(src, dst);
	}
	// 4 passes: the sorted keys are back in k
}

void World::build_due_tree() {
	dk_.clear(), dqx_.clear(), dqy_.clear(), dpx_.clear(), dpy_.clear();
	for (size_t j = 0; j < items_.size(); j++)
		if (due_[j])
			dk_.push_back((uint32_t)j), dqx_.push_back(qx_[j]), dqy_.push_back(qy_[j]), dpx_.push_back(px_[j]),
			    dpy_.push_back(py_[j]);
	dones_.assign(dk_.size(), 1);
	if (dzero_.size() < items_.size())
		dzero_.assign(items_.size(), 0); // here, on one thread: build_view only reads it
	dtree_.build(
	    (uint32_t)dk_.size(), [&](uint32_t j) { return (uint32_t)(keys_[dk_[j]] >> 32); }, dpx_.data(), dpy_.data());
}

void World::build_views() {
	live_.assign(items_.begin(), items_.end()); // the alive players in Morton order: neighbours read the same runs
	if (split_scan_)
		build_due_tree();
	if (history_vis_ == 3) {
		if (nenters_.size() < alive_.size())
			nenters_.resize(alive_.size()), nenters_id_.resize(alive_.size(), 0);
		if (born_.size() < alive_.size())
			born_.resize(alive_.size(), 0);
		nborn_.assign(tree_.nodes.size(),
		              0); // bottom-up over the pre-order: a leaf from its run, a node from its children
		for (size_t i = tree_.nodes.size(); i-- > 0;) {
			const auto& nd = tree_.nodes[i];
			uint32_t mx = 0;
			if (nd.leaf)
				for (uint32_t j = nd.offset; j < nd.offset + nd.span; j++)
					mx = std::max(mx, born_[items_[j]]);
			else
				mx = std::max(nborn_[i + 1], nborn_[tree_.nodes[i + 1].skip]);
			nborn_[i] = mx;
		}
		size_t w = 0; // the gone list keeps HIST ticks
		for (auto& g : vgone_)
			if (tick - g.tick < HIST)
				vgone_[w++] = g;
		vgone_.resize(w);
	}
	if (history_vis_) {
		snapshot();
		if (survey_.size() < alive_.size())
			survey_.resize(alive_.size());
		if (due1_.size() < items_.size())
			due1_.assign(items_.size(), 1);
	}
	pool_.parallel_for(live_.size(), [&](size_t lo, size_t hi, int th) {
		Scratch& sc = scratch_[(size_t)th];
		for (size_t k = lo; k < hi; k++) {
			if (!players_[live_[k]])
				continue; // a ghost is seen, never a viewer
			if (history_vis_ == 3)
				build_view_node(live_[k], sc);
			else if (history_vis_)
				build_view_history(live_[k], sc);
			else
				build_view(live_[k], sc);
		}
	});
}

// This tick's positions, by slot and in Morton order with the tree, for the next HIST ticks' surveys.
void World::snapshot() {
	Snap& h = hist_[tick % HIST];
	h.tick = tick;
	size_t n = alive_.size();
	h.x.assign(xs_.begin(), xs_.begin() + (long)n), h.y.assign(ys_.begin(), ys_.begin() + (long)n);
	h.id.resize(n);
	for (size_t i = 0; i < n; i++)
		h.id[i] = alive_[i] ? ids_[i] : 0;
	if (history_vis_ == 3)
		return; // node mode reads positions and ids by slot only
	h.items = items_, h.gid = gid_, h.px = px_, h.py = py_, h.tree = tree_;
}

// Whether player q (id) was visible at survey s: within 150 then (its position from the history), or on the band.
bool World::member(const Survey& s, uint32_t q, uint32_t id) const {
	if (s.tick == UINT32_MAX || tick - s.tick >= HIST)
		return false;
	const Snap& h = hist_[s.tick % HIST];
	if (h.tick != s.tick || q >= h.id.size() || h.id[q] != id)
		return false;
	float dx = h.x[q] - s.x, dy = h.y[q] - s.y;
	if (dx * dx + dy * dy <= AOI * AOI)
		return true;
	return std::binary_search(s.band.begin(), s.band.end(), std::make_pair(q, id));
}

// The fixed-point keep test of scan_run2 (decide1 in server/lean/GarrisonScan.lean), so that the leave pass and
// the survey agree on who is within 155.
static bool keep_q(uint32_t vx, uint32_t vy, uint32_t px, uint32_t py) {
	uint32_t dx = vx < px ? px - vx : vx - px, dy = vy < py ? py - vy : vy - py;
	if (dx > 9920u || dy > 9920u)
		return false;
	return dx * dx + dy * dy <= 98406400u;
}
static bool near_q(uint32_t vx, uint32_t vy, uint32_t px, uint32_t py) {
	uint32_t dx = vx < px ? px - vx : vx - px, dy = vy < py ? py - vy : vy - py;
	if (dx > 9920u || dy > 9920u)
		return false;
	return dx * dx + dy * dy <= 10252804u;
}

void World::send_views() {
	auto bchunks = Udp::chunk_broadcast(bcast_);
	pool_.parallel_for(live_.size(), [&](size_t lo, size_t hi, int th) {
		Scratch& sc = scratch_[(size_t)th];
		for (size_t k = lo; k < hi; k++) {
			size_t v = live_[k];
			if (!players_[v])
				continue; // ghosts have no session
			View& view = views_[v];
			sc.bytes += udp_.send_tick(sc.tx, players_[v]->sess, view.events, bchunks, view.out, view.unrel, tick);
			view.events.clear(), view.out.clear(), view.unrel.clear();
		}
		if (!(plant_unflushed_ && th == 1))
			udp_.flush(sc.tx); // planted defect (tools/lanes: unflushed)
	});
	// Invariant: a tick's datagrams all leave in that tick. A queue still holding any is counted, and every lane
	// requires 0 (a late TICK_END is a missed tick to the bots; spike 6003-001's flush by thread index did this).
	for (auto& sc : scratch_) {
		bytes += sc.bytes, sc.bytes = 0;
		for (auto& q : sc.tx.queues)
			unflushed += q.size();
	}
}

static void patch_count(Buf& out, size_t at, uint16_t n) {
	std::memcpy(&out[at + 7], &n, 2);
}

void World::build_view(size_t v, Scratch& sc) {
	size_t n = alive_.size();
	auto& stamp_ = sc.stamp;
	auto &sends_ = sc.sends, &enters_ = sc.enters, &chat_from_ = sc.chat_from;
	auto& bobs_ = sc.bobs;
	if (stamp_.size() < n)
		stamp_.resize(n, 0);
	sc.gen += 2;
	if (sc.gen < 2) {
		std::fill(stamp_.begin(), stamp_.end(), 0);
		sc.gen = 2;
	}
	uint64_t was = (uint64_t)sc.gen << 32, kept = (uint64_t)(sc.gen + 1) << 32;
	View& view = views_[v];
	for (auto [idx, id] : view.vis)
		stamp_[idx] = was | id;
	auto& sends_k = sc.sends_k;
	sends_.clear(), sends_k.clear(), enters_.clear(), chat_from_.clear(), view.vis_new.clear();
	float vx = xs_[v], vy = ys_[v];
	// The candidates: the runs of Morton-sorted players the radix tree's AABB query returns for the viewer's box
	// (morton_tree.hpp, the port of contract-spatial-oracle's pbvh query), filtered here by exact distance.
	// The outer ring is phased (tools/aoi step 3): a candidate beyond NEAR is taken only when due, before its
	// stamp is touched; a visible one not taken is carried (kept, not sent) below, as entering and leaving may
	// take up to FAR_EVERY ticks (docs/CORE.md). Chat comes from this tick's chatters, due or not.
	// Each run goes through scan_run (scan_run_gen.c, generated from server/lean/GarrisonScan.lean through
	// Trust-Lean): on fixed-point positions it keeps a player within 155 that is near or due and writes its index,
	// with bit 31 when near and bit 30 when within 150. Here only the kept players are touched.
	const uint32_t qvx = quantize(vx), qvy = quantize(vy);
	auto& words = sc.words;
	// scan_run2 (the same words, in two passes so the compiler vectorizes the first) stores a word for every
	// candidate: the runs are disjoint, so nw + (b - a) never passes items_.size()
	if (words.size() < items_.size())
		words.resize(items_.size());
	if (sc.scan_tmp.size() < items_.size())
		sc.scan_tmp.resize(items_.size());
	uint32_t nw = 0;
	if (!split_scan_) {
		tree_.query(vx - AOI_KEEP, vy - AOI_KEEP, vx + AOI_KEEP, vy + AOI_KEEP, [&](uint32_t a, uint32_t b) {
			nw = scan_run2(qvx, qvy, a, b, qx_.data(), qy_.data(), due_.data(), words.data(), nw, sc.scan_tmp.data());
		});
	} else {
		// everyone within 50 (no one due: scan_run2 keeps only the near), then the due quarter within 155 less those
		// within 50 (already kept); merged into Morton order, these are exactly one full scan's words
		// the box is 1 unit wider than 50: scan_run's near test is fixed point, 50 units and 2/64, so every player it
		// calls near is in it (and the due pass below can drop every near word)
		tree_.query(vx - NEAR - 1, vy - NEAR - 1, vx + NEAR + 1, vy + NEAR + 1, [&](uint32_t a, uint32_t b) {
			nw = scan_run2(qvx, qvy, a, b, qx_.data(), qy_.data(), dzero_.data(), words.data(), nw, sc.scan_tmp.data());
		});
		auto& w2 = sc.words2;
		if (w2.size() < dk_.size() + 1)
			w2.resize(dk_.size() + 1);
		if (sc.scan_tmp.size() < dk_.size())
			sc.scan_tmp.resize(dk_.size());
		uint32_t n2 = 0;
		// 1 unit wider than 155 too: the kernel keeps by fixed point, so a player at 155.005 is kept, and the box must
		// hold them whatever a tree leaf happens to span
		dtree_.query(
		    vx - AOI_KEEP - 1, vy - AOI_KEEP - 1, vx + AOI_KEEP + 1, vy + AOI_KEEP + 1, [&](uint32_t a, uint32_t b) {
			    n2 = scan_run2(
			        qvx, qvy, a, b, dqx_.data(), dqy_.data(), dones_.data(), w2.data(), n2, sc.scan_tmp.data());
		    });
		// due words carry indices into the due list: map them to Morton indices, drop the near (already kept)
		uint32_t m2 = 0;
		for (uint32_t i = 0; i < n2; i++) {
			uint32_t w = w2[i];
			if (w & 0x80000000u)
				continue;
			w2[m2++] = (w & 0xC0000000u) | dk_[w & 0x3fffffffu];
		}
		// merge the two Morton-ordered lists
		std::copy(words.begin(), words.begin() + nw, sc.scan_tmp.begin());
		uint32_t i = 0, j = 0, o = 0;
		while (i < nw || j < m2) {
			bool take1 = j >= m2 || (i < nw && (sc.scan_tmp[i] & 0x3fffffffu) < (w2[j] & 0x3fffffffu));
			words[o++] = take1 ? sc.scan_tmp[i++] : w2[j++];
		}
		nw = o;
	}
	for (uint32_t i = 0; i < nw; i++) {
		uint32_t w = words[i], k = w & 0x3fffffffu;
		bool enter = (w & 0x40000000u) != 0;
		uint32_t q = items_[k];
		if (q == v)
			continue;
		uint32_t id = gid_[k];
		if (plant_split_ && split_pair(ids_[v], id))
			continue; // planted split brain: this pair never sees each other
		bool seen = stamp_[q] == (was | id);
		if (!seen && !enter)
			continue; // 150 to 155 and not yet visible: not entered
		stamp_[q] = kept | id;
		view.vis_new.push_back({ q, id });
		if (!seen)
			enters_.push_back(q);
		sends_.push_back(q), sends_k.push_back(k); // near or due: sent
	}
	for (uint32_t q : chatters_) { // chat from every chatter within AOI, due or not
		if (q == v)
			continue;
		if (plant_split_ && split_pair(ids_[v], ids_[q]))
			continue;
		float ddx = xs_[q] - vx, ddy = ys_[q] - vy;
		if (ddx * ddx + ddy * ddy <= AOI * AOI)
			chat_from_.push_back(q);
	}
	if (chat_idx_[v] != NO_INDEX)
		chat_from_.push_back((uint32_t)v);
	Buf& out = view.out;
	for (uint32_t q : enters_) {
		size_t a = begin(out, op::S_INFO);
		put(out, ids_[q]), put_str(out, names_[q]);
		end(out, a);
	}
	Buf& st = view.unrel;
	for (size_t i = 0; i < sends_.size(); i += STATE_MAX_RECORDS) {
		size_t m = std::min(STATE_MAX_RECORDS, sends_.size() - i);
		size_t a = begin(st, op::S_STATE);
		put(st, tick), put(st, (uint16_t)m);
		// the same rows in the same order as one copy a record by player index, but as runs: players
		// consecutive in Morton order are consecutive in srec_, so each run is one memcpy
		size_t at = st.size();
		st.resize(at + m * STATE_RECORD);
		uint8_t* dst = st.data() + at;
		for (size_t j = i; j < i + m;) {
			size_t r = j + 1;
			while (r < i + m && sends_k[r] == sends_k[r - 1] + 1)
				r++;
			std::memcpy(dst, srec_[sends_k[j]].data(), (r - j) * STATE_RECORD);
			dst += (r - j) * STATE_RECORD;
			j = r;
		}
		end(st, a);
	}
	bobs_.clear();
	for (uint32_t q : sends_)
		if (bob_[q].first || bob_[q].second)
			bobs_.push_back({ ids_[q], bob_[q] });
	for (size_t i = 0; i < bobs_.size(); i += BOBBERS_MAX) {
		size_t m = std::min(BOBBERS_MAX, bobs_.size() - i);
		size_t a = begin(st, op::S_BOBBERS);
		put(st, tick), put(st, (uint16_t)m);
		for (size_t j = i; j < i + m; j++)
			put(st, bobs_[j].first), put(st, bobs_[j].second.first), put(st, bobs_[j].second.second);
		end(st, a);
	}
	size_t leaves_at = SIZE_MAX, nleave = 0;
	for (auto [idx, id] : view.vis) {
		if (stamp_[idx] == (kept | id))
			continue;
		if (alive_[idx] && ids_[idx] == id && (tick + id) % FAR_EVERY != 0) { // not due, so maybe not taken: carried
			view.vis_new.push_back({ idx, id });
			continue;
		}
		if (leaves_at == SIZE_MAX || nleave == LEAVE_UDP_IDS) {
			if (leaves_at != SIZE_MAX)
				patch_count(out, leaves_at, (uint16_t)nleave), end(out, leaves_at);
			leaves_at = begin(out, op::S_LEAVE);
			put(out, tick), put<uint16_t>(out, 0);
			nleave = 0;
		}
		put(out, id);
		nleave++;
	}
	if (leaves_at != SIZE_MAX)
		patch_count(out, leaves_at, (uint16_t)nleave), end(out, leaves_at);
	for (uint32_t q : chat_from_) {
		size_t a = begin(out, op::S_CHAT);
		put(out, ids_[q]), put_str(out, chats_[chat_idx_[q]]);
		end(out, a);
	}
	size_t a = begin(st, op::S_TICK_END);
	put(st, tick), put(st, move_seq_[v]), put(st, vx), put(st, vy), st.push_back(states_[v]), st.push_back(layers_[v]);
	end(st, a);
	std::swap(view.vis, view.vis_new);
}

void World::build_view_history(size_t v, Scratch& sc) {
	auto &sends_ = sc.sends, &enters_ = sc.enters, &chat_from_ = sc.chat_from;
	auto& sends_k = sc.sends_k;
	Survey& S = survey_[v];
	const uint32_t vid = ids_[v];
	const bool fresh = S.id != vid || S.tick == UINT32_MAX || tick - S.tick >= HIST;
	const bool survey = fresh || (tick + vid) % FAR_EVERY == 0;
	sends_.clear(), sends_k.clear(), enters_.clear(), chat_from_.clear(), sc.leaves.clear();
	float vx = xs_[v], vy = ys_[v];
	const uint32_t qvx = quantize(vx), qvy = quantize(vy);
	if (survey) {
		// the circle now: every player within 155 (scan_run2 with every player due), bit 30 within 150
		auto& words = sc.words;
		if (words.size() < items_.size())
			words.resize(items_.size());
		if (sc.scan_tmp.size() < items_.size())
			sc.scan_tmp.resize(items_.size());
		uint32_t nw = 0;
		tree_.query(vx - AOI_KEEP, vy - AOI_KEEP, vx + AOI_KEEP, vy + AOI_KEEP, [&](uint32_t a, uint32_t b) {
			nw = scan_run2(qvx, qvy, a, b, qx_.data(), qy_.data(), due1_.data(), words.data(), nw, sc.scan_tmp.data());
		});
		sc.band.clear();
		for (uint32_t i = 0; i < nw; i++) {
			uint32_t w = words[i], k = w & 0x3fffffffu;
			bool enter = (w & 0x40000000u) != 0;
			uint32_t q = items_[k];
			if (q == v)
				continue;
			uint32_t id = gid_[k];
			if (plant_split_ && split_pair(ids_[v], id))
				continue;
			bool was = !fresh && member(S, q, id);
			if (!enter && !was)
				continue; // 150 to 155 and not a member: not entered
			if (!was)
				enters_.push_back(q);
			if (!enter)
				sc.band.push_back({ q, id });
			sends_.push_back(q), sends_k.push_back(k);
		}
		// the leaves: members of the last survey (its circle over that tick's positions, and its band) that are
		// gone, respawned, or now beyond 155 (a member stays visible within 155)
		if (!fresh) {
			const Snap& h = hist_[S.tick % HIST];
			h.tree.query(S.x - AOI_KEEP, S.y - AOI_KEEP, S.x + AOI_KEEP, S.y + AOI_KEEP, [&](uint32_t a, uint32_t b) {
				for (uint32_t k = a; k < b; k++) {
					uint32_t q = h.items[k], id = h.gid[k];
					if (q == v)
						continue;
					if (plant_split_ && split_pair(ids_[v], id))
						continue;
					float dx = h.px[k] - S.x, dy = h.py[k] - S.y;
					bool m = dx * dx + dy * dy <= AOI * AOI ||
					         std::binary_search(S.band.begin(), S.band.end(), std::make_pair(q, id));
					if (!m)
						continue;
					bool still = q < alive_.size() && alive_[q] && ids_[q] == id &&
					             keep_q(qvx, qvy, quantize(xs_[q]), quantize(ys_[q]));
					if (!still)
						sc.leaves.push_back(id);
				}
			});
		}
		std::sort(sc.band.begin(), sc.band.end());
		S.tick = tick, S.id = vid, S.x = vx, S.y = vy;
		S.band.swap(sc.band);
	} else {
		// members of the last survey within 50 now
		tree_.query(vx - NEAR, vy - NEAR, vx + NEAR, vy + NEAR, [&](uint32_t a, uint32_t b) {
			for (uint32_t k = a; k < b; k++) {
				uint32_t q = items_[k];
				if (q == v)
					continue;
				if (!near_q(qvx, qvy, qx_[k], qy_[k]))
					continue;
				uint32_t id = gid_[k];
				if (plant_split_ && split_pair(ids_[v], id))
					continue;
				if (!member(S, q, id))
					continue;
				sends_.push_back(q), sends_k.push_back(k);
			}
		});
		// a run is in Morton order; the frames copy runs of consecutive indices
	}
	emit_view(v, sc);
}

// q (id) was within 150 of v (vid) at tick s: both present with those identities then (the history by slot).
bool World::was_within(uint32_t s, size_t v, uint32_t vid, uint32_t q, uint32_t id) const {
	if (tick - s >= HIST)
		return false;
	const Snap& h = hist_[s % HIST];
	if (h.tick != s || q >= h.id.size() || v >= h.id.size() || h.id[q] != id || h.id[v] != vid)
		return false;
	float dx = h.x[q] - h.x[v], dy = h.y[q] - h.y[v];
	return dx * dx + dy * dy <= AOI * AOI;
}

// Node visibility (round 4 level 3, tools/sim/node_vis.cpp): a viewer surveys every FAR_EVERY ticks by its id and on
// arrival, rows for everyone visible; between surveys, rows for those within 50. Membership is computed: within 150
// at the survey (history), the band list (150 to 155 then) or the near enters since. A survey walks the tree: a node
// whose AABB is inside 150 now, and was inside 150 at the survey (grown by 5 units a tick, the speed cap) with no
// one arrived since, is one row run; outside 155 now and 150 then, skipped; the rest is tested a player.
void World::build_view_node(size_t v, Scratch& sc) {
	auto &sends_ = sc.sends, &enters_ = sc.enters, &chat_from_ = sc.chat_from;
	auto& sends_k = sc.sends_k;
	sends_.clear(), sends_k.clear(), enters_.clear(), chat_from_.clear(), sc.leaves.clear();
	const uint32_t vid = ids_[v];
	Survey& Sv = survey_[v];
	auto& E = nenters_[v];
	if (nenters_id_[v] != vid)
		E.clear(), nenters_id_[v] = vid;
	const bool fresh =
	    Sv.id != vid || Sv.tick == UINT32_MAX || tick - Sv.tick >= HIST || hist_[Sv.tick % HIST].tick != Sv.tick;
	if (fresh)
		Sv.band.clear(), E.clear();
	const uint32_t s = Sv.tick;
	auto inl = [](const std::vector<std::pair<uint32_t, uint32_t>>& l, uint32_t q, uint32_t id) {
		return std::binary_search(l.begin(), l.end(), std::make_pair(q, id));
	};
	auto member = [&](uint32_t q, uint32_t id) {
		return !fresh && (was_within(s, v, vid, q, id) || inl(Sv.band, q, id) || inl(E, q, id));
	};
	const float vx = xs_[v], vy = ys_[v];
	const bool bulk_ok = !plant_split_; // the planted split brain is per pair: no runs
	auto dmax = [](const MortonTree::Node& n, float cx, float cy, float g) {
		float dx = std::max(std::fabs(n.x0 - g - cx), std::fabs(n.x1 + g - cx)),
		      dy = std::max(std::fabs(n.y0 - g - cy), std::fabs(n.y1 + g - cy));
		return dx * dx + dy * dy;
	};
	auto dmin = [](const MortonTree::Node& n, float cx, float cy, float g) {
		float dx = std::max({ n.x0 - g - cx, 0.0f, cx - n.x1 - g }),
		      dy = std::max({ n.y0 - g - cy, 0.0f, cy - n.y1 - g });
		return dx * dx + dy * dy;
	};
	const auto& nodes = tree_.nodes;
	if (fresh || (tick + vid) % FAR_EVERY == 0) {
		const float g =
		    fresh ? 0.0f : 5.0f * (float)(tick - s); // a player moved at most 5 units a tick since the survey
		const float ox = fresh ? 0.0f : hist_[s % HIST].x[v], oy = fresh ? 0.0f : hist_[s % HIST].y[v];
		auto& nb = sc.band;
		nb.clear();
		auto per_player = [&](uint32_t k) {
			uint32_t q = items_[k];
			if (q == v)
				return;
			uint32_t id = gid_[k];
			if (plant_split_ && split_pair(vid, id))
				return;
			float dx = px_[k] - vx, dy = py_[k] - vy, d2 = dx * dx + dy * dy;
			bool was = member(q, id), now = d2 <= AOI * AOI || (was && d2 <= AOI_KEEP * AOI_KEEP);
			if (now) {
				sends_k.push_back(k);
				if (!was)
					enters_.push_back(q);
				if (d2 > AOI * AOI)
					nb.push_back({ q, id });
			} else if (was)
				sc.leaves.push_back(id);
		};
		for (uint32_t i = 0; i < nodes.size();) {
			const auto& n = nodes[i];
			const bool old = !fresh && nborn_[i] < s + 1;
			if (bulk_ok && old && dmax(n, vx, vy, 0) <= AOI * AOI && dmax(n, ox, oy, g) <= AOI * AOI) {
				for (uint32_t k = n.offset; k < n.offset + n.span; k++)
					if (items_[k] != v)
						sends_k.push_back(k);
				i = n.skip;
				continue;
			}
			if (dmin(n, vx, vy, 0) > AOI_KEEP * AOI_KEEP && (fresh || dmin(n, ox, oy, g) > AOI * AOI)) {
				i = n.skip;
				continue;
			}
			if (n.leaf) {
				for (uint32_t k = n.offset; k < n.offset + n.span; k++)
					per_player(k);
				i = n.skip;
				continue;
			}
			i++;
		}
		// band and near-enter members not met above: beyond 155 now, they leave; the gone leave if they were members
		for (auto* l : { &Sv.band, &E })
			for (auto& e : *l) {
				uint32_t q = e.first;
				if (q >= alive_.size() || !alive_[q] || ids_[q] != e.second)
					continue; // gone: below
				float dx = xs_[q] - vx, dy = ys_[q] - vy;
				if (dx * dx + dy * dy > AOI_KEEP * AOI_KEEP &&
				    std::find(sc.leaves.begin(), sc.leaves.end(), e.second) == sc.leaves.end())
					sc.leaves.push_back(e.second);
			}
		if (!fresh)
			for (auto& gn : vgone_)
				if (gn.tick >= s &&
				    (was_within(s, v, vid, gn.slot, gn.id) || inl(Sv.band, gn.slot, gn.id) || inl(E, gn.slot, gn.id)))
					sc.leaves.push_back(gn.id);
		std::sort(nb.begin(), nb.end());
		Sv.tick = tick, Sv.id = vid, Sv.x = vx, Sv.y = vy;
		Sv.band.swap(nb);
		E.clear();
	} else {
		for (uint32_t i = 0; i < nodes.size();) {
			const auto& n = nodes[i];
			if (dmin(n, vx, vy, 0) > NEAR * NEAR) {
				i = n.skip;
				continue;
			}
			// every player within 50 now was within 50 + 10 a tick (under 150) at the survey: a member, if not arrived
			// since
			if (bulk_ok && nborn_[i] < s + 1 && dmax(n, vx, vy, 0) <= NEAR * NEAR) {
				for (uint32_t k = n.offset; k < n.offset + n.span; k++)
					if (items_[k] != v)
						sends_k.push_back(k);
				i = n.skip;
				continue;
			}
			if (n.leaf) {
				for (uint32_t k = n.offset; k < n.offset + n.span; k++) {
					uint32_t q = items_[k];
					if (q == v)
						continue;
					float dx = px_[k] - vx, dy = py_[k] - vy;
					if (dx * dx + dy * dy > NEAR * NEAR)
						continue;
					uint32_t id = gid_[k];
					if (plant_split_ && split_pair(vid, id))
						continue;
					if (!member(q, id)) {
						E.insert(std::lower_bound(E.begin(), E.end(), std::make_pair(q, id)), { q, id });
						enters_.push_back(q);
					}
					sends_k.push_back(k);
				}
				i = n.skip;
				continue;
			}
			i++;
		}
	}
	emit_view(v, sc);
}

// The frames of one view from sc's sends (Morton indices), enters and leaves: INFO, STATE row runs, bobbers,
// LEAVE, chat, TICK_END (history and node modes; build_view writes the same frames inline).
void World::emit_view(size_t v, Scratch& sc) {
	auto &sends_ = sc.sends, &enters_ = sc.enters, &chat_from_ = sc.chat_from;
	auto& sends_k = sc.sends_k;
	auto& bobs_ = sc.bobs;
	View& view = views_[v];
	float vx = xs_[v], vy = ys_[v];
	(void)vx, (void)vy, (void)enters_;
	std::sort(sends_k.begin(), sends_k.end());
	sends_.resize(sends_k.size());
	for (size_t i = 0; i < sends_k.size(); i++)
		sends_[i] = items_[sends_k[i]];
	for (uint32_t q : chatters_) { // chat from every chatter within AOI, due or not
		if (q == v)
			continue;
		if (plant_split_ && split_pair(ids_[v], ids_[q]))
			continue;
		float ddx = xs_[q] - vx, ddy = ys_[q] - vy;
		if (ddx * ddx + ddy * ddy <= AOI * AOI)
			chat_from_.push_back(q);
	}
	if (chat_idx_[v] != NO_INDEX)
		chat_from_.push_back((uint32_t)v);
	Buf& out = view.out;
	for (uint32_t q : enters_) {
		size_t a = begin(out, op::S_INFO);
		put(out, ids_[q]), put_str(out, names_[q]);
		end(out, a);
	}
	Buf& st = view.unrel;
	for (size_t i = 0; i < sends_.size(); i += STATE_MAX_RECORDS) {
		size_t m = std::min(STATE_MAX_RECORDS, sends_.size() - i);
		size_t a = begin(st, op::S_STATE);
		put(st, tick), put(st, (uint16_t)m);
		// the same rows in the same order as one copy a record by player index, but as runs: players
		// consecutive in Morton order are consecutive in srec_, so each run is one memcpy
		size_t at = st.size();
		st.resize(at + m * STATE_RECORD);
		uint8_t* dst = st.data() + at;
		for (size_t j = i; j < i + m;) {
			size_t r = j + 1;
			while (r < i + m && sends_k[r] == sends_k[r - 1] + 1)
				r++;
			std::memcpy(dst, srec_[sends_k[j]].data(), (r - j) * STATE_RECORD);
			dst += (r - j) * STATE_RECORD;
			j = r;
		}
		end(st, a);
	}
	bobs_.clear();
	for (uint32_t q : sends_)
		if (bob_[q].first || bob_[q].second)
			bobs_.push_back({ ids_[q], bob_[q] });
	for (size_t i = 0; i < bobs_.size(); i += BOBBERS_MAX) {
		size_t m = std::min(BOBBERS_MAX, bobs_.size() - i);
		size_t a = begin(st, op::S_BOBBERS);
		put(st, tick), put(st, (uint16_t)m);
		for (size_t j = i; j < i + m; j++)
			put(st, bobs_[j].first), put(st, bobs_[j].second.first), put(st, bobs_[j].second.second);
		end(st, a);
	}
	size_t leaves_at = SIZE_MAX, nleave = 0;
	for (uint32_t id : sc.leaves) {
		if (leaves_at == SIZE_MAX || nleave == LEAVE_UDP_IDS) {
			if (leaves_at != SIZE_MAX)
				patch_count(out, leaves_at, (uint16_t)nleave), end(out, leaves_at);
			leaves_at = begin(out, op::S_LEAVE);
			put(out, tick), put<uint16_t>(out, 0);
			nleave = 0;
		}
		put(out, id);
		nleave++;
	}
	if (leaves_at != SIZE_MAX)
		patch_count(out, leaves_at, (uint16_t)nleave), end(out, leaves_at);
	for (uint32_t q : chat_from_) {
		size_t a = begin(out, op::S_CHAT);
		put(out, ids_[q]), put_str(out, chats_[chat_idx_[q]]);
		end(out, a);
	}
	size_t a = begin(st, op::S_TICK_END);
	put(st, tick), put(st, move_seq_[v]), put(st, vx), put(st, vy), st.push_back(states_[v]), st.push_back(layers_[v]);
	end(st, a);
}

Future<Void> World::step() {
	if (plant_slow_) { // planted lane (CHANGELOG round 2): a per-player cost the probe must see
		uint64_t h = tick;
		for (size_t v : live_)
			for (uint32_t k = 0; k < plant_slow_; k++)
				h = (h ^ (v + k)) * 0x9E3779B97F4A7C15ull;
		plant_sink_ ^= h;
	}
	auto t0 = std::chrono::steady_clock::now();
	sweep_pending();
	co_await relay_read(); // RZ.2: peers' fabric entities become ghosts before the grid and views build this tick
	co_await commit_start(); // the blocks: move, encode, start their commits
	auto ts = std::chrono::steady_clock::now();
	simulate();
	encode_and_grid();
	build_views(); // while the last colour's commits are in flight
	sim_ms += ms_since(ts);
	auto tf = std::chrono::steady_clock::now();
	// Exactly as strict as FDB: a player sees committed state only. If any of
	// this tick's transactions failed, timed out or came back unknown, the tick
	// did not happen as far as players know: its frames are not sent, every
	// view goes back to the last tick that was shown, and its reliable events,
	// broadcasts and chat wait for the next tick, whose absolute rows supersede it.
	// RFD66606-6009 (--frames-wait 0): frames go out whatever the commit did,
	// and they no longer claim it landed; a block that missed its gate is
	// written whole by the next tick's commit, the next viable entry.
	bool committed = co_await commit_finish();
	bool shown = committed || send_on_failure_ || !frames_wait_;
	bool claims = shown && (frames_wait_ || send_on_failure_); // frames say every block committed
	fdb_ms += ms_since(tf);
	if (audit_ && tick % (uint32_t)audit_ == 0) {
		// The audit, on shown and held-back ticks alike: what FDB holds for each
		// block that committed must be what it wrote, and the world a reader of
		// FDB sees (the newest copy of each player) must hold every confirmed
		// player. The bots never read FDB, so this is the check that sees it.
		std::string got;
		std::unordered_map<uint32_t, std::array<uint8_t, 40>> newest; // the world as a reader of FDB sees it
		bool whole = true;
		for (int b = 0; b < blocks_total_; b++) {
			bool blockRead = co_await fdb_.read_block((uint32_t)b, got);
			if (!blockRead) {
				audit_unread++;
				whole = false;
				continue;
			}
			audited++;
			if ((claims || block_ok_[(size_t)b]) && got != last_packed_[(size_t)b])
				audit_mismatch++; // what frames or a commit claim must be in FDB
			for (size_t o = 0; o + 40 <= got.size(); o += 40) {
				uint32_t id, st, have;
				std::memcpy(&id, &got[o], 4), std::memcpy(&st, &got[o + 4], 4);
				auto it = newest.find(id);
				if (it != newest.end()) {
					std::memcpy(&have, &it->second[4], 4);
					// split brain: the same player at the same version, different in two blocks
					if (have == st && std::memcmp(it->second.data(), &got[o], 40) != 0)
						audit_split++;
					if (have >= st)
						continue;
				}
				std::memcpy(newest[id].data(), &got[o], 40);
			}
		}
		// Every confirmed player is in FDB, and FDB's newest copy is the confirmed one.
		for (size_t i = 0; whole && i < alive_.size(); i++) {
			if (!alive_[i] || home_[i] < 0)
				continue;
			auto it = newest.find(ids_[i]);
			uint32_t have, want;
			if (it == newest.end()) {
				audit_lost++;
				continue;
			}
			std::memcpy(&have, &it->second[4], 4), std::memcpy(&want, &home_rec_[i][4], 4);
			// newer is legal (a commit that timed out may still land); older is a lost write
			if (have < want || (have == want && it->second != home_rec_[i]))
				audit_stale++;
		}
	}
	if (world_from_fdb_ && shown) {
		// Step 10a: read the whole world back from FDB and check it against memory. With one process every alive
		// player's newest FDB row must match its slot (position, state); a mismatch is a bug in the read or decode.
		// This times the read a process would do to source the world from FDB instead of memory.
		auto tw = std::chrono::steady_clock::now();
		std::string w;
		bool worldRead = co_await fdb_.read_world(w);
		if (worldRead) {
			std::unordered_map<uint32_t, std::pair<uint32_t, const uint8_t*>> newest; // id -> (write-tick, 40-byte row)
			for (size_t o = 0; o + 40 <= w.size(); o += 40) {
				uint32_t id, wt;
				std::memcpy(&id, &w[o], 4), std::memcpy(&wt, &w[o + 4], 4);
				auto it = newest.find(id);
				if (it == newest.end() || wt >= it->second.first)
					newest[id] = { wt, (const uint8_t*)&w[o] };
			}
			std::unordered_map<uint32_t, size_t> slot;
			for (size_t i = 0; i < alive_.size(); i++)
				if (alive_[i])
					slot[ids_[i]] = i;
			for (auto& [id, r] : newest) {
				auto si = slot.find(id);
				if (si == slot.end())
					continue; // a departed player's last row may linger a tick
				const uint8_t* row = r.second + 8; // the 32-byte Row: x at +0, y at +4, state at +9
				float fx, fy;
				std::memcpy(&fx, row + 0, 4), std::memcpy(&fy, row + 4, 4);
				size_t i = si->second;
				if (fx != xs_[i] || fy != ys_[i] || row[9] != states_[i])
					world_miss++;
			}
		} else {
			world_miss++;
		}
		world_ms += ms_since(tw);
	}
	if (!shown) {
		skipped_ticks++;
		for (size_t v : live_) {
			View& view = views_[v];
			std::swap(view.vis, view.vis_new); // back to the views of the last tick shown
			view.out.clear(), view.unrel.clear();
		}
		udp_.tick_flush();
		tick++;
		co_return;
	}
	auto t2 = std::chrono::steady_clock::now();
	send_views();
	udp_.tick_flush();
	std::fill(chat_idx_.begin(), chat_idx_.end(), NO_INDEX);
	chats_.clear();
	bcast_.clear();
	tick++;
	fan_ms += ms_since(t2);
	(void)t0;
}
