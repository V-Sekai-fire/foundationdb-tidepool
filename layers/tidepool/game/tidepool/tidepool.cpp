#include "tidepool.hpp"
#include "../json/json.hpp"
#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>

static Game g_game;
const Game& game() {
	return g_game;
}

static std::optional<uint32_t> opt_u(const gj::Value& o, const char* k) {
	const gj::Value* v = o.get(k);
	if (!v || v->is_null())
		return std::nullopt;
	return v->u();
}

void load_game(const std::string& path) {
	std::ifstream f(path, std::ios::binary);
	if (!f)
		throw std::runtime_error(path + ": cannot open");
	std::stringstream ss;
	ss << f.rdbuf();
	gj::Value v = gj::parse(ss.str());
	Game g;
	auto& w = v["world"];
	g.world = { w["cast_range"].num(),           w["interact_radius"].num(),       w["big_frenzy_radius"].num(),
		        w["zone_frenzy_radius"].num(),   w["structure_bite_factor"].num(), w["big_frenzy_every_ticks"].u(),
		        w["zone_frenzy_ticks"].u(),      w["density_every_ticks"].u(),     w["chat_cooldown_ticks"].u(),
		        (size_t)w["chat_max_bytes"].u(), (size_t)w["name_max_bytes"].u() };
	for (auto& z : v["zones"].a)
		g.zones.push_back({ (uint8_t)z["id"].u(), (uint8_t)z["boat_level"].u(), z["dex_reward"].u64() });
	for (auto& r : v["rarities"].a)
		g.rarities.push_back({ r["boost_lo"].num(), r["boost_hi"].num() });
	for (auto& s : v["stats"].a)
		g.stats.push_back({ s["cap"].num() });
	for (auto& b : v["boats"].a)
		g.boats.push_back({ b["price"].u64(), (uint8_t)b["cooler"].u() });
	for (auto& b : v["boxes"].a)
		g.boxes.push_back({ (uint8_t)b["boat_level"].u(),
		                    b["base_price"].u64(),
		                    b["p_common"].num(),
		                    b["p_rare"].num(),
		                    b["p_epic"].num(),
		                    b["p_legendary"].num(),
		                    b["epic_pity"].u(),
		                    opt_u(b, "epic_soft"),
		                    opt_u(b, "legendary_pity"),
		                    opt_u(b, "legendary_soft"),
		                    opt_u(b, "max_bought") });
	for (auto& s : v["species"].a) {
		GSpecies sp{ (uint16_t)s["id"].u(), (uint8_t)s["zone"].u(), s["typical_lo"].num(),    s["typical_hi"].num(),
			         s["record_lb"].num(),  std::nullopt,           (uint8_t)s["rarity"].u(), (uint8_t)s["fight"].u(),
			         s["difficulty"].u(),   s["spawn_weight"].u() };
		const gj::Value* p = s.get("price");
		if (p && !p->is_null())
			sp.price = p->num();
		if (sp.id != g.species.size())
			throw std::runtime_error("species ids must be 0..n in order");
		g.species.push_back(sp);
	}
	for (auto& s : v["structures"].a)
		g.structures.push_back({ s["x"].num(), s["y"].num(), s["r"].num() });
	if (g.stats.size() != NUM_STATS)
		throw std::runtime_error("game_data: expected 6 stats");
	g_game = std::move(g);
}

