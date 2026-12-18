#include "core.hpp"
#include "../json/json.hpp"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>

static Core g_core;

const Core& core() {
	return g_core;
}

static std::string slurp(const std::string& path) {
	std::ifstream f(path, std::ios::binary);
	if (!f)
		throw std::runtime_error(path + ": cannot open");
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

void load_core(const std::string& path) {
	gj::Value v = gj::parse(slurp(path));
	Core c;
	auto& w = v["world"];
	c.size = w["size"].num();
	c.tick_hz = w["tick_hz"].u();
	c.speed = w["speed"].num();
	c.aoi = w["aoi"].num();
	c.aoi_keep = w["aoi_keep"].num();
	c.near_r = w["near"].num();
	c.far_every = w["far_every"].u();
	auto& t = v["terrain"];
	c.cell = t["cell"].num();
	c.grid = (int)t["grid"].u();
	auto& h = v["hotspot"];
	c.every_ticks = h["every_ticks"].u();
	c.radius = h["radius"].num();
	c.margin = h["margin"].num();
	c.max_jump = h["max_jump"].num();
	auto& u = v["use"];
	c.cooldown_ticks = u["cooldown_ticks"].u();
	c.reply_ticks = u["reply_ticks"].u();
	for (auto& o : u["outcomes"].a)
		c.outcomes.push_back({ o["name"].s, o["weight"].u(), o["reward"].u64() });
	g_core = c;
}

size_t Core::roll(double u) const {
	double total = (double)total_weight(), acc = 0;
	for (size_t i = 0; i < outcomes.size(); i++) {
		acc += (double)outcomes[i].weight / total;
		if (u < acc)
			return i;
	}
	return outcomes.size() - 1;
}

TerrainMap TerrainMap::open_map() {
	TerrainMap m;
	m.grid = core().grid;
	m.cells.assign((size_t)m.grid * m.grid, 1);
	return m;
}

static int hexval(char ch) {
	if (ch >= '0' && ch <= '9')
		return ch - '0';
	if (ch >= 'a' && ch <= 'f')
		return ch - 'a' + 10;
	if (ch >= 'A' && ch <= 'F')
		return ch - 'A' + 10;
	return -1;
}

TerrainMap TerrainMap::load(const std::string& path) {
	std::string text = slurp(path);
	std::vector<std::string> lines;
	std::stringstream ss(text);
	for (std::string l; std::getline(ss, l);) {
		if (!l.empty() && l.back() == '\r')
			l.pop_back();
		lines.push_back(l);
	}
	while (!lines.empty() && lines.back().empty())
		lines.pop_back();
	uint8_t free = 0xF;
	int hot = -1;
	while (!lines.empty()) {
		std::stringstream ls(lines.front());
		std::string key, val, extra;
		ls >> key >> val >> extra;
		if ((key != "free" && key != "hotspot") || val.empty() || !extra.empty())
			break;
		int m = val.size() == 1 ? hexval(val[0]) : -1;
		if (m <= 0)
			throw std::runtime_error(path + ": bad header line " + lines.front());
		if (key == "free")
			free = (uint8_t)m;
		else
			hot = m;
		lines.erase(lines.begin());
	}
	TerrainMap m;
	m.grid = core().grid;
	if ((int)lines.size() != m.grid)
		throw std::runtime_error(path + ": expected " + std::to_string(m.grid) + " lines");
	m.cells.reserve((size_t)m.grid * m.grid);
	uint8_t all = 0;
	bool open = true;
	for (auto& l : lines) {
		if ((int)l.size() != m.grid)
			throw std::runtime_error(path + ": a line has the wrong length");
		for (char ch : l) {
			int d = hexval(ch);
			if (d < 0)
				throw std::runtime_error(path + ": not a hex digit");
			m.cells.push_back((uint8_t)d);
			all |= (uint8_t)d;
			open &= d == 1;
		}
	}
	uint8_t layers = 0;
	while (all >> layers)
		layers++;
	m.layers = std::max<uint8_t>(layers, 1);
	m.open = open;
	m.free = free;
	m.hot = hot < 0 ? free : (uint8_t)hot;
	return m;
}

size_t TerrainMap::cell_of(float x, float y) {
	const Core& c = core();
	float cs = (float)c.cell, hi = (float)(c.grid - 1);
	size_t cx = (size_t)std::clamp(std::floor(x / cs), 0.0f, hi);
	size_t cy = (size_t)std::clamp(std::floor(y / cs), 0.0f, hi);
	return cy * (size_t)c.grid + cx;
}

bool TerrainMap::hot_at(double x, double y) const {
	double cs = core().cell;
	int64_t g = grid;
	auto cl = [&](double v) { return std::clamp((int64_t)std::floor(v / cs), (int64_t)0, g - 1); };
	return is_hot((size_t)(cl(y) * g + cl(x)));
}

std::pair<double, double> TerrainMap::snap_hotspot(double x, double y) const {
	double cs = core().cell;
	int64_t g = grid;
	auto cl = [&](double v) { return std::clamp((int64_t)std::floor(v / cs), (int64_t)0, g - 1); };
	int64_t c0 = cl(x), r0 = cl(y);
	if (is_hot((size_t)(r0 * g + c0)))
		return { x, y };
	bool have = false;
	double bd = 0;
	size_t bi = 0;
	for (int64_t ring = 1; ring < g; ring++) {
		if (have && ((double)ring - 0.5) * cs > bd)
			break;
		for (int64_t r = std::max<int64_t>(r0 - ring, 0); r <= std::min(r0 + ring, g - 1); r++)
			for (int64_t c = std::max<int64_t>(c0 - ring, 0); c <= std::min(c0 + ring, g - 1); c++) {
				if (std::llabs(r - r0) != ring && std::llabs(c - c0) != ring)
					continue;
				size_t i = (size_t)(r * g + c);
				if (!is_hot(i))
					continue;
				double cx = ((double)c + 0.5) * cs, cy = ((double)r + 0.5) * cs;
				double d = std::sqrt(std::pow(cx - x, 2) + std::pow(cy - y, 2));
				if (!have || d < bd || (d == bd && i < bi))
					have = true, bd = d, bi = i;
			}
	}
	if (!have)
		return { x, y };
	return { ((double)((int64_t)bi % g) + 0.5) * cs, ((double)((int64_t)bi / g) + 0.5) * cs };
}

std::pair<float, float> step_pos(float x, float y, float dx, float dy) {
	const Core& c = core();
	float s = (float)c.step(), size = (float)c.size;
	return { std::clamp(x + dx * s, 0.0f, size), std::clamp(y + dy * s, 0.0f, size) };
}

std::pair<float, float> step_terrain(const TerrainMap& m, float x, float y, float dx, float dy, uint8_t layer) {
	auto [tx, ty] = step_pos(x, y, dx, dy);
	if (m.allowed_at(tx, ty, layer))
		return { tx, ty };
	const Core& c = core();
	float s = (float)c.step(), size = (float)c.size;
	if (dx != 0.0f) {
		float sx = std::clamp(x + dx * s, 0.0f, size);
		if (m.allowed_at(sx, y, layer))
			return { sx, y };
	}
	if (dy != 0.0f) {
		float sy = std::clamp(y + dy * s, 0.0f, size);
		if (m.allowed_at(x, sy, layer))
			return { x, sy };
	}
	return { x, y };
}

std::pair<float, float> unit_dir(float dx, float dy) {
	float len = std::sqrt(dx * dx + dy * dy);
	if (len > 1e-6f && std::isfinite(len))
		return { dx / len, dy / len };
	return { 0.0f, 0.0f };
}

constexpr uint32_t HOTSPOT_TRIES = 1000;

HotspotPath::HotspotPath(uint64_t seed, const TerrainMap& m) : rng{ seed } {
	const Core& c = core();
	for (uint32_t i = 0; i < HOTSPOT_TRIES; i++) {
		double u = rng.f64(), v = rng.f64();
		x = c.margin + (c.size - 2.0 * c.margin) * u;
		y = c.margin + (c.size - 2.0 * c.margin) * v;
		if (m.hot_at(x, y))
			return;
	}
	std::tie(x, y) = m.snap_hotspot(x, y);
}

void HotspotPath::advance(const TerrainMap& m) {
	const Core& c = core();
	double lo = c.margin, hi = c.size - c.margin, span = hi - lo;
	auto reflect = [&](double v) {
		double t = std::fmod(v - lo, 2.0 * span);
		if (t < 0)
			t += 2.0 * span;
		if (t > span)
			t = 2.0 * span - t;
		return lo + t;
	};
	double x0 = x, y0 = y;
	k++;
	for (uint32_t i = 0; i < HOTSPOT_TRIES; i++) {
		double a = 2.0 * M_PI * rng.f64();
		x = reflect(x0 + std::cos(a) * c.max_jump);
		y = reflect(y0 + std::sin(a) * c.max_jump);
		if (m.hot_at(x, y))
			return;
	}
	std::tie(x, y) = m.snap_hotspot(x, y);
}
