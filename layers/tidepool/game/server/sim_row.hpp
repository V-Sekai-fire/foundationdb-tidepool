// The tidepool-private sim-state row (RZ.3): the whole Player minus its Session,
// packed for the ("tidepool","sim",owner,gid) handoff row so a copy can step a
// player whose session is on another copy. Unlike the fabric ent row this is not
// a shared contract -- it round-trips only between tidepool copies -- so it is a
// compact length-prefixed packing in the fabric.hpp little-endian style, not the
// 100-byte EntityPacket. Floats are stored by their exact IEEE-754 bits, so the
// round-trip is bit-identical and a re-stepped player is indistinguishable from
// one that never moved copies.
#pragma once

#include "world.hpp"

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <tuple>

namespace sim_row {

// Bump when the field layout changes; a row written by another version is rejected rather than misread.
constexpr uint8_t VERSION = 1;

// ---- append writers (little-endian), fabric.hpp's byte order ----

inline void putUnsigned8(std::string& out, uint8_t value) {
	out.push_back(static_cast<char>(value));
}
inline void putUnsigned16(std::string& out, uint16_t value) {
	putUnsigned8(out, static_cast<uint8_t>(value & 0xFF));
	putUnsigned8(out, static_cast<uint8_t>((value >> 8) & 0xFF));
}
inline void putUnsigned32(std::string& out, uint32_t value) {
	for (int i = 0; i < 4; ++i) {
		putUnsigned8(out, static_cast<uint8_t>((value >> (i * 8)) & 0xFF));
	}
}
inline void putUnsigned64(std::string& out, uint64_t value) {
	for (int i = 0; i < 8; ++i) {
		putUnsigned8(out, static_cast<uint8_t>((value >> (i * 8)) & 0xFF));
	}
}
inline void putFloat(std::string& out, float value) {
	uint32_t bits = 0;
	std::memcpy(&bits, &value, 4);
	putUnsigned32(out, bits);
}
inline void putDouble(std::string& out, double value) {
	uint64_t bits = 0;
	std::memcpy(&bits, &value, 8);
	putUnsigned64(out, bits);
}
inline void putBool(std::string& out, bool value) {
	putUnsigned8(out, value ? 1 : 0);
}

// ---- cursor reader; any underflow sets valid false and every later read is a no-op zero ----

struct Reader {
	const uint8_t* data;
	size_t size;
	size_t position = 0;
	bool valid = true;

