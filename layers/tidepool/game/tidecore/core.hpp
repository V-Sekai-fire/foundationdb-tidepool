// The core contract (the challenge's docs/CORE.md): numbers from data/core.json,
// splitmix64, the terrain map, exact f32 movement and the seeded hotspot path.
// A port of Tidepool's crates/common core.rs, rng.rs and map.rs.
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct SplitMix64 {
	uint64_t s;
	uint64_t next() {
		s += 0x9E3779B97F4A7C15ull;
		uint64_t z = s;
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
		return z ^ (z >> 31);
	}
	double f64() { return (double)(next() >> 11) * (1.0 / (double)(1ull << 53)); }
	uint32_t below(uint32_t n) { return (uint32_t)(((next() >> 32) * (uint64_t)n) >> 32); }
};

struct Outcome {
	std::string name;
	uint32_t weight;
	uint64_t reward;
};

struct Core {
	double size, speed, aoi, aoi_keep, near_r;
	uint32_t tick_hz, far_every;
	double cell;
	int grid;
	uint32_t every_ticks;
	double radius, margin, max_jump;
	uint32_t cooldown_ticks, reply_ticks;
	std::vector<Outcome> outcomes;
	double step() const { return speed / (double)tick_hz; }
	uint32_t total_weight() const {
		uint32_t t = 0;
		for (auto& o : outcomes)
			t += o.weight;
		return t;
	}
	size_t roll(double u) const;
};

// Loaded once at start from data/core.json.
const Core& core();
void load_core(const std::string& path);

constexpr uint8_t MAX_LAYERS = 4;

struct TerrainMap {
	std::vector<uint8_t> cells;
	int grid = 400;
	uint8_t layers = 1, free = 0xF, hot = 0xF;
	bool open = true;

	static TerrainMap open_map();
	static TerrainMap load(const std::string& path); // throws on a bad file
	static size_t cell_of(float x, float y);
	bool is_free(uint8_t layer) const { return layer < MAX_LAYERS && ((free >> layer) & 1); }
	bool is_hot(size_t cell) const { return (cells[cell] & hot) != 0; }
	bool hot_at(double x, double y) const;
	std::pair<double, double> snap_hotspot(double x, double y) const;
	bool allowed(size_t cell, uint8_t layer) const { return layer < MAX_LAYERS && ((cells[cell] >> layer) & 1); }
	bool allowed_at(float x, float y, uint8_t layer) const { return allowed(cell_of(x, y), layer); }
};

std::pair<float, float> step_pos(float x, float y, float dx, float dy);
std::pair<float, float> step_terrain(const TerrainMap& m, float x, float y, float dx, float dy, uint8_t layer);
std::pair<float, float> unit_dir(float dx, float dy);

struct HotspotPath {
	SplitMix64 rng;
	uint64_t k = 0;
	double x = 0, y = 0;
	HotspotPath(uint64_t seed, const TerrainMap& m);
	void advance(const TerrainMap& m);
	void seek(uint64_t k2, const TerrainMap& m) {
		while (k < k2)
			advance(m);
	}
};
