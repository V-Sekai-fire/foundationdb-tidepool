// The 2D port of contract-spatial-oracle's Morton-radix nested-set BVH (predictive_bvh.h, pbvh_internal): a
// radix tree over the players sorted by Morton cell code. Each node is a contiguous run [offset, offset + span)
// of the sorted players and carries the union AABB of their positions; an AABB query takes a node whose box is
// inside, skips one whose box is disjoint and splits the rest, so it returns runs of sorted players (tools/aoi:
// "the radix tree from sorted codes, bottom-up node boxes, the box query that takes, skips or splits a node").
// Why a run is a prefix: contract-spatial-oracle's morton_prefix_is_the_octree_cell (Shared/Types.lean) and
// hidama-fdb's code_in_prefix (PositionalKey.lean), in 3D; tools/morton2d_gates.cpp checks the 2D form.
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

// 2D Morton code: x in the even bits, y in the odd (16 bits an axis). The functions are generated from Lean
// (server/lean/GarrisonMorton.lean through Trust-Lean's proved printer, morton2d_gen.c), where they are proved
// to compute the specification and to decode what they encode for every 16-bit cell.
extern "C" {
#include "morton2d_gen.h"
}
inline void morton2d_inverse(uint32_t m, uint32_t& x, uint32_t& y) {
	x = morton2d_x(m), y = morton2d_y(m);
}

struct MortonTree {
	struct Node {
		float x0, y0, x1, y1; // union of the positions in the run
		uint32_t offset, span; // the run of sorted players
		uint32_t skip; // pre-order index after this subtree
		uint32_t leaf; // 1: no children (a run of one code, or at most LEAF players)
	};
	static constexpr uint32_t LEAF = 8;
	std::vector<Node> nodes;

	// code(j): the Morton cell code of sorted player j (non-decreasing in j); x[j], y[j]: its position.
	template <typename Code>
	void build(uint32_t n, Code code, const float* x, const float* y) {
		nodes.clear();
		if (n == 0)
			return;
		struct Frame {
			uint32_t lo, hi, node;
			bool done;
		};
		std::vector<Frame> st;
		st.push_back({ 0, n, 0, false });
		while (!st.empty()) {
			Frame f = st.back();
			st.pop_back();
			if (f.done) { // post-order: the box from the children (pre-order: they follow this node)
				Node& nd = nodes[f.node];
				if (!nd.leaf) {
					const Node &l = nodes[f.node + 1], &r = nodes[l.skip];
					nd.x0 = std::min(l.x0, r.x0), nd.y0 = std::min(l.y0, r.y0);
					nd.x1 = std::max(l.x1, r.x1), nd.y1 = std::max(l.y1, r.y1);
				}
				nd.skip = (uint32_t)nodes.size();
				continue;
			}
			uint32_t id = (uint32_t)nodes.size();
			nodes.push_back({ 0, 0, 0, 0, f.lo, f.hi - f.lo, 0, 0 });
			uint32_t a = code(f.lo), b = code(f.hi - 1);
			if (a == b || f.hi - f.lo <= LEAF) {
				Node& nd = nodes[id];
				nd.leaf = 1;
				nd.x0 = nd.x1 = x[f.lo], nd.y0 = nd.y1 = y[f.lo];
				for (uint32_t j = f.lo + 1; j < f.hi; j++) {
					nd.x0 = std::min(nd.x0, x[j]), nd.x1 = std::max(nd.x1, x[j]);
					nd.y0 = std::min(nd.y0, y[j]), nd.y1 = std::max(nd.y1, y[j]);
				}
				nd.skip = id + 1;
				continue;
			}
			// split at the highest bit where the run's codes differ: the left child has it clear
			uint32_t bit = 31u - (uint32_t)__builtin_clz(a ^ b);
			uint32_t lo = f.lo, hi = f.hi - 1; // first index with the bit set, by binary search
			while (lo < hi) {
				uint32_t mid = lo + (hi - lo) / 2;
				if ((code(mid) >> bit) & 1u)
					hi = mid;
				else
					lo = mid + 1;
			}
			st.push_back({ f.lo, f.hi, id, true }); // after both children
			st.push_back({ lo, f.hi, 0, false }); // right, built second
			st.push_back({ f.lo, lo, 0, false }); // left, built first: it follows this node in pre-order
		}
	}

	// Every run of players whose node box meets [x0, x1] x [y0, y1]: take inside, skip disjoint, split the rest.
	// Leaves are taken whole (the caller filters by exact distance). Adjacent runs come out merged.
	template <typename Emit>
	void query(float x0, float y0, float x1, float y1, Emit emit) const {
		uint32_t i = 0, end = (uint32_t)nodes.size();
		uint32_t ra = 0, rb = 0; // the pending run
		auto take = [&](uint32_t a, uint32_t b) {
			if (rb == a && rb > ra)
				rb = b;
			else {
				if (rb > ra)
					emit(ra, rb);
				ra = a, rb = b;
			}
		};
		while (i < end) {
			const Node& nd = nodes[i];
			if (nd.x1 < x0 || nd.x0 > x1 || nd.y1 < y0 || nd.y0 > y1) { // disjoint: skip the subtree
				i = nd.skip;
				continue;
			}
			if (nd.leaf || (nd.x0 >= x0 && nd.x1 <= x1 && nd.y0 >= y0 && nd.y1 <= y1)) { // inside, or a leaf
				take(nd.offset, nd.offset + nd.span);
				i = nd.skip;
				continue;
			}
			i++; // split: descend into the children (pre-order)
		}
		if (rb > ra)
			emit(ra, rb);
	}
};
