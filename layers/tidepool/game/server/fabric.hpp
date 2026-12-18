// The canonical fabric contracts for tidepool (RZ.0): the 100-byte EntityPacket
// wire codec and the Hybrid Logical Clock, reimplemented here from the Lean
// source of truth (EntityPacket.lean, Hlc.lean in the hidama spec) and proven
// equal by the golden vectors -- never by including hidama's own codec, which
// the layer rule forbids. Two codecs live here, tested apart:
//   (1) the fixed 100-byte wire packet (all integral, little-endian), and
//   (2) the stock-readable value of a ("tidepool","ent",morton,owner,gid) row:
//       the same attributes as FDB Tuple fields, so any binding reads them and
//       no reader sees an opaque memcpy blob. The HLC is kept as its two store
//       attributes (physical milliseconds, counter), per Hlc.lean.
// Position is absolute micrometres in the Godot frame (Y-up, right-handed,
// -Z forward); nothing on the wire or in the store is a float.
#pragma once
#include "fdbclient/Tuple.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>

namespace fabric {

// ---- the 100-byte entity packet (EntityPacket.lean: offsets, scales, LE) ----

constexpr int PACKET_SIZE = 100;
constexpr int PAYLOAD_OFFSET = 62;
constexpr int RESERVED_LENGTH = 2;
constexpr int PAYLOAD_LENGTH = PACKET_SIZE - PAYLOAD_OFFSET - RESERVED_LENGTH; // 36

constexpr int OFFSET_GID = 0;
constexpr int OFFSET_POSITION = 4; // three int64, 8 apart (absolute micrometres)
constexpr int OFFSET_VELOCITY = 28; // three int16, 2 apart
constexpr int OFFSET_ACCELERATION = 34; // three int16, 2 apart
constexpr int OFFSET_HLC = 40; // one uint64: high 48 bits ms, low 16 bits counter
constexpr int OFFSET_CLASS_OWNER = 48;
constexpr int OFFSET_SUB_INDEX = 52;
constexpr int OFFSET_ROTATION = 56; // three int16, 2 apart (swing-twist wire codes)

// The i16 full-scale constants the sim encodes velocity and acceleration against.
constexpr int64_t VELOCITY_MAX_MICROMETRES_PER_TICK = 500000;
constexpr int64_t ACCELERATION_MAX_MICROMETRES_PER_TICK_SQUARED = 2 * VELOCITY_MAX_MICROMETRES_PER_TICK;

enum class EntityClass : uint8_t {
	unset = 0,
	avatar = 1,
	trackedPart = 2,
	persona = 3,
	prop = 4,
	camera = 5,
	light = 6,
	node = 7,
	command = 128
};

struct Packet {
	uint32_t gid = 0;
	int64_t position[3] = { 0, 0, 0 }; // micrometres
	int16_t velocity[3] = { 0, 0, 0 };
	int16_t acceleration[3] = { 0, 0, 0 };
	uint64_t hlc = 0;
	uint32_t classOwner = 0;
	uint32_t subIndex = 0;
	int16_t rotation[3] = { 0, 0, 0 }; // swing-twist codes
	uint8_t payload[PAYLOAD_LENGTH] = {};
};

// ---- little-endian get/put for the widths the packet uses ----

inline void putUnsigned32(uint8_t* bytes, int offset, uint32_t value) {
	for (int i = 0; i < 4; ++i) {
		bytes[offset + i] = static_cast<uint8_t>((value >> (i * 8)) & 0xFF);
	}
}
inline uint32_t getUnsigned32(const uint8_t* bytes, int offset) {
	uint32_t value = 0;
	for (int i = 0; i < 4; ++i) {
		value |= static_cast<uint32_t>(bytes[offset + i]) << (i * 8);
	}
	return value;
}
inline void putUnsigned64(uint8_t* bytes, int offset, uint64_t value) {
	for (int i = 0; i < 8; ++i) {
		bytes[offset + i] = static_cast<uint8_t>((value >> (i * 8)) & 0xFF);
	}
}
inline uint64_t getUnsigned64(const uint8_t* bytes, int offset) {
	uint64_t value = 0;
	for (int i = 0; i < 8; ++i) {
		value |= static_cast<uint64_t>(bytes[offset + i]) << (i * 8);
	}
	return value;
}
inline void putSigned64(uint8_t* bytes, int offset, int64_t value) {
	putUnsigned64(bytes, offset, static_cast<uint64_t>(value));
}
inline int64_t getSigned64(const uint8_t* bytes, int offset) {
	return static_cast<int64_t>(getUnsigned64(bytes, offset));
}
inline void putSigned16(uint8_t* bytes, int offset, int16_t value) {
	const uint16_t unsignedValue = static_cast<uint16_t>(value);
	bytes[offset] = static_cast<uint8_t>(unsignedValue & 0xFF);
	bytes[offset + 1] = static_cast<uint8_t>((unsignedValue >> 8) & 0xFF);
}
inline int16_t getSigned16(const uint8_t* bytes, int offset) {
	const uint16_t unsignedValue =
	    static_cast<uint16_t>(bytes[offset]) | (static_cast<uint16_t>(bytes[offset + 1]) << 8);
	return static_cast<int16_t>(unsignedValue);
}

inline std::array<uint8_t, PACKET_SIZE> encodePacket(const Packet& packet) {
	std::array<uint8_t, PACKET_SIZE> bytes = {};
	putUnsigned32(bytes.data(), OFFSET_GID, packet.gid);
	for (int axis = 0; axis < 3; ++axis) {
		putSigned64(bytes.data(), OFFSET_POSITION + axis * 8, packet.position[axis]);
		putSigned16(bytes.data(), OFFSET_VELOCITY + axis * 2, packet.velocity[axis]);
		putSigned16(bytes.data(), OFFSET_ACCELERATION + axis * 2, packet.acceleration[axis]);
		putSigned16(bytes.data(), OFFSET_ROTATION + axis * 2, packet.rotation[axis]);
	}
	putUnsigned64(bytes.data(), OFFSET_HLC, packet.hlc);
	putUnsigned32(bytes.data(), OFFSET_CLASS_OWNER, packet.classOwner);
	putUnsigned32(bytes.data(), OFFSET_SUB_INDEX, packet.subIndex);
	for (int i = 0; i < PAYLOAD_LENGTH; ++i) {
		bytes[PAYLOAD_OFFSET + i] = packet.payload[i];
	}
	return bytes;
}

inline Packet decodePacket(const uint8_t* bytes) {
	Packet packet;
	packet.gid = getUnsigned32(bytes, OFFSET_GID);
	for (int axis = 0; axis < 3; ++axis) {
		packet.position[axis] = getSigned64(bytes, OFFSET_POSITION + axis * 8);
		packet.velocity[axis] = getSigned16(bytes, OFFSET_VELOCITY + axis * 2);
		packet.acceleration[axis] = getSigned16(bytes, OFFSET_ACCELERATION + axis * 2);
		packet.rotation[axis] = getSigned16(bytes, OFFSET_ROTATION + axis * 2);
	}
	packet.hlc = getUnsigned64(bytes, OFFSET_HLC);
	packet.classOwner = getUnsigned32(bytes, OFFSET_CLASS_OWNER);
	packet.subIndex = getUnsigned32(bytes, OFFSET_SUB_INDEX);
	for (int i = 0; i < PAYLOAD_LENGTH; ++i) {
		packet.payload[i] = bytes[PAYLOAD_OFFSET + i];
	}
	return packet;
}

// class_owner = (class << 24) | owner; a class byte not in the closed enumeration
// is not a class, and its packet is dropped (nullopt). Owner is the low 24 bits.
inline std::optional<std::pair<EntityClass, uint32_t>> splitClassOwner(uint32_t classOwner) {
	const uint8_t classByte = static_cast<uint8_t>(classOwner >> 24);
	switch (classByte) {
	case 0:
	case 1:
	case 2:
	case 3:
	case 4:
	case 5:
	case 6:
	case 7:
	case 128:
		return std::make_pair(static_cast<EntityClass>(classByte), classOwner & 0xFFFFFF);
	default:
		return std::nullopt;
	}
}

// ---- Hybrid Logical Clock (Hlc.lean), kept as two store attributes ----

namespace hlc {

constexpr uint64_t COUNTER_MAX = 65535;
constexpr uint64_t PHYSICAL_MAX = 281474976710655; // 2^48 - 1

struct Clock {
	uint64_t physicalMilliseconds = 0;
	uint64_t counter = 0;
	bool operator==(const Clock& other) const {
		return physicalMilliseconds == other.physicalMilliseconds && counter == other.counter;
	}
};

inline uint64_t pack(Clock clock) {
	return clock.physicalMilliseconds * 65536 + clock.counter;
}
inline Clock unpack(uint64_t word) {
	return Clock{ word / 65536, word % 65536 };
}
inline bool lessThan(Clock a, Clock b) {
	return a.physicalMilliseconds < b.physicalMilliseconds ||
	       (a.physicalMilliseconds == b.physicalMilliseconds && a.counter < b.counter);
}

// Advance for a local or send event at physical time pt: l = max(l, pt); the
// counter steps when l stood still, else resets. Refuses on counter overflow.
inline std::optional<Clock> send(Clock clock, uint64_t physicalTime) {
	const uint64_t l = std::max(clock.physicalMilliseconds, physicalTime);
	const uint64_t c = (l == clock.physicalMilliseconds) ? clock.counter + 1 : 0;
	if (l > PHYSICAL_MAX || c > COUNTER_MAX) {
		return std::nullopt;
	}
	return Clock{ l, c };
}

// Advance for a receive / takeover, merging this clock with one learned
// elsewhere so every later event strictly dominates both. recv(h, h, pt) =
// send(h, pt). Refuses on counter overflow.
inline std::optional<Clock> recv(Clock clock, Clock merged, uint64_t physicalTime) {
	const uint64_t l = std::max(std::max(clock.physicalMilliseconds, merged.physicalMilliseconds), physicalTime);
	uint64_t c = 0;
	if (l == clock.physicalMilliseconds && l == merged.physicalMilliseconds) {
		c = std::max(clock.counter, merged.counter) + 1;
	} else if (l == clock.physicalMilliseconds) {
		c = clock.counter + 1;
	} else if (l == merged.physicalMilliseconds) {
		c = merged.counter + 1;
	} else {
		c = 0;
	}
	if (l > PHYSICAL_MAX || c > COUNTER_MAX) {
		return std::nullopt;
	}
	return Clock{ l, c };
}

} // namespace hlc

// ---- stock-readable value of a ("tidepool","ent",morton,owner,gid) row ----
//
// The packet attributes as FDB Tuple fields, in the order the schema spec names
// them. gid and morton are the key, not the value. The HLC is split into its two
// store attributes. The 36-byte payload is not on the ent row: the rich
// sim-state travels on the tidepool-private ("tidepool","sim",...) handoff row.

inline std::string encodeEntityValue(const Packet& packet) {
	Tuple tuple;
	for (int axis = 0; axis < 3; ++axis) {
		tuple.append(static_cast<int64_t>(packet.position[axis]));
	}
	for (int axis = 0; axis < 3; ++axis) {
		tuple.append(static_cast<int64_t>(packet.velocity[axis]));
	}
	for (int axis = 0; axis < 3; ++axis) {
		tuple.append(static_cast<int64_t>(packet.acceleration[axis]));
	}
	tuple.append(static_cast<int64_t>(packet.classOwner >> 24));
	tuple.append(static_cast<int64_t>(packet.classOwner & 0xFFFFFF));
	tuple.append(static_cast<int64_t>(packet.subIndex));
	for (int axis = 0; axis < 3; ++axis) {
		tuple.append(static_cast<int64_t>(packet.rotation[axis]));
	}
	const hlc::Clock clock = hlc::unpack(packet.hlc);
	tuple.append(static_cast<int64_t>(clock.physicalMilliseconds));
	tuple.append(static_cast<int64_t>(clock.counter));
	return tuple.pack().toString();
}

// gid comes from the key; payload stays zero (it is not stored on the ent row).
inline Packet decodeEntityValue(StringRef value, uint32_t gid) {
	Tuple tuple = Tuple::unpack(value);
	Packet packet;
	packet.gid = gid;
	int field = 0;
	for (int axis = 0; axis < 3; ++axis) {
		packet.position[axis] = tuple.getInt(field++);
	}
	for (int axis = 0; axis < 3; ++axis) {
		packet.velocity[axis] = static_cast<int16_t>(tuple.getInt(field++));
	}
	for (int axis = 0; axis < 3; ++axis) {
		packet.acceleration[axis] = static_cast<int16_t>(tuple.getInt(field++));
	}
	const uint32_t classField = static_cast<uint32_t>(tuple.getInt(field++));
	const uint32_t ownerField = static_cast<uint32_t>(tuple.getInt(field++));
	packet.classOwner = (classField << 24) | (ownerField & 0xFFFFFF);
	packet.subIndex = static_cast<uint32_t>(tuple.getInt(field++));
	for (int axis = 0; axis < 3; ++axis) {
		packet.rotation[axis] = static_cast<int16_t>(tuple.getInt(field++));
	}
	const uint64_t physicalMilliseconds = static_cast<uint64_t>(tuple.getInt(field++));
	const uint64_t counter = static_cast<uint64_t>(tuple.getInt(field++));
	packet.hlc = hlc::pack(hlc::Clock{ physicalMilliseconds, counter });
	return packet;
}

} // namespace fabric
