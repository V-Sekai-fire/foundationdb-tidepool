// RZ.0 gate: prove fabric.hpp agrees with the Lean source of truth by spec.
// Round-trips every golden vector through the 100-byte packet codec and the
// stock-readable ent-row tuple value, checks the HLC against the Hlc.lean
// guards, and runs two planted controls that must fire in the same run (an
// unlisted class byte must drop; a corrupted field must break the comparison).
// Usage: fabric_test <packet_golden_full.csv>
#include "fabric.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* label) {
	if (!condition) {
		std::printf("  FAIL: %s\n", label);
		++failures;
	}
}

std::vector<uint8_t> parseHex(const std::string& text) {
	std::vector<uint8_t> bytes;
	for (std::size_t i = 0; i + 1 < text.size(); i += 2) {
		bytes.push_back(static_cast<uint8_t>(std::stoul(text.substr(i, 2), nullptr, 16)));
	}
	return bytes;
}

std::vector<std::string> splitCommas(const std::string& line) {
	std::vector<std::string> fields;
	std::stringstream stream(line);
	std::string field;
	while (std::getline(stream, field, ',')) {
		fields.push_back(field);
	}
	return fields;
}

std::string toHex(const uint8_t* bytes, int length) {
	static const char* digits = "0123456789abcdef";
	std::string text;
	for (int i = 0; i < length; ++i) {
		text.push_back(digits[bytes[i] >> 4]);
		text.push_back(digits[bytes[i] & 0xF]);
	}
	return text;
}

} // namespace

