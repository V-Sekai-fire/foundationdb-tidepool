// The frame layer (the challenge's docs/PROTOCOL.md): u16 len, u8 opcode, payload.
#pragma once
#include <cstdint>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

using Buf = std::vector<uint8_t>;

namespace op {
constexpr uint8_t C_HELLO = 0x01, C_MOVE = 0x02, C_USE = 0x03, C_LAYER = 0x04;
constexpr uint8_t S_WELCOME = 0x81, S_STATE = 0x82, S_LEAVE = 0x83, S_INFO = 0x84, S_RESULT = 0x85, S_HOTSPOT = 0x86,
                  S_TICK_END = 0x87, S_REJECT = 0x88;
constexpr uint8_t C_CAST = 0xA1, C_HOOK = 0xA2, C_FIGHT_END = 0xA3, C_SELL = 0xA4, C_BUY_BOAT = 0xA5, C_OPEN_BOX = 0xA6,
                  C_PICK = 0xA7, C_CHAT = 0xA8;
constexpr uint8_t S_FISH = 0xA1, S_WALLET = 0xA2, S_CHAT = 0xA3, S_FEED = 0xA4, S_WORLD = 0xA5, S_BOBBERS = 0xA6;
constexpr uint8_t EXT_FIRST = 0xA0;
} // namespace op

constexpr size_t STATE_RECORD = 13, STATE_MAX_RECORDS = 4000;

namespace fish {
constexpr uint8_t CAST_OK = 1, NIBBLE = 2, BITE = 3, FIGHT = 4, CAUGHT = 5, ESCAPED = 6, SPOOKED = 7, MISSED = 8;
constexpr uint8_t ESC_LOST = 0, ESC_SPAT = 1, ESC_MOVED = 2, ESC_TIMEOUT = 3;
constexpr uint8_t CF_FIRST = 1, CF_FRENZY = 2, CF_RELEASE = 4, CF_FLAGGED = 8, CF_PERSONAL_BEST = 16;
constexpr uint8_t W_UPDATE = 0, W_SOLD = 1, W_BOAT = 2, W_BOX = 3, W_PICKED = 4;
constexpr uint8_t FEED_CATCH = 1, FEED_SERVER_BEST = 2, FEED_BOAT = 3, FEED_LEGENDARY_BOX = 4, FEED_DEX = 5,
                  FEED_FRENZY = 6;
} // namespace fish

namespace reason {
constexpr uint8_t TOO_SOON = 15, LAYER = 16, LAYER_LOCKED = 17, BAD_STATE = 1, OUT_OF_RANGE = 2, NOT_WATER = 3,
                  ZONE_LOCKED = 4, COOLER_FULL = 5, NOT_AT_TOWN = 6, NO_MONEY = 7, ALREADY_OWNED = 8, NEED_BOAT = 9,
                  SOLD_OUT = 10, EMPTY = 11, RATE = 12, BAD_INPUT = 13, PENDING_BOX = 14;
}

constexpr uint8_t ACT_IDLE = 0, ACT_WAITING = 1, ACT_BITING = 2, ACT_FIGHTING = 3;
inline uint8_t pack_state(uint8_t vessel, uint8_t act) {
	return (uint8_t)((vessel & 3) | ((act & 7) << 2));
}
inline uint8_t state_vessel(uint8_t s) {
	return s & 3;
}
inline uint8_t state_act(uint8_t s) {
	return (s >> 2) & 7;
}

// Writer
inline size_t begin(Buf& b, uint8_t opc) {
	size_t at = b.size();
	b.push_back(0), b.push_back(0), b.push_back(opc);
	return at;
}
inline void end(Buf& b, size_t at) {
	uint16_t len = (uint16_t)(b.size() - at - 2);
	std::memcpy(&b[at], &len, 2);
}
template <class T>
inline void put(Buf& b, T v) {
	size_t n = b.size();
	b.resize(n + sizeof(T));
	std::memcpy(&b[n], &v, sizeof(T));
}
inline void put_str(Buf& b, std::string_view s) {
	size_t n = s.size() < 255 ? s.size() : 255;
	b.push_back((uint8_t)n);
	b.insert(b.end(), s.begin(), s.begin() + n);
}

// Reader
struct Rd {
	const uint8_t* b;
	size_t n, p = 0;
	bool ok = true;
	template <class T>
	T get() {
		T v{};
		if (p + sizeof(T) > n) {
			ok = false;
			return v;
		}
		std::memcpy(&v, b + p, sizeof(T));
		p += sizeof(T);
		return v;
	}
	std::string str() {
		uint8_t k = get<uint8_t>();
		if (!ok || p + k > n) {
			ok = false;
			return {};
		}
		std::string s((const char*)b + p, k);
		p += k;
		return s;
	}
	bool done() const { return ok && p == n; }
};

// A parsed client message. kind is the opcode; kind 0 = an unknown extension (ignored).
struct CMsg {
	uint8_t kind = 0;
	uint32_t seq = 0;
	float x = 0, y = 0;
	uint8_t u8 = 0;
	std::string text;
	std::vector<uint16_t> toggles;
};

bool utf8_valid(const std::string& s);

// Tidepool's parse_client: false = malformed (the sender is dropped).
inline bool parse_client(uint8_t opc, const uint8_t* p, size_t n, CMsg& m) {
	Rd r{ p, n };
	m = CMsg{};
	m.kind = opc;
	switch (opc) {
	case op::C_HELLO:
		m.text = r.str();
		if (!utf8_valid(m.text))
			return false;
		break;
	case op::C_MOVE:
	case op::C_CAST:
		if (opc == op::C_MOVE)
			m.seq = r.get<uint32_t>();
		m.x = r.get<float>(), m.y = r.get<float>();
		if (!r.ok || !std::isfinite(m.x) || !std::isfinite(m.y))
			return false;
		break;
	case op::C_USE:
		m.seq = r.get<uint32_t>();
		break;
	case op::C_LAYER:
		m.seq = r.get<uint32_t>();
		m.u8 = r.get<uint8_t>();
		break;
	case op::C_HOOK:
	case op::C_SELL:
		break;
	case op::C_FIGHT_END: {
		uint16_t k = r.get<uint16_t>();
		if (!r.ok || k > 7200)
			return false;
		m.toggles.reserve(k);
		for (uint16_t i = 0; i < k && r.ok; i++)
			m.toggles.push_back(r.get<uint16_t>());
		break;
	}
	case op::C_BUY_BOAT:
	case op::C_OPEN_BOX:
	case op::C_PICK:
		m.u8 = r.get<uint8_t>();
		break;
	case op::C_CHAT:
		m.text = r.str();
		if (!utf8_valid(m.text))
			return false;
		break;
	default:
		if (opc >= op::EXT_FIRST) {
			m.kind = 0;
			return true;
		}
		return false;
	}
	return r.done();
}
