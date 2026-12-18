// Tidepool's game (the challenge's reference fishing MMO): data/game_data.json,
// the formulas (rules.rs), the 60 Hz fight sim (sim.rs) and the coastline
// (terrain.rs). A port of Tidepool's crates/common; the browser client in web/
// runs the same fight sim in sim.js.
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

constexpr int NUM_STATS = 6;
constexpr int STAT_REEL = 0, STAT_LINE = 1, STAT_ROD = 2, STAT_MARKET = 3, STAT_LUCK = 4, STAT_BITE = 5;

struct GWorld {
	double cast_range, interact_radius, big_frenzy_radius, zone_frenzy_radius, structure_bite_factor;
	uint32_t big_frenzy_every_ticks, zone_frenzy_ticks, density_every_ticks, chat_cooldown_ticks;
	size_t chat_max_bytes, name_max_bytes;
};
struct GZone {
	uint8_t id, boat_level;
	uint64_t dex_reward;
};
struct GRarity {
	double boost_lo, boost_hi;
};
struct GStat {
	double cap;
};
struct GBoat {
	uint64_t price;
	uint8_t cooler;
};
struct GBox {
	uint8_t boat_level;
	uint64_t base_price;
	double p_common, p_rare, p_epic, p_legendary;
	uint32_t epic_pity;
	std::optional<uint32_t> epic_soft, legendary_pity, legendary_soft, max_bought;
};
struct GSpecies {
	uint16_t id;
	uint8_t zone;
	double typical_lo, typical_hi, record_lb;
	std::optional<double> price;
	uint8_t rarity, fight;
	uint32_t difficulty, spawn_weight;
};
struct GStructure {
	double x, y, r;
};
struct Game {
	GWorld world;
	std::vector<GZone> zones;
	std::vector<GRarity> rarities;
	std::vector<GStat> stats;
	std::vector<GBoat> boats;
	std::vector<GBox> boxes;
	std::vector<GSpecies> species;
	std::vector<GStructure> structures;
};

const Game& game();
void load_game(const std::string& path);

// rules.rs
namespace rules {
constexpr uint32_t HOOK_GRACE_MS = 250, BITE_TIMEOUT_EXTRA_MS = 400, FIGHT_TIMEOUT_S = 180;
constexpr double STOCK_MIN = 0.2, STOCK_PER_CATCH = 0.05, STOCK_REGROW_PER_S = 0.004, FRENZY_LUCK = 0.75;
constexpr uint8_t BAND_NORMAL = 0, BAND_TROPHY = 1, BAND_RECORD = 2;

struct FightParams {
	double h, fill, drain, sc, rs;
	uint8_t style;
	uint16_t max_ticks;
};

std::array<double, NUM_STATS> stat_effs(const std::array<double, NUM_STATS>& totals);
double fight_difficulty(const GSpecies& s, double weight_lb);
FightParams fight_params(const GSpecies& s, double difficulty, double rod, double reel, double line);
uint32_t hook_window_ms(const GSpecies& s);
double bite_delay_s(double u, double bite_eff, double stock, bool frenzy, bool structure);
bool on_structure(double x, double y);
double species_weight(const GSpecies& s, double luck, bool frenzy);
std::pair<uint32_t, uint8_t> roll_weight(const GSpecies& s, double luck, double u, double a, double b);
uint64_t fish_value_cents(const GSpecies& s, uint32_t weight_h, double market_eff);
uint64_t bounty_cents(const GSpecies& s, uint32_t weight_h);
uint64_t box_price_cents(const GBox& b, uint32_t bought);
std::array<double, 4> box_odds(const GBox& b, uint32_t since_epic, uint32_t since_legendary);
uint8_t tier_from_u(const std::array<double, 4>& odds, double u);
double boost_amount(uint8_t rarity, double u);
bool looks_inhuman(size_t toggles, uint32_t ticks);
int fight_time_ok(uint32_t sim_ticks, double elapsed_s); // -1 ok, else an ESC_ reason
} // namespace rules

// sim.rs: returns (landed, ticks)
std::pair<bool, uint32_t> fight_replay(uint32_t seed,
                                       const rules::FightParams& p,
                                       const std::vector<uint16_t>& toggles);

// terrain.rs: Tidepool's coastline, towns, piers and docks
namespace coast {
constexpr uint8_t ZONE_SHORE = 0, ZONE_NEARSHORE = 1, ZONE_OFFSHORE = 2;
constexpr uint8_t VESSEL_FOOT = 0, VESSEL_BAY = 1, VESSEL_OFFSHORE = 2, VESSEL_SKIFF = 3;
constexpr uint8_t LAYER_FOOT = 0, LAYER_SKIFF = 1, LAYER_BAY = 2, LAYER_OFFSHORE = 3;
constexpr float WORLD = 10000.0f;
double coast_x(double y);
bool in_bounds(double x, double y);
uint8_t zone_at(double x, double y);
bool is_open_water(double x, double y);
bool near_building(double x, double y, double radius);
inline uint8_t boat_layer(uint8_t level) {
	return LAYER_SKIFF + level;
}
inline uint8_t vessel_of_layer(uint8_t layer) {
	switch (layer) {
	case LAYER_SKIFF:
		return VESSEL_SKIFF;
	case LAYER_BAY:
		return VESSEL_BAY;
	case LAYER_OFFSHORE:
		return VESSEL_OFFSHORE;
	default:
		return VESSEL_FOOT;
	}
}
} // namespace coast