	uint8_t unsigned8() {
		if (position + 1 > size) {
			valid = false;
			return 0;
		}
		return data[position++];
	}
	uint16_t unsigned16() {
		uint16_t low = unsigned8();
		uint16_t high = unsigned8();
		return static_cast<uint16_t>(low | (high << 8));
	}
	uint32_t unsigned32() {
		uint32_t value = 0;
		for (int i = 0; i < 4; ++i) {
			value |= static_cast<uint32_t>(unsigned8()) << (i * 8);
		}
		return value;
	}
	uint64_t unsigned64() {
		uint64_t value = 0;
		for (int i = 0; i < 8; ++i) {
			value |= static_cast<uint64_t>(unsigned8()) << (i * 8);
		}
		return value;
	}
	float floating32() {
		uint32_t bits = unsigned32();
		float value = 0.0f;
		std::memcpy(&value, &bits, 4);
		return value;
	}
	double floating64() {
		uint64_t bits = unsigned64();
		double value = 0.0;
		std::memcpy(&value, &bits, 8);
		return value;
	}
	bool boolean() { return unsigned8() != 0; }
};

// ---- FightParams, Cast, Player ----

inline void encodeFightParams(std::string& out, const rules::FightParams& params) {
	putDouble(out, params.h);
	putDouble(out, params.fill);
	putDouble(out, params.drain);
	putDouble(out, params.sc);
	putDouble(out, params.rs);
	putUnsigned8(out, params.style);
	putUnsigned16(out, params.max_ticks);
}
inline rules::FightParams decodeFightParams(Reader& reader) {
	rules::FightParams params;
	params.h = reader.floating64();
	params.fill = reader.floating64();
	params.drain = reader.floating64();
	params.sc = reader.floating64();
	params.rs = reader.floating64();
	params.style = reader.unsigned8();
	params.max_ticks = reader.unsigned16();
	return params;
}

inline void encodeCast(std::string& out, const Cast& cast) {
	putFloat(out, cast.bx);
	putFloat(out, cast.by);
	putUnsigned8(out, cast.zone);
	putUnsigned16(out, cast.species);
	putUnsigned32(out, cast.wh);
	putUnsigned8(out, cast.band);
	putDouble(out, cast.difficulty);
	putBool(out, cast.frenzy);
	putUnsigned64(out, static_cast<uint64_t>(cast.stock_cell));
	putUnsigned32(out, cast.window_ms);
	putUnsigned8(out, cast.phase);
	putUnsigned32(out, cast.nibbles[0]);
	putUnsigned32(out, cast.nibbles[1]);
	putUnsigned8(out, cast.nib_count);
	putUnsigned8(out, cast.nib_sent);
	putUnsigned32(out, cast.bite_tick);
	putUnsigned32(out, cast.hook_until);
	putUnsigned32(out, cast.deadline);
	putUnsigned32(out, cast.seed);
	putBool(out, cast.params.has_value());
	if (cast.params.has_value()) {
		encodeFightParams(out, cast.params.value());
	}
	putUnsigned32(out, cast.fight_start);
}
inline Cast decodeCast(Reader& reader) {
	Cast cast;
	cast.bx = reader.floating32();
	cast.by = reader.floating32();
	cast.zone = reader.unsigned8();
	cast.species = reader.unsigned16();
	cast.wh = reader.unsigned32();
	cast.band = reader.unsigned8();
	cast.difficulty = reader.floating64();
	cast.frenzy = reader.boolean();
	cast.stock_cell = static_cast<size_t>(reader.unsigned64());
	cast.window_ms = reader.unsigned32();
	cast.phase = reader.unsigned8();
	cast.nibbles[0] = reader.unsigned32();
	cast.nibbles[1] = reader.unsigned32();
	cast.nib_count = reader.unsigned8();
	cast.nib_sent = reader.unsigned8();
	cast.bite_tick = reader.unsigned32();
	cast.hook_until = reader.unsigned32();
	cast.deadline = reader.unsigned32();
	cast.seed = reader.unsigned32();
	if (reader.boolean()) {
		cast.params = decodeFightParams(reader);
	} else {
		cast.params.reset();
	}
	cast.fight_start = reader.unsigned32();
	return cast;
}

inline std::string encodePlayer(const Player& player) {
	std::string out;
	putUnsigned8(out, VERSION);
	putUnsigned64(out, player.cents);
	putUnsigned64(out, player.use_total);
	putUnsigned8(out, player.boat_level);
	for (size_t i = 0; i < player.stats.size(); ++i) {
		putDouble(out, player.stats[i]);
	}
	for (size_t i = 0; i < player.eff.size(); ++i) {
		putDouble(out, player.eff[i]);
	}
	for (int i = 0; i < 3; ++i) {
		putUnsigned32(out, player.boxes_bought[i]);
	}
	for (int i = 0; i < 3; ++i) {
		putUnsigned32(out, player.since_epic[i]);
	}
	for (int i = 0; i < 3; ++i) {
		putUnsigned32(out, player.since_leg[i]);
	}
	putBool(out, player.has_box);
	putUnsigned8(out, player.box_tier);
	for (size_t i = 0; i < player.box_cards.size(); ++i) {
		putUnsigned8(out, std::get<0>(player.box_cards[i]));
		putUnsigned8(out, std::get<1>(player.box_cards[i]));
		putDouble(out, std::get<2>(player.box_cards[i]));
	}
	putUnsigned32(out, player.dex_mask);
	putUnsigned32(out, player.chat_ready);
	putFloat(out, player.dir.first);
	putFloat(out, player.dir.second);
	putUnsigned32(out, static_cast<uint32_t>(player.cooler.size()));
	for (const std::tuple<uint16_t, uint32_t, uint64_t>& coolerEntry : player.cooler) {
		putUnsigned16(out, std::get<0>(coolerEntry));
		putUnsigned32(out, std::get<1>(coolerEntry));
		putUnsigned64(out, std::get<2>(coolerEntry));
	}
	putUnsigned32(out, static_cast<uint32_t>(player.best_wh.size()));
	for (uint32_t weight : player.best_wh) {
		putUnsigned32(out, weight);
	}
	putBool(out, player.last_use.has_value());
	if (player.last_use.has_value()) {
		putUnsigned32(out, player.last_use.value());
	}
	putBool(out, player.cast.has_value());
	if (player.cast.has_value()) {
		encodeCast(out, player.cast.value());
	}
	return out;
}

// Fill player from bytes; returns false on a version mismatch or any truncation. The session pointer is never
// serialized (it stays on the connect copy), so the caller sets player.sess; decode leaves it untouched.
inline bool decodePlayer(const uint8_t* bytes, size_t size, Player& player) {
	Reader reader{ bytes, size };
	if (reader.unsigned8() != VERSION) {
		return false;
	}
	player.cents = reader.unsigned64();
	player.use_total = reader.unsigned64();
	player.boat_level = reader.unsigned8();
	for (size_t i = 0; i < player.stats.size(); ++i) {
		player.stats[i] = reader.floating64();
	}
	for (size_t i = 0; i < player.eff.size(); ++i) {
		player.eff[i] = reader.floating64();
	}
	for (int i = 0; i < 3; ++i) {
		player.boxes_bought[i] = reader.unsigned32();
	}
	for (int i = 0; i < 3; ++i) {
		player.since_epic[i] = reader.unsigned32();
	}
	for (int i = 0; i < 3; ++i) {
		player.since_leg[i] = reader.unsigned32();
	}
	player.has_box = reader.boolean();
	player.box_tier = reader.unsigned8();
	for (size_t i = 0; i < player.box_cards.size(); ++i) {
		uint8_t rarity = reader.unsigned8();
		uint8_t slot = reader.unsigned8();
		double boost = reader.floating64();
		player.box_cards[i] = std::make_tuple(rarity, slot, boost);
	}
	player.dex_mask = reader.unsigned32();
	player.chat_ready = reader.unsigned32();
	player.dir.first = reader.floating32();
	player.dir.second = reader.floating32();
	uint32_t coolerCount = reader.unsigned32();
	player.cooler.clear();
	for (uint32_t i = 0; i < coolerCount; ++i) {
		if (!reader.valid) {
			return false; // a corrupt count must not loop past the buffer
		}
		uint16_t species = reader.unsigned16();
		uint32_t weight = reader.unsigned32();
		uint64_t caughtAt = reader.unsigned64();
		player.cooler.emplace_back(species, weight, caughtAt);
	}
	uint32_t bestCount = reader.unsigned32();
	player.best_wh.clear();
	for (uint32_t i = 0; i < bestCount; ++i) {
		if (!reader.valid) {
			return false;
		}
		player.best_wh.push_back(reader.unsigned32());
	}
	if (reader.boolean()) {
		player.last_use = reader.unsigned32();
	} else {
		player.last_use.reset();
	}
	if (reader.boolean()) {
		player.cast = decodeCast(reader);
	} else {
		player.cast.reset();
	}
	return reader.valid;
}

} // namespace sim_row
