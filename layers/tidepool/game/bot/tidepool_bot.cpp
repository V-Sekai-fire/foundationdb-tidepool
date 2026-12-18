/*
 * tidepool_bot.cpp
 *
 * This source file is part of the FoundationDB open source project
 *
 * Copyright 2013-2026 Apple Inc. and the FoundationDB project authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// The local referee: N bots that play Tidepool's core over the real UDP transport and check what the challenge's
// tide-bot checks (docs/CORE.md, "What the bots do" and "Pass marks"). Every bot knows every bot's true position
// (from its own TICK_END), so visibility is checked exactly. Results are trace events (TidepoolBotCheck, one per
// check, and TidepoolBotVerdict); the exit code is 0 when every check passes.
#include "../tidecore/core.hpp"
#include "../wire/proto.hpp"

#include "fdbclient/NativeAPI.h"
#include "flow/Platform.h"
#include "flow/Trace.h"
#include "flow/genericactors.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <map>
#include <netinet/in.h>
#include <random>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// The transport's numbers (docs/PROTOCOL.md, "UDP transport").
constexpr size_t DATAGRAM_MAXIMUM = 1400;
constexpr size_t DATA_HEADER = 21;
constexpr size_t HELLO_MINIMUM = 32;
constexpr int64_t RESEND_AFTER_NANOSECONDS = 250'000'000;
constexpr uint8_t KIND_HELLO = 1, KIND_CHALLENGE = 2, KIND_CONNECT = 3, KIND_ACCEPT = 4, KIND_DATA = 5;

// The pass marks (docs/CORE.md, "Pass marks").
constexpr double JITTER_P95_MILLISECONDS = 50.0, JITTER_P99_MILLISECONDS = 100.0;
constexpr double LATENCY_P95_MILLISECONDS = 100.0, LATENCY_P99_MILLISECONDS = 150.0;
constexpr double COVERAGE_MAXIMUM_MISSED = 0.005;
constexpr double WELCOMED_MINIMUM = 0.999;
constexpr double WELCOME_SECONDS = 2.0;
constexpr double VISIBILITY_MINIMUM = 0.999;
constexpr double BEYOND_MAXIMUM = 0.0001;
constexpr double EXACT_MAXIMUM_WRONG = 0.002;
constexpr double POSITION_TOLERANCE = 0.01;
constexpr double HOTSPOT_TOLERANCE = 0.5;
constexpr double BEYOND_DISTANCE = 155.5;
constexpr double ODDS_SIGMA = 5.0;
constexpr uint32_t FAR_EVERY = 4;
constexpr int HISTORY = 8;

int64_t monotonicNanoseconds() {
	timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1'000'000'000LL + now.tv_nsec;
}

const char* argumentValue(int argc, char** argv, const char* name, const char* fallback) {
	for (int index = 1; index + 1 < argc; index++) {
		if (std::string(argv[index]) == name) {
			return argv[index + 1];
		}
	}
	return fallback;
}

struct Rate {
	uint64_t passed = 0;
	uint64_t failed = 0;
	void record(bool ok) { ok ? passed++ : failed++; }
	uint64_t total() const { return passed + failed; }
	double failedShare() const { return total() == 0 ? 0.0 : (double)failed / (double)total(); }
};

double percentile(std::vector<double>& values, double share) {
	if (values.empty()) {
		return 0.0;
	}
	size_t index = std::min(values.size() - 1, (size_t)(share * (double)values.size()));
	std::nth_element(values.begin(), values.begin() + (long)index, values.end());
	return values[index];
}

struct TickView {
	uint32_t tick = UINT32_MAX;
	float x = 0, y = 0;
	uint8_t layer = 0;
	std::unordered_map<uint32_t, std::pair<float, float>> seen; // STATE records labelled with this tick
};

enum class Role { Wander, Chase, Stand };

struct Bot {
	int socketDescriptor = -1;
	Role role = Role::Wander;
	uint64_t nonce = 0;
	uint32_t session = 0;
	bool accepted = false;
	bool welcomed = false;
	int64_t helloSentAt = 0;
	int64_t lastHandshakeAt = 0;
	uint32_t playerId = 0;
	// The reliable lane, this side.
	uint32_t nextSequence = 1;
	uint32_t receiveNext = 1;
	struct Outgoing {
		uint32_t sequence;
		Buf frames;
		int64_t sentAt;
	};
	std::deque<Outgoing> outgoing;
	std::map<uint32_t, Buf> outOfOrder;
	// The core, this side.
	uint32_t frameSequence = 1;
	std::map<uint32_t, std::pair<float, float>> moveDirections; // move seq -> the direction sent
	std::map<uint32_t, int64_t> moveSentAt;
	uint32_t lastUseSequence = 0;
	int64_t lastUseSentAt = 0;
	uint32_t lastUseTick = 0;
	uint32_t ticksSinceUse = 0;
	bool usePending = false;
	bool earlyUsePending = false;
	uint32_t earlyUseSequence = 0;
	bool layerProbePending = false;
	uint64_t balance = 0;
	std::unordered_set<uint32_t> informed;
	TickView history[HISTORY];
	uint32_t lastTick = UINT32_MAX;
	int64_t lastTickArrival = 0;
	float x = 0, y = 0;
	uint8_t layer = 0;
	uint32_t nextDecisionTick = 0;
	uint32_t nextEarlyUseTick = 0;
	uint32_t nextLayerProbeTick = 0;
};

struct Referee {
	TerrainMap map;
	uint64_t seed = 1;
	std::vector<Bot> bots;
	std::unordered_map<uint32_t, size_t> botOfPlayer;
	std::mt19937_64 random{ 7 };
	HotspotPath hotspotPath;
	double hotspotX = 5000, hotspotY = 5000;
	uint32_t newestTick = 0;
	uint32_t evaluatedThrough = 0;
	bool firstTickSeen = false;
	uint32_t maxSeenId = 0; // the highest entity id seen in any S_STATE: a peer copy's ghost has an id >= 2^24

	Rate welcomed, movement, moveAcks, hotspot, useResult, useBalance, earlyUse, layerProbe, datagramSize, frames;
	Rate visibilityNear, visibilityFar, beyond, informedFirst;
	uint64_t ticksReceived = 0, ticksMissed = 0;
	std::vector<double> jitterMilliseconds, latencyMilliseconds;
	std::vector<uint64_t> outcomeCounts;

	Referee(TerrainMap terrain, uint64_t hotspotSeed)
	  : map(std::move(terrain)), seed(hotspotSeed), hotspotPath(hotspotSeed, map),
	    outcomeCounts(core().outcomes.size(), 0) {}

	void sendDatagram(Bot& bot, const Buf& datagram) {
		datagramSize.record(datagram.size() <= DATAGRAM_MAXIMUM);
		::send(bot.socketDescriptor, datagram.data(), datagram.size(), 0);
	}

	void sendHello(Bot& bot, int64_t now) {
		Buf datagram(HELLO_MINIMUM, 0);
		datagram[0] = KIND_HELLO;
		std::memcpy(&datagram[1], &bot.nonce, 8);
		sendDatagram(bot, datagram);
		bot.lastHandshakeAt = now;
	}

	void queueFrame(Bot& bot, Buf frame) { bot.outgoing.push_back({ bot.nextSequence++, std::move(frame), 0 }); }

	// One DATA datagram: the ack, and every reliable message not yet sent or due for a resend.
	void flushData(Bot& bot, int64_t now) {
		Buf datagram(DATA_HEADER, 0);
		datagram[0] = KIND_DATA;
		std::memcpy(&datagram[1], &bot.session, 4);
		std::memcpy(&datagram[5], &bot.receiveNext, 4);
		std::memcpy(&datagram[13], &bot.nextSequence, 4);
		datagram[17] = 0;
		datagram[18] = 1;
		uint16_t reliableCount = 0;
		for (Bot::Outgoing& message : bot.outgoing) {
			if (message.sentAt != 0 && now - message.sentAt < RESEND_AFTER_NANOSECONDS) {
				continue;
			}
			if (datagram.size() + 6 + message.frames.size() > DATAGRAM_MAXIMUM) {
				break;
			}
			put<uint32_t>(datagram, message.sequence);
			put<uint16_t>(datagram, (uint16_t)message.frames.size());
			datagram.insert(datagram.end(), message.frames.begin(), message.frames.end());
			message.sentAt = now;
			reliableCount++;
		}
		std::memcpy(&datagram[19], &reliableCount, 2);
		sendDatagram(bot, datagram);
	}

	void sendMove(Bot& bot, float directionX, float directionY, int64_t now) {
		Buf frame;
		size_t at = begin(frame, op::C_MOVE);
		uint32_t sequence = bot.frameSequence++;
		put<uint32_t>(frame, sequence);
		put<float>(frame, directionX);
		put<float>(frame, directionY);
		end(frame, at);
		bot.moveDirections[sequence] = { directionX, directionY };
		bot.moveSentAt[sequence] = now;
		queueFrame(bot, std::move(frame));
	}

	uint32_t sendUse(Bot& bot) {
		Buf frame;
		size_t at = begin(frame, op::C_USE);
		uint32_t sequence = bot.frameSequence++;
		put<uint32_t>(frame, sequence);
		end(frame, at);
		queueFrame(bot, std::move(frame));
		return sequence;
	}

	void sendLayer(Bot& bot, uint8_t layer) {
		Buf frame;
		size_t at = begin(frame, op::C_LAYER);
		put<uint32_t>(frame, bot.frameSequence++);
		frame.push_back(layer);
		end(frame, at);
		queueFrame(bot, std::move(frame));
	}

	void onReliableFrame(Bot& bot, uint8_t opcode, Rd& reader, int64_t now) {
		switch (opcode) {
		case op::S_WELCOME: {
			bot.playerId = reader.get<uint32_t>();
			reader.get<uint32_t>();
			bot.x = reader.get<float>();
			bot.y = reader.get<float>();
			reader.str();
			bot.welcomed = true;
			botOfPlayer[bot.playerId] = (size_t)(&bot - bots.data());
			welcomed.record((double)(now - bot.helloSentAt) / 1e9 <= WELCOME_SECONDS &&
			                map.allowed_at(bot.x, bot.y, 0));
			break;
		}
		case op::S_INFO:
			bot.informed.insert(reader.get<uint32_t>());
			break;
		case op::S_LEAVE: {
			reader.get<uint32_t>();
			uint16_t count = reader.get<uint16_t>();
			for (uint16_t index = 0; index < count; index++) {
				bot.informed.erase(reader.get<uint32_t>());
			}
			break;
		}
		case op::S_RESULT: {
			uint32_t sequence = reader.get<uint32_t>();
			uint16_t outcome = reader.get<uint16_t>();
			uint64_t reportedBalance = reader.get<uint64_t>();
			if (sequence == bot.lastUseSequence && bot.usePending) {
				bot.usePending = false;
				latencyMilliseconds.push_back((double)(now - bot.lastUseSentAt) / 1e6);
				useResult.record(bot.ticksSinceUse <= core().reply_ticks);
				if (outcome < outcomeCounts.size()) {
					outcomeCounts[outcome]++;
					bot.balance += core().outcomes[outcome].reward;
				}
				useBalance.record(reportedBalance == bot.balance);
			} else {
				useResult.record(false);
			}
			break;
		}
		case op::S_HOTSPOT: {
			uint32_t tick = reader.get<uint32_t>();
			float reportedX = reader.get<float>();
			float reportedY = reader.get<float>();
			reader.get<float>();
			HotspotPath expected(seed, map);
			expected.seek(tick / core().every_ticks, map);
			hotspot.record(std::fabs(expected.x - reportedX) <= HOTSPOT_TOLERANCE &&
			               std::fabs(expected.y - reportedY) <= HOTSPOT_TOLERANCE);
			hotspotX = reportedX;
			hotspotY = reportedY;
			break;
		}
		case op::S_REJECT: {
			uint8_t rejectedOpcode = reader.get<uint8_t>();
			uint8_t reasonCode = reader.get<uint8_t>();
			if (rejectedOpcode == op::C_USE && bot.earlyUsePending) {
				bot.earlyUsePending = false;
				earlyUse.record(reasonCode == reason::TOO_SOON);
			} else if (rejectedOpcode == op::C_LAYER && bot.layerProbePending) {
				bot.layerProbePending = false;
				layerProbe.record(reasonCode == reason::LAYER);
			}
			break;
		}
		default:
			break;
		}
	}

	void onTickEnd(Bot& bot, Rd& reader, int64_t now) {
		uint32_t tick = reader.get<uint32_t>();
		uint32_t lastMoveSequence = reader.get<uint32_t>();
		float reportedX = reader.get<float>();
		float reportedY = reader.get<float>();
		reader.get<uint8_t>();
		uint8_t layer = reader.get<uint8_t>();
		ticksReceived++;
		if (bot.lastTick != UINT32_MAX && tick > bot.lastTick) {
			ticksMissed += tick - bot.lastTick - 1;
			double interval = (double)(now - bot.lastTickArrival) / 1e6;
			jitterMilliseconds.push_back(std::fabs(interval - 1000.0 / (double)core().tick_hz));
			if (tick == bot.lastTick + 1) {
				std::pair<float, float> direction = { 0.0f, 0.0f };
				std::map<uint32_t, std::pair<float, float>>::iterator move =
				    bot.moveDirections.upper_bound(lastMoveSequence);
				if (move != bot.moveDirections.begin()) {
					--move;
					direction = unit_dir(move->second.first, move->second.second);
				}
				std::pair<float, float> expected =
				    step_terrain(map, bot.x, bot.y, direction.first, direction.second, layer);
				movement.record(std::fabs(expected.first - reportedX) <= POSITION_TOLERANCE &&
				                std::fabs(expected.second - reportedY) <= POSITION_TOLERANCE);
			}
		}
		// Move acknowledgements: every move up to lastMoveSequence is now in effect.
		for (std::map<uint32_t, int64_t>::iterator sent = bot.moveSentAt.begin();
		     sent != bot.moveSentAt.end() && sent->first <= lastMoveSequence;) {
			latencyMilliseconds.push_back((double)(now - sent->second) / 1e6);
			moveAcks.record(true);
			sent = bot.moveSentAt.erase(sent);
		}
		if (tick > bot.lastTick || bot.lastTick == UINT32_MAX) {
			bot.lastTick = tick;
			bot.lastTickArrival = now;
		}
		bot.x = reportedX;
		bot.y = reportedY;
		bot.layer = layer;
		if (bot.usePending) {
			bot.ticksSinceUse++;
		}
		TickView& view = bot.history[tick % HISTORY];
		if (view.tick != tick) {
			view.seen.clear();
		}
		view.tick = tick;
		view.x = reportedX;
		view.y = reportedY;
		view.layer = layer;
		newestTick = std::max(newestTick, tick);
		firstTickSeen = true;
	}

	void onState(Bot& bot, Rd& reader) {
		uint32_t tick = reader.get<uint32_t>();
		uint16_t count = reader.get<uint16_t>();
		TickView& view = bot.history[tick % HISTORY];
		if (view.tick != tick) {
			view.seen.clear();
			view.tick = tick;
		}
		for (uint16_t index = 0; index < count; index++) {
			uint32_t id = reader.get<uint32_t>();
			float recordX = reader.get<float>();
			float recordY = reader.get<float>();
			reader.get<uint8_t>();
			view.seen[id] = { recordX, recordY };
			maxSeenId = std::max(maxSeenId, id);
			informedFirst.record(bot.informed.count(id) != 0);
		}
	}

	void onFrames(Bot& bot, const uint8_t* data, size_t size, bool reliable, int64_t now) {
		size_t position = 0;
		while (position + 3 <= size) {
			uint16_t length;
			std::memcpy(&length, data + position, 2);
			if (length == 0) {
				break; // zero padding ends an unreliable tail
			}
			if (position + 2 + length > size) {
				frames.record(false);
				return;
			}
			uint8_t opcode = data[position + 2];
			Rd reader{ data + position + 3, (size_t)length - 1 };
			if (opcode == op::S_STATE) {
				onState(bot, reader);
			} else if (opcode == op::S_TICK_END) {
				onTickEnd(bot, reader, now);
			} else if (opcode < op::EXT_FIRST) {
				onReliableFrame(bot, opcode, reader, now);
			}
			if (opcode < op::EXT_FIRST) {
				frames.record(reader.ok);
			}
			(void)reliable;
			position += 2 + length;
		}
	}

	void onDatagram(Bot& bot, const uint8_t* data, size_t size, int64_t now) {
		if (size == 0) {
			return;
		}
		if (data[0] == KIND_CHALLENGE && size >= 17 && !bot.accepted) {
			Buf connect(17, 0);
			connect[0] = KIND_CONNECT;
			std::memcpy(&connect[1], data + 1, 16);
			sendDatagram(bot, connect);
		} else if (data[0] == KIND_ACCEPT && size >= 13 && !bot.accepted) {
			std::memcpy(&bot.session, data + 9, 4);
			bot.accepted = true;
			Buf hello;
			size_t at = begin(hello, op::C_HELLO);
			put_str(hello, "bot" + std::to_string((size_t)(&bot - bots.data())));
			end(hello, at);
			queueFrame(bot, std::move(hello));
			flushData(bot, now);
		} else if (data[0] == KIND_DATA && size >= DATA_HEADER && bot.accepted) {
			uint32_t acknowledged;
			std::memcpy(&acknowledged, data + 5, 4);
			while (!bot.outgoing.empty() && bot.outgoing.front().sequence < acknowledged) {
				bot.outgoing.pop_front();
			}
			uint16_t reliableCount;
			std::memcpy(&reliableCount, data + 19, 2);
			size_t position = DATA_HEADER;
			for (uint16_t index = 0; index < reliableCount && position + 6 <= size; index++) {
				uint32_t sequence;
				uint16_t length;
				std::memcpy(&sequence, data + position, 4);
				std::memcpy(&length, data + position + 4, 2);
				position += 6;
				if (position + length > size) {
					frames.record(false);
					return;
				}
				if (sequence >= bot.receiveNext) {
					bot.outOfOrder[sequence] = Buf(data + position, data + position + length);
				}
				position += length;
			}
			for (std::map<uint32_t, Buf>::iterator next = bot.outOfOrder.find(bot.receiveNext);
			     next != bot.outOfOrder.end();
			     next = bot.outOfOrder.find(bot.receiveNext)) {
				onFrames(bot, next->second.data(), next->second.size(), true, now);
				bot.outOfOrder.erase(next);
				bot.receiveNext++;
			}
			onFrames(bot, data + position, size - position, false, now);
		}
	}

	// Each tick of play: a bot decides, and its reliable messages and ack go out.
	void play(Bot& bot, int64_t now) {
		if (!bot.accepted) {
			if (now - bot.lastHandshakeAt > RESEND_AFTER_NANOSECONDS) {
				sendHello(bot, now);
			}
			return;
		}
		if (bot.welcomed && bot.lastTick != UINT32_MAX) {
			uint32_t tick = bot.lastTick;
			std::uniform_real_distribution<float> unit(0.0f, 1.0f);
			if (bot.role == Role::Stand) {
				if (!bot.usePending && tick >= bot.lastUseTick + core().cooldown_ticks + 1) {
					bot.lastUseSequence = sendUse(bot);
					bot.lastUseSentAt = now;
					bot.lastUseTick = tick;
					bot.ticksSinceUse = 0;
					bot.usePending = true;
				} else if (!bot.usePending && !bot.earlyUsePending && tick >= bot.nextEarlyUseTick &&
				           tick < bot.lastUseTick + core().cooldown_ticks / 2) {
					bot.earlyUseSequence = sendUse(bot);
					bot.earlyUsePending = true;
					bot.nextEarlyUseTick = tick + 600 + (uint32_t)(unit(random) * 600.0f);
				}
			} else if (tick >= bot.nextDecisionTick) {
				float directionX = 0, directionY = 0;
				if (bot.role == Role::Chase) {
					directionX = (float)hotspotX - bot.x;
					directionY = (float)hotspotY - bot.y;
					if (directionX * directionX + directionY * directionY < 60.0f * 60.0f) {
						directionX = directionY = 0;
					}
					bot.nextDecisionTick = tick + 20;
				} else {
					float angle = unit(random) * 6.2831853f;
					directionX = std::cos(angle);
					directionY = std::sin(angle);
					bot.nextDecisionTick = tick + 40 + (uint32_t)(unit(random) * 60.0f);
				}
				sendMove(bot, directionX, directionY, now);
			}
			if (!bot.layerProbePending && tick >= bot.nextLayerProbeTick) {
				size_t cell = TerrainMap::cell_of(bot.x, bot.y);
				for (uint8_t layer = 1; layer < MAX_LAYERS; layer++) {
					if (!map.allowed(cell, layer)) {
						sendLayer(bot, layer);
						bot.layerProbePending = true;
						break;
					}
				}
				bot.nextLayerProbeTick = tick + 600 + (uint32_t)(unit(random) * 600.0f);
			}
		}
		flushData(bot, now);
	}

	// Visibility at one tick, from every bot's true position (its own TICK_END) and every bot's STATE records.
	void evaluateTick(uint32_t tick) {
		std::vector<size_t> present;
		for (size_t index = 0; index < bots.size(); index++) {
			if (bots[index].welcomed && bots[index].history[tick % HISTORY].tick == tick) {
				present.push_back(index);
			}
		}
		for (size_t viewerIndex : present) {
			const Bot& viewer = bots[viewerIndex];
			const TickView& viewerNow = viewer.history[tick % HISTORY];
			for (const std::pair<const uint32_t, std::pair<float, float>>& record : viewerNow.seen) {
				std::unordered_map<uint32_t, size_t>::const_iterator target = botOfPlayer.find(record.first);
				if (target == botOfPlayer.end()) {
					continue;
				}
				const TickView& targetNow = bots[target->second].history[tick % HISTORY];
				if (targetNow.tick != tick) {
					continue;
				}
				double deltaX = (double)targetNow.x - viewerNow.x, deltaY = (double)targetNow.y - viewerNow.y;
				beyond.record(deltaX * deltaX + deltaY * deltaY <= BEYOND_DISTANCE * BEYOND_DISTANCE);
				movement.record(std::fabs(targetNow.x - record.second.first) <= POSITION_TOLERANCE &&
				                std::fabs(targetNow.y - record.second.second) <= POSITION_TOLERANCE);
			}
			for (size_t targetIndex : present) {
				if (targetIndex == viewerIndex) {
					continue;
				}
				const Bot& target = bots[targetIndex];
				// Judged only when both were present and the target stayed in view for the last FAR_EVERY ticks.
				bool steady = true;
				bool nearBoth = true;
				for (uint32_t back = 0; back < FAR_EVERY && steady; back++) {
					uint32_t earlier = tick - back;
					const TickView& viewerThen = viewer.history[earlier % HISTORY];
					const TickView& targetThen = target.history[earlier % HISTORY];
					if (viewerThen.tick != earlier || targetThen.tick != earlier) {
						steady = false;
						break;
					}
					double deltaX = (double)targetThen.x - viewerThen.x, deltaY = (double)targetThen.y - viewerThen.y;
					double distanceSquared = deltaX * deltaX + deltaY * deltaY;
					steady = distanceSquared <= core().aoi * core().aoi;
					if (back < 2 && distanceSquared > core().near_r * core().near_r) {
						nearBoth = false;
					}
				}
				if (!steady) {
					continue;
				}
				if (nearBoth) {
					visibilityNear.record(viewerNow.seen.count(target.playerId) != 0);
				}
				bool seenRecently = false;
				for (uint32_t back = 0; back < FAR_EVERY && !seenRecently; back++) {
					seenRecently = viewer.history[(tick - back) % HISTORY].seen.count(target.playerId) != 0;
				}
				visibilityFar.record(seenRecently);
			}
		}
	}

	void evaluateReadyTicks() {
		// A tick is judged once every bot has had time to receive it (two ticks later), and after FAR_EVERY ticks
		// of history exist.
		if (!firstTickSeen || newestTick < FAR_EVERY + 2) {
			return;
		}
		if (evaluatedThrough == 0) {
			evaluatedThrough = newestTick - 2;
		}
		while (evaluatedThrough + 2 < newestTick) {
			evaluatedThrough++;
			evaluateTick(evaluatedThrough);
		}
	}

	bool report(const Rate& rate, const char* name, bool passed) {
		TraceEvent(passed ? SevInfo : SevWarnAlways, "TidepoolBotCheck")
		    .detail("Check", name)
		    .detail("Passed", rate.passed)
		    .detail("Failed", rate.failed)
		    .detail("Verdict", rate.total() == 0 ? "NotRun" : (passed ? "Pass" : "Fail"));
		return passed && rate.total() != 0;
	}

	bool verdict(size_t target) {
		bool all = true;
		std::vector<double> jitter = jitterMilliseconds;
		std::vector<double> latency = latencyMilliseconds;
		double jitter95 = percentile(jitter, 0.95), jitter99 = percentile(jitter, 0.99);
		double latency95 = percentile(latency, 0.95), latency99 = percentile(latency, 0.99);
		bool jitterOk = !jitter.empty() && jitter95 < JITTER_P95_MILLISECONDS && jitter99 < JITTER_P99_MILLISECONDS;
		bool latencyOk =
		    !latency.empty() && latency95 < LATENCY_P95_MILLISECONDS && latency99 < LATENCY_P99_MILLISECONDS;
		double missedShare = ticksReceived == 0 ? 1.0 : (double)ticksMissed / (double)(ticksReceived + ticksMissed);
		TraceEvent(jitterOk ? SevInfo : SevWarnAlways, "TidepoolBotTiming")
		    .detail("JitterP95Milliseconds", jitter95)
		    .detail("JitterP99Milliseconds", jitter99)
		    .detail("LatencyP95Milliseconds", latency95)
		    .detail("LatencyP99Milliseconds", latency99)
		    .detail("TicksReceived", ticksReceived)
		    .detail("TicksMissed", ticksMissed)
		    .detail("Verdict", jitterOk && latencyOk ? "Pass" : "Fail");
		all &= jitterOk && latencyOk && missedShare < COVERAGE_MAXIMUM_MISSED;
		all &= report(welcomed,
		              "Welcomed",
		              welcomed.total() >= (uint64_t)((double)target * WELCOMED_MINIMUM) &&
		                  (double)welcomed.passed >= (double)target * WELCOMED_MINIMUM);
		all &= report(movement, "PositionsExact", movement.failedShare() <= EXACT_MAXIMUM_WRONG);
		all &= report(moveAcks, "MovesAcknowledged", moveAcks.failed == 0);
		all &= report(hotspot, "Hotspot", hotspot.failedShare() <= EXACT_MAXIMUM_WRONG);
		all &= report(useResult, "UseAnswered", useResult.failedShare() <= EXACT_MAXIMUM_WRONG);
		all &= report(useBalance, "UseBalance", useBalance.failedShare() <= EXACT_MAXIMUM_WRONG);
		all &= report(earlyUse, "EarlyUseRejected", earlyUse.failedShare() <= EXACT_MAXIMUM_WRONG);
		all &= report(layerProbe, "LayerRejected", layerProbe.failedShare() <= EXACT_MAXIMUM_WRONG);
		all &= report(datagramSize, "DatagramSize", datagramSize.failed == 0);
		all &= report(frames, "FramesWellFormed", frames.failed == 0);
		all &= report(visibilityNear, "VisibilityNear", 1.0 - visibilityNear.failedShare() >= VISIBILITY_MINIMUM);
		all &= report(visibilityFar, "VisibilityFar", 1.0 - visibilityFar.failedShare() >= VISIBILITY_MINIMUM);
		all &= report(beyond, "NobodyBeyond155", beyond.failedShare() <= BEYOND_MAXIMUM);
		all &= report(informedFirst, "InfoBeforePosition", informedFirst.failed == 0);
		// Odds: every outcome's count within ODDS_SIGMA standard deviations of its published weight.
		uint64_t uses = 0;
		for (uint64_t count : outcomeCounts) {
			uses += count;
		}
		bool oddsOk = uses > 0;
		for (size_t outcome = 0; outcome < outcomeCounts.size() && uses > 0; outcome++) {
			double probability = (double)core().outcomes[outcome].weight / (double)core().total_weight();
			double mean = probability * (double)uses;
			double deviation = std::sqrt((double)uses * probability * (1.0 - probability));
			oddsOk &= std::fabs((double)outcomeCounts[outcome] - mean) <= ODDS_SIGMA * deviation;
		}
		TraceEvent(oddsOk ? SevInfo : SevWarnAlways, "TidepoolBotCheck")
		    .detail("Check", "UseOdds")
		    .detail("Uses", uses)
		    .detail("Verdict", oddsOk ? "Pass" : "Fail");
		all &= oddsOk;
		TraceEvent(all ? SevInfo : SevWarnAlways, "TidepoolBotVerdict").detail("Conformant", all);
		// RZ.2 relay: the highest entity id any of this referee's bots saw. Ids are owner-partitioned (proc in the
		// high 8 bits), so a value >= 2^24 is a peer copy's entity seen as a relay ghost -- the cross-copy sighting.
		TraceEvent("TidepoolBotSeen").detail("MaxSeenId", maxSeenId).detail("ForeignSeen", maxSeenId >= (1u << 24));
		return all;
	}
};

Future<Void>
runBots(Referee* referee, std::string host, int port, int portCount, size_t count, double seconds, bool* passed) {
	int64_t start = monotonicNanoseconds();
	std::uniform_real_distribution<double> unit(0.0, 1.0);
	referee->bots.resize(count);
	for (size_t index = 0; index < count; index++) {
		Bot& bot = referee->bots[index];
		bot.socketDescriptor = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons((uint16_t)(port + (int)(index % (size_t)portCount)));
		inet_pton(AF_INET, host.c_str(), &address.sin_addr);
		connect(bot.socketDescriptor, (sockaddr*)&address, sizeof address);
		double roll = unit(referee->random);
		bot.role = roll < 0.4 ? Role::Wander : (roll < 0.8 ? Role::Chase : Role::Stand);
		bot.nonce = referee->random();
		bot.helloSentAt = monotonicNanoseconds();
		bot.nextEarlyUseTick = (uint32_t)(unit(referee->random) * 400.0);
		bot.nextLayerProbeTick = (uint32_t)(unit(referee->random) * 400.0);
		referee->sendHello(bot, bot.helloSentAt);
	}
	const int64_t tickNanoseconds = 1'000'000'000LL / (int64_t)core().tick_hz;
	int64_t nextPlay = monotonicNanoseconds();
	uint8_t buffer[2048];
	while ((double)(monotonicNanoseconds() - start) / 1e9 < seconds) {
		int64_t now = monotonicNanoseconds();
		for (Bot& bot : referee->bots) {
			for (;;) {
				ssize_t received = recv(bot.socketDescriptor, buffer, sizeof buffer, 0);
				if (received <= 0) {
					break;
				}
				referee->onDatagram(bot, buffer, (size_t)received, now);
			}
		}
		if (now >= nextPlay) {
			for (Bot& bot : referee->bots) {
				referee->play(bot, now);
			}
			nextPlay += tickNanoseconds;
			referee->evaluateReadyTicks();
		}
		co_await delay(0.001);
	}
	*passed = referee->verdict(count);
	g_network->stop();
}

} // namespace

int main(int argc, char** argv) {
	platformInit();
	rlimit fileLimit;
	if (getrlimit(RLIMIT_NOFILE, &fileLimit) == 0 && fileLimit.rlim_cur < fileLimit.rlim_max) {
		fileLimit.rlim_cur = fileLimit.rlim_max;
		setrlimit(RLIMIT_NOFILE, &fileLimit);
	}
	std::string host = argumentValue(argc, argv, "--host", "127.0.0.1");
	int port = std::atoi(argumentValue(argc, argv, "--port", "7000"));
	int portCount = std::atoi(argumentValue(argc, argv, "--ports", "16"));
	size_t count = (size_t)std::atoll(argumentValue(argc, argv, "--count", "200"));
	double seconds = std::atof(argumentValue(argc, argv, "--secs", "120"));
	uint64_t seed = std::strtoull(argumentValue(argc, argv, "--seed", "1"), nullptr, 10);
	std::string dataDirectory = argumentValue(argc, argv, "--data", "data");
	std::string terrainPath = argumentValue(argc, argv, "--terrain", "terrain.txt");
	std::string traceDirectory = argumentValue(argc, argv, "--trace-directory", ".");
	setNetworkOption(FDBNetworkOptions::TRACE_ENABLE, StringRef(traceDirectory));
	setupNetwork();
	// A pure UDP load generator never opens a database, so the NativeAPI trace-init that a DB connection would run
	// never fires; open the trace file directly (as the DB-less FDB tools do) so the referee's TraceEvents are written.
	openTraceFile({}, 10 << 20, 10 << 20, traceDirectory, "tidepool_bot");
	TerrainMap map;
	try {
		load_core(dataDirectory + "/core.json");
		map = terrainPath == "none" ? TerrainMap::open_map() : TerrainMap::load(terrainPath);
	} catch (std::exception& error) {
		TraceEvent(SevError, "TidepoolBotDataLoadFailed").detail("Reason", error.what());
		flushAndExit(2);
	}
	Referee referee(std::move(map), seed);
	bool passed = false;
	TraceEvent("TidepoolBotStart").detail("Count", count).detail("Seconds", seconds).detail("FirstPort", port);
	Future<Void> bots = runBots(&referee, host, port, portCount, count, seconds, &passed);
	runNetwork();
	flushAndExit(passed ? 0 : 1);
}