namespace rules {

static double round_to(double v, int decimals) {
	double m = std::pow(10.0, decimals);
	return std::round(v * m) / m;
}

std::array<double, NUM_STATS> stat_effs(const std::array<double, NUM_STATS>& t) {
	std::array<double, NUM_STATS> e{};
	for (int i = 0; i < NUM_STATS; i++) {
		double cap = game().stats[i].cap;
		e[i] = cap * (1.0 - std::exp(-t[i] / cap));
	}
	return e;
}

double fight_difficulty(const GSpecies& s, double weight_lb) {
	double med = std::sqrt(s.typical_lo * s.typical_hi);
	double extra = 0.25 * std::max(std::log(weight_lb / med), 0.0) / std::log(s.record_lb / med);
	return std::min((double)s.difficulty / 100.0 + extra, 1.0);
}

FightParams fight_params(const GSpecies& s, double d, double rod, double reel, double line) {
	return { round_to(0.20 * (1.0 + rod), 6),
		     round_to(0.0025 * (1.0 + reel), 6),
		     round_to(0.0022 * (1.0 + 0.6 * d) * (1.0 - line), 6),
		     round_to(0.6 + 0.9 * d, 6),
		     round_to(1.3 - 0.7 * d, 6),
		     s.fight,
		     7200 };
}

uint32_t hook_window_ms(const GSpecies& s) {
	return (uint32_t)std::round(std::clamp(1500.0 - (double)s.difficulty * 10.0, 500.0, 1500.0));
}

double bite_delay_s(double u, double bite_eff, double stock, bool frenzy, bool structure) {
	double d = (3.0 + u * 12.0) * (1.0 - bite_eff) * (1.0 + (1.0 - stock) * 1.5);
	if (frenzy)
		d *= 0.5;
	if (structure)
		d *= game().world.structure_bite_factor;
	return std::max(d, 1.5);
}

bool on_structure(double x, double y) {
	double best = INFINITY;
	for (auto& s : game().structures)
		best = std::min(best, std::sqrt(std::pow(x - s.x, 2) + std::pow(y - s.y, 2)) - s.r);
	return best <= 0.0;
}

double species_weight(const GSpecies& s, double luck, bool frenzy) {
	return (double)s.spawn_weight * (1.0 + (luck + (frenzy ? FRENZY_LUCK : 0.0)) * (double)s.rarity);
}

std::pair<uint32_t, uint8_t> roll_weight(const GSpecies& s, double luck, double u, double a, double b) {
	double rec = 0.0005 * (1.0 + 2.0 * luck), tro = 0.0105 * (1.0 + luck);
	double w;
	uint8_t band;
	if (u < rec) {
		w = s.record_lb * (0.85 + 0.15 * a);
		band = BAND_RECORD;
	} else if (u < tro) {
		w = s.typical_hi + (s.record_lb - s.typical_hi) * 0.6 * a;
		band = BAND_TROPHY;
	} else {
		double mu = (std::log(s.typical_lo) + std::log(s.typical_hi)) / 2.0;
		double sg = std::log(s.typical_hi / s.typical_lo) / 2.5631;
		double g = std::sqrt(-2.0 * std::log(1.0 - a)) * std::cos(2.0 * M_PI * b);
		w = std::max(std::min(std::exp(mu + sg * g), s.typical_hi * 1.35), 0.2);
		band = BAND_NORMAL;
	}
	w = w < 10.0 ? round_to(w, 2) : round_to(w, 1);
	return { (uint32_t)std::round(w * 100.0), band };
}

uint64_t fish_value_cents(const GSpecies& s, uint32_t wh, double market_eff) {
	if (!s.price)
		return 0;
	return (uint64_t)std::round((double)wh / 100.0 * *s.price * (1.0 + market_eff) * 100.0);
}

uint64_t bounty_cents(const GSpecies& s, uint32_t wh) {
	return s.price ? 0 : (uint64_t)wh;
}

uint64_t box_price_cents(const GBox& b, uint32_t bought) {
	double x = 1.0 + 0.12 * (double)bought;
	return (uint64_t)std::round((double)b.base_price * 100.0 * x * std::sqrt(x));
}

std::array<double, 4> box_odds(const GBox& b, uint32_t se, uint32_t sl) {
	double e = b.p_epic, l = b.p_legendary;
	if (b.epic_soft && se >= *b.epic_soft)
		e += (double)(se - *b.epic_soft + 1) * std::max(0.34 - b.p_epic, 0.0) /
		     (double)std::max<int64_t>((int64_t)b.epic_pity - (int64_t)*b.epic_soft, 1);
	if (b.p_legendary > 0.0 && b.legendary_soft && b.legendary_pity && sl >= *b.legendary_soft)
		l += (double)(sl - *b.legendary_soft + 1) * std::max(0.34 - b.p_legendary, 0.0) /
		     (double)std::max<int64_t>((int64_t)*b.legendary_pity - (int64_t)*b.legendary_soft, 1);
	l = std::min(l, 1.0);
	e = std::min(e, 1.0 - l);
	double r = std::min(b.p_rare, 1.0 - l - e);
	double c = std::max(1.0 - l - e - r, 0.0);
	return { c, r, e, l };
}

uint8_t tier_from_u(const std::array<double, 4>& o, double u) {
	if (u < o[3])
		return 3;
	if (u < o[3] + o[2])
		return 2;
	if (u < o[3] + o[2] + o[1])
		return 1;
	return 0;
}

double boost_amount(uint8_t rarity, double u) {
	auto& r = game().rarities[rarity];
	return round_to(r.boost_lo + u * (r.boost_hi - r.boost_lo), 3);
}

bool looks_inhuman(size_t toggles, uint32_t ticks) {
	return (double)toggles / std::max((double)ticks / 60.0, 1.0) > 15.0;
}

int fight_time_ok(uint32_t sim_ticks, double elapsed_s) {
	double sim_s = (double)sim_ticks / 60.0;
	if (sim_s > elapsed_s + 1.5)
		return 4; // ESC_TOO_FAST
	if (elapsed_s > sim_s * 1.15 + 3.0)
		return 5; // ESC_TOO_SLOW
	return -1;
}
} // namespace rules

