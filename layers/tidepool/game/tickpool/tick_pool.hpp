// A tidepool-fire process is one thread: the game's data-parallel loops run in order on it. Parallelism comes
// from more processes sharing the world through FoundationDB (RFD66606-6010), never from threads.
#pragma once
#include <cstddef>
#include <functional>

class TickPool {
public:
	explicit TickPool(int) {}
	int threads() const { return 1; }
	void parallel_for(size_t n, const std::function<void(size_t, size_t, int)>& fn) {
		if (n != 0)
			fn(0, n, 0);
	}
};