int main(int argc, char** argv) {
	if (argc < 2) {
		std::printf("usage: fabric_test <packet_golden_full.csv>\n");
		return 2;
	}
	std::ifstream file(argv[1]);
	if (!file) {
		std::printf("cannot open %s\n", argv[1]);
		return 2;
	}

	std::string line;
	std::getline(file, line); // header
	int rows = 0;
	while (std::getline(file, line)) {
		if (line.empty()) {
			continue;
		}
		const std::vector<std::string> columns = splitCommas(line);
		// hex,gid,pumx,pumy,pumz,velx,vely,velz,accx,accy,accz,hlc,class_owner,sub_index,swing_x,swing_z,twist,payload
		if (columns.size() < 18) {
			continue;
		}
		const std::vector<uint8_t> bytes = parseHex(columns[0]);
		check(bytes.size() == static_cast<std::size_t>(fabric::PACKET_SIZE), "golden hex is 100 bytes");

		const fabric::Packet packet = fabric::decodePacket(bytes.data());
		check(packet.gid == static_cast<uint32_t>(std::stoul(columns[1])), "gid");
		check(packet.position[0] == std::stoll(columns[2]), "pos x");
		check(packet.position[1] == std::stoll(columns[3]), "pos y");
		check(packet.position[2] == std::stoll(columns[4]), "pos z");
		check(packet.velocity[0] == std::stoll(columns[5]), "vel x");
		check(packet.velocity[1] == std::stoll(columns[6]), "vel y");
		check(packet.velocity[2] == std::stoll(columns[7]), "vel z");
		check(packet.acceleration[0] == std::stoll(columns[8]), "accel x");
		check(packet.acceleration[1] == std::stoll(columns[9]), "accel y");
		check(packet.acceleration[2] == std::stoll(columns[10]), "accel z");
		check(packet.hlc == std::stoull(columns[11]), "hlc");
		check(packet.classOwner == static_cast<uint32_t>(std::stoul(columns[12])), "class_owner");
		check(packet.subIndex == static_cast<uint32_t>(std::stoul(columns[13])), "sub_index");
		check(packet.rotation[0] == std::stoll(columns[14]), "rot swing_x");
		check(packet.rotation[1] == std::stoll(columns[15]), "rot swing_z");
		check(packet.rotation[2] == std::stoll(columns[16]), "rot twist");

		// Re-encode must reproduce the golden bytes exactly.
		const std::array<uint8_t, fabric::PACKET_SIZE> reencoded = fabric::encodePacket(packet);
		check(toHex(reencoded.data(), fabric::PACKET_SIZE) == columns[0], "packet re-encode is byte-identical");

		// The ent-row tuple value round-trips the attributes (gid comes from the key).
		const std::string value = fabric::encodeEntityValue(packet);
		const fabric::Packet back =
		    fabric::decodeEntityValue(StringRef((const uint8_t*)value.data(), (int)value.size()), packet.gid);
		check(back.position[0] == packet.position[0] && back.position[1] == packet.position[1] &&
		          back.position[2] == packet.position[2],
		      "ent value round-trips position");
		check(back.velocity[0] == packet.velocity[0] && back.acceleration[2] == packet.acceleration[2] &&
		          back.rotation[1] == packet.rotation[1],
		      "ent value round-trips vel/accel/rot");
		check(back.classOwner == packet.classOwner && back.subIndex == packet.subIndex && back.hlc == packet.hlc,
		      "ent value round-trips class_owner/sub_index/hlc");
		++rows;
	}
	std::printf("golden: round-tripped %d vectors\n", rows);
	check(rows >= 64, "read all 64 golden vectors");

	// HLC: the Hlc.lean guards.
	check(fabric::hlc::send(fabric::hlc::Clock{ 100, 5 }, 100).value() == fabric::hlc::Clock{ 100, 6 },
	      "hlc send counter step");
	check(fabric::hlc::send(fabric::hlc::Clock{ 100, 5 }, 200).value() == fabric::hlc::Clock{ 200, 0 },
	      "hlc send physical reset");
	check(fabric::hlc::recv(fabric::hlc::Clock{ 100, 5 }, fabric::hlc::Clock{ 100, 5 }, 100) ==
	          fabric::hlc::send(fabric::hlc::Clock{ 100, 5 }, 100),
	      "hlc recv generalises send");
	check(fabric::hlc::recv(fabric::hlc::Clock{ 100, 5 }, fabric::hlc::Clock{ 100, 7 }, 100).value() ==
	          fabric::hlc::Clock{ 100, 8 },
	      "hlc recv tie takes larger counter + 1");
	check(fabric::hlc::recv(fabric::hlc::Clock{ 90, 5 }, fabric::hlc::Clock{ 95, 3 }, 100).value() ==
	          fabric::hlc::Clock{ 100, 0 },
	      "hlc recv physical time wins");
	const std::optional<fabric::hlc::Clock> merged =
	    fabric::hlc::recv(fabric::hlc::Clock{ 100, 5 }, fabric::hlc::Clock{ 100, 7 }, 100);
	check(merged.has_value() && fabric::hlc::lessThan(fabric::hlc::Clock{ 100, 5 }, merged.value()) &&
	          fabric::hlc::lessThan(fabric::hlc::Clock{ 100, 7 }, merged.value()),
	      "hlc recv strictly dominates both");

	// Planted control A: an unlisted class byte (9) is not a class -> dropped.
	// If splitClassOwner wrongly accepted it, this control would not fire.
	const bool droppedUnlisted = !fabric::splitClassOwner((9u << 24) | 1u).has_value();
	check(droppedUnlisted, "CONTROL: unlisted class byte is dropped");
	// Sanity: a listed class (avatar = 1) is accepted, so the drop above is discriminating, not blanket.
	check(fabric::splitClassOwner((1u << 24) | 7u).has_value(), "listed class is accepted");

	// Planted control B: corrupting a field must break the byte-identical comparison,
	// proving the round-trip check is not vacuous.
	fabric::Packet corrupt;
	corrupt.velocity[0] = 1234;
	const std::array<uint8_t, fabric::PACKET_SIZE> baseline = fabric::encodePacket(corrupt);
	corrupt.velocity[0] = 1235;
	const std::array<uint8_t, fabric::PACKET_SIZE> changed = fabric::encodePacket(corrupt);
	check(toHex(baseline.data(), fabric::PACKET_SIZE) != toHex(changed.data(), fabric::PACKET_SIZE),
	      "CONTROL: a changed field changes the encoding");

	if (failures == 0) {
		std::printf("FABRIC_RZ0_PASS\n");
		return 0;
	}
	std::printf("FABRIC_RZ0_FAIL (%d checks failed)\n", failures);
	return 1;
}