namespace {
struct FightSim {
	double s;
	rules::FightParams p;
	double bar, bv = 0, fish = 0.5, tgt = 0.5, spd = 0, timer = 0, prog = 0.3;
	uint32_t t = 0;
	double top;
	FightSim(uint32_t seed, const rules::FightParams& pp)
	  : s((double)seed), p(pp), bar(0.5 - pp.h / 2.0), top(1.0 - pp.h) {}
	double rnd() {
		s = std::fmod(s * 1664525.0 + 1013904223.0, 4294967296.0);
		return s / 4294967296.0;
	}
	void retarget() {
		double u1 = rnd(), u2 = rnd(), rs = p.rs, sc = p.sc;
		switch (p.style) {
		case 0:
			tgt = 0.2 + u1 * 0.6;
			timer = std::floor((90.0 + u2 * 60.0) * rs);
			spd = 0.015 * sc;
			break;
		case 1:
			tgt = fish + (u1 - 0.5) * 0.5;
			if (tgt < 0.05)
				tgt = 0.05;
			if (tgt > 0.95)
				tgt = 0.95;
			timer = std::floor((14.0 + u2 * 22.0) * rs);
			spd = 0.09 * sc;
			break;
		case 2:
			tgt = u1 * u1 * 0.7;
			timer = std::floor((40.0 + u2 * 50.0) * rs);
			spd = 0.035 * sc;
			break;
		case 3:
			tgt = fish < 0.5 ? 0.75 + u1 * 0.2 : 0.05 + u1 * 0.2;
			timer = std::floor((80.0 + u2 * 90.0) * rs);
			spd = 0.012 * sc;
			break;
		default: {
			double u3 = rnd();
			if (u1 < 0.3) {
				tgt = 0.85 + u2 * 0.13;
				timer = std::floor((25.0 + u3 * 20.0) * rs);
				spd = 0.12 * sc;
			} else {
				tgt = 0.15 + u2 * 0.35;
				timer = std::floor((50.0 + u3 * 60.0) * rs);
				spd = 0.02 * sc;
			}
		}
		}
	}
	int step(bool pressed) { // 0 continue, 1 landed, 2 escaped
		bv += pressed ? 0.0011 : -0.0011;
		bv *= 0.93;
		bar += bv;
		if (bar < 0.0)
			bar = 0.0, bv = 0.0;
		if (bar > top)
			bar = top, bv = 0.0;
		timer -= 1.0;
		if (timer <= 0.0)
			retarget();
		fish += (tgt - fish) * spd;
		bool inside = fish >= bar && fish <= bar + p.h;
		if (inside)
			prog += p.fill;
		else if (t >= 60)
			prog -= p.drain;
		t++;
		if (prog >= 1.0)
			return 1;
		if (prog <= 0.0)
			return 2;
		if (t >= p.max_ticks)
			return 2;
		return 0;
	}
};
} // namespace

