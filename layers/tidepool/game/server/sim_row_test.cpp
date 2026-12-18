// RZ.3 gate: prove the Player sim-row codec (sim_row.hpp) round-trips every
// field bit-identically, so a copy that reconstructs a player from the handoff
// row steps it exactly as its home copy would. Round-trips a fully populated
// player and a bare one, then runs three planted controls that must fire in the
// same run (a truncated row is rejected, a wrong version is rejected, and a
// corrupted field is caught by the field comparison rather than slipping past).
// No cluster needed. Usage: sim_row_test
#include "sim_row.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <tuple>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* label) {
	if (!condition) {
		std::printf("  FAIL: %s\n", label);
		++failures;
	}
}

bool fightParamsEqual(const rules::FightParams& a, const rules::FightParams& b) {
	return a.h == b.h && a.fill == b.fill && a.drain == b.drain && a.sc == b.sc && a.rs == b.rs && a.style == b.style &&
	       a.max_ticks == b.max_ticks;
}

bool castEqual(const Cast& a, const Cast& b) {
	if (a.params.has_value() != b.params.has_value()) {
		return false;
	}
	if (a.params.has_value() && !fightParamsEqual(a.params.value(), b.params.value())) {
		return false;
	}
	return a.bx == b.bx && a.by == b.by && a.zone == b.zone && a.species == b.species && a.wh == b.wh &&
	       a.band == b.band && a.difficulty == b.difficulty && a.frenzy == b.frenzy && a.stock_cell == b.stock_cell &&
	       a.window_ms == b.window_ms && a.phase == b.phase && a.nibbles[0] == b.nibbles[0] &&
	       a.nibbles[1] == b.nibbles[1] && a.nib_count == b.nib_count && a.nib_sent == b.nib_sent &&
	       a.bite_tick == b.bite_tick && a.hook_until == b.hook_until && a.deadline == b.deadline && a.seed == b.seed &&
	       a.fight_start == b.fight_start;
}

bool playersEqual(const Player& a, const Player& b) {
	if (a.cast.has_value() != b.cast.has_value()) {
		return false;
	}
	if (a.cast.has_value() && !castEqual(a.cast.value(), b.cast.value())) {
		return false;
	}
	for (int i = 0; i < 3; ++i) {
		if (a.boxes_bought[i] != b.boxes_bought[i] || a.since_epic[i] != b.since_epic[i] ||
		    a.since_leg[i] != b.since_leg[i]) {
			return false;
		}
	}
	return a.cents == b.cents && a.use_total == b.use_total && a.boat_level == b.boat_level && a.stats == b.stats &&
	       a.eff == b.eff && a.has_box == b.has_box && a.box_tier == b.box_tier && a.box_cards == b.box_cards &&
	       a.cooler == b.cooler && a.dex_mask == b.dex_mask && a.best_wh == b.best_wh && a.dir == b.dir &&
	       a.chat_ready == b.chat_ready && a.last_use == b.last_use;
}