std::pair<bool, uint32_t> fight_replay(uint32_t seed,
                                       const rules::FightParams& p,
                                       const std::vector<uint16_t>& toggles) {
	FightSim sim(seed, p);
	bool pressed = false;
	size_t ti = 0;
	for (uint32_t t = 0; t < p.max_ticks; t++) {
		while (ti < toggles.size() && toggles[ti] <= t)
			pressed = !pressed, ti++;
		int r = sim.step(pressed);
		if (r)
			return { r == 1, t + 1 };
	}
	return { false, p.max_ticks };
}

namespace coast {
constexpr double SHORE_WIDTH = 500.0, OFFSHORE_X = 4500.0, TOWN_SPACING = 1000.0, TOWN_FIRST_Y = 500.0;
constexpr double PIER_SPACING = 500.0, PIER_FIRST_Y = 250.0, CELL = 25.0, PIER_CELLS = 8.0, BUILDING_INLAND = 60.0;
constexpr double DOCK_DY = 40.0, DOCK_CELLS = 3.0;
constexpr size_t TOWN_COUNT = 10;
constexpr double TAU = M_PI * 2.0;

double coast_x(double y) {
	return 1000.0 + 120.0 * std::sin(TAU * y / 2500.0) + 60.0 * std::sin(TAU * y / 900.0);
}
static double town_y(size_t i) {
	return TOWN_FIRST_Y + TOWN_SPACING * (double)i;
}
static size_t nearest_town(double y) {
	double i = std::round((y - TOWN_FIRST_Y) / TOWN_SPACING);
	return (size_t)std::clamp(i, 0.0, (double)(TOWN_COUNT - 1));
}
struct Rect {
	double x0, x1, y0, y1;
};
static Rect coast_strip(double y, double cells) {
	double y0 = std::floor(y / CELL) * CELL;
	double x0 = std::floor(coast_x(y0 + CELL / 2.0) / CELL) * CELL;
	return { x0, x0 + cells * CELL, y0, y0 + CELL };
}
static bool on_dock(double x, double y) {
	Rect r = coast_strip(town_y(nearest_town(y - DOCK_DY)) + DOCK_DY, DOCK_CELLS);
	return x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1;
}
static size_t pier_count() {
	return (size_t)std::floor(((double)WORLD - PIER_FIRST_Y) / PIER_SPACING) + 1;
}
static bool on_pier(double x, double y) {
	double k = std::round((y - PIER_FIRST_Y) / PIER_SPACING);
	if (k < 0.0 || (size_t)k >= pier_count())
		return false;
	Rect r = coast_strip(PIER_FIRST_Y + PIER_SPACING * k, PIER_CELLS);
	return x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1;
}
bool in_bounds(double x, double y) {
	return x >= 0.0 && y >= 0.0 && x <= (double)WORLD && y <= (double)WORLD;
}
static bool is_land(double x, double y) {
	return x < coast_x(y);
}
uint8_t zone_at(double x, double y) {
	if (x < coast_x(y) + SHORE_WIDTH)
		return ZONE_SHORE;
	if (x < OFFSHORE_X)
		return ZONE_NEARSHORE;
	return ZONE_OFFSHORE;
}
bool is_open_water(double x, double y) {
	return !is_land(x, y) && !on_pier(x, y) && !on_dock(x, y);
}
bool near_building(double x, double y, double radius) {
	size_t i = nearest_town(y);
	double ty = town_y(i), bx = coast_x(ty) - BUILDING_INLAND, by = ty;
	double dx = x - bx, dy = y - by;
	return dx * dx + dy * dy <= radius * radius;
}
} // namespace coast