// A player with a distinct, non-default value in every field, a live cast with fight params, and two cooler
// entries and three records -- so the round-trip exercises every scalar, array, vector and optional branch.
Player fullPlayer() {
	Player player;
	player.sess = nullptr;
	player.cents = 123456789012ULL;
	player.use_total = 98765ULL;
	player.boat_level = 3;
	player.stats = { 1.5, 2.25, 3.125, 4.0625, 5.5, 6.75 };
	player.eff = { 0.1, 0.2, 0.3, 0.4, 0.5, 0.6 };
	player.boxes_bought[0] = 7, player.boxes_bought[1] = 8, player.boxes_bought[2] = 9;
	player.since_epic[0] = 10, player.since_epic[1] = 11, player.since_epic[2] = 12;
	player.since_leg[0] = 13, player.since_leg[1] = 14, player.since_leg[2] = 15;
	player.has_box = true;
	player.box_tier = 2;
	player.box_cards[0] = std::make_tuple<uint8_t, uint8_t, double>(1, 2, 0.5);
	player.box_cards[1] = std::make_tuple<uint8_t, uint8_t, double>(3, 4, 1.5);
	player.box_cards[2] = std::make_tuple<uint8_t, uint8_t, double>(5, 6, 2.5);
	player.cooler.emplace_back(static_cast<uint16_t>(100), static_cast<uint32_t>(2000), static_cast<uint64_t>(300000));
	player.cooler.emplace_back(static_cast<uint16_t>(101), static_cast<uint32_t>(2001), static_cast<uint64_t>(300001));
	player.dex_mask = 0xABCDEF01;
	player.best_wh = { 11, 22, 33 };
	player.dir = { 1.25f, -2.5f };
	player.chat_ready = 4242;
	player.last_use = 777;
	Cast cast;
	cast.bx = 10.5f, cast.by = -20.25f;
	cast.zone = 1;
	cast.species = 42;
	cast.wh = 99999;
	cast.band = 2;
	cast.difficulty = 3.75;
	cast.frenzy = true;
	cast.stock_cell = 12345;
	cast.window_ms = 500;
	cast.phase = 1;
	cast.nibbles[0] = 11, cast.nibbles[1] = 22;
	cast.nib_count = 3, cast.nib_sent = 1;
	cast.bite_tick = 1000, cast.hook_until = 2000, cast.deadline = 3000, cast.seed = 0xDEADBEEF;
	rules::FightParams params;
	params.h = 1.1, params.fill = 2.2, params.drain = 3.3, params.sc = 4.4, params.rs = 5.5;
	params.style = 2;
	params.max_ticks = 600;
	cast.params = params;
	cast.fight_start = 1234;
	player.cast = cast;
	return player;
}

} // namespace

int main() {
	Player original = fullPlayer();
	std::string encoded = sim_row::encodePlayer(original);

	Player restored;
	restored.sess = nullptr;
	bool decoded = sim_row::decodePlayer(reinterpret_cast<const uint8_t*>(encoded.data()), encoded.size(), restored);
	check(decoded, "full player decodes");
	check(playersEqual(original, restored), "full player round-trips bit-identically");

	// A bare player (defaults: no cast, no last_use, empty cooler and best_wh) exercises the absent-optional and
	// zero-count branches.
	Player bare;
	bare.sess = nullptr;
	std::string bareEncoded = sim_row::encodePlayer(bare);
	Player bareRestored;
	bareRestored.sess = nullptr;
	bool bareDecoded =
	    sim_row::decodePlayer(reinterpret_cast<const uint8_t*>(bareEncoded.data()), bareEncoded.size(), bareRestored);
	check(bareDecoded, "bare player decodes");
	check(playersEqual(bare, bareRestored), "bare player round-trips");

	// Control 1: a truncated row must be rejected, not half-decoded.
	Player truncatedOut;
	truncatedOut.sess = nullptr;
	bool truncatedDecoded =
	    sim_row::decodePlayer(reinterpret_cast<const uint8_t*>(encoded.data()), encoded.size() - 1, truncatedOut);
	check(!truncatedDecoded, "CONTROL truncated row is rejected");

	// Control 2: a row stamped with another version must be rejected.
	std::string wrongVersion = encoded;
	wrongVersion[0] = static_cast<char>(sim_row::VERSION + 1);
	Player versionOut;
	versionOut.sess = nullptr;
	bool versionDecoded =
	    sim_row::decodePlayer(reinterpret_cast<const uint8_t*>(wrongVersion.data()), wrongVersion.size(), versionOut);
	check(!versionDecoded, "CONTROL wrong version is rejected");

	// Control 3: corrupt a byte inside the cents field (offset 1, just past the version byte). The row still
	// decodes structurally, but the field comparison must catch the difference -- proving it is not blind.
	std::string corrupted = encoded;
	corrupted[1] = static_cast<char>(static_cast<uint8_t>(corrupted[1]) ^ 0xFF);
	Player corruptedOut;
	corruptedOut.sess = nullptr;
	bool corruptedDecoded =
	    sim_row::decodePlayer(reinterpret_cast<const uint8_t*>(corrupted.data()), corrupted.size(), corruptedOut);
	check(corruptedDecoded && !playersEqual(original, corruptedOut),
	      "CONTROL a corrupted field is caught by the comparison");

	if (failures == 0) {
		std::printf("SIM_ROW_RZ3_PASS\n");
		return 0;
	}
	std::printf("SIM_ROW_RZ3_FAIL (%d)\n", failures);
	return 1;
}
