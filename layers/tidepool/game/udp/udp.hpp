// The UDP transport, server side (the challenge's docs/PROTOCOL.md "UDP transport"):
// stateless cookie handshake, DATA datagrams with a reliable lane (numbered,
// resent until acked, in order) and an unreliable lane (STATE, TICK_END), tick
// segments padded for UDP GSO. A port of Tidepool's crates/server/src/udp.rs,
// on one thread with epoll over the 16 sockets.
#pragma once
#include "../wire/proto.hpp"
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <netinet/in.h>
#include <unordered_map>
#include <vector>

constexpr size_t DGRAM_MAX = 1400, REL_MAX = 1300, DATA_HDR = 21, NSEG_AT = 18, REL_HDR = 6, HELLO_MIN = 32;
constexpr size_t MAX_BACKLOG = 512 << 10, MAX_BYTES_PER_TICK = 256 << 10;
constexpr uint32_t MAX_MSGS_PER_TICK = 256;

using Shared = std::shared_ptr<const Buf>;

struct RelOut {
	uint32_t seq;
	Shared shared; // a broadcast chunk, or
	Buf own; // this player's frames
	uint32_t sent_tick;
	const Buf& bytes() const { return shared ? *shared : own; }
};

struct Session {
	uint32_t id, conn;
	sockaddr_in6 addr; // dual-stack: IPv4 clients arrive v4-mapped
	int sock;
	uint64_t nonce, key;
	int64_t last_rx;
	uint32_t msgs = 0;
	size_t bytes = 0;
	uint64_t counted = 0; // the tick_flush generation msgs and bytes belong to (reset when it is stale)
	bool kill = false;
	std::deque<RelOut> out;
	uint32_t next_seq = 1, recv_next = 1;
	size_t out_bytes = 0;
	std::map<uint32_t, Buf> ooo;
};

struct NetHandler {
	virtual void on_open(Session* s) = 0;
	virtual bool on_msg(Session* s, const CMsg& m) = 0; // false = drop the client
	virtual void on_close(Session* s) = 0;
	virtual ~NetHandler() = default;
};

struct NetStats {
	std::atomic<uint64_t> bytes_in{ 0 }, bytes_out{ 0 }, accepted{ 0 }, closed{ 0 }, slow_kicks{ 0 }, tx_drops{ 0 };
	// STATE records packed for sending (13 bytes each): the tick inventory's unit, a record delivered
	std::atomic<uint64_t> state_records{ 0 };
	// datagrams sent (a GSO message counts its segments): bytes_out less 13 a record, over this, is a datagram's other
	// bytes
	std::atomic<uint64_t> dgrams_out{ 0 };
};

// One fan-out thread's send queues (sendmmsg batches per socket) and buffers.
struct Out {
	int sock;
	sockaddr_in6 addr; // dual-stack: IPv4 clients arrive v4-mapped
	Buf buf;
	size_t segs;
};
struct Tx {
	std::vector<std::vector<Out>> queues;
	std::vector<Buf> pool;
};

class Udp {
public:
	bool start(const char* bind, uint16_t port, int nports);
	// Receive and handle datagrams until the monotonic clock reaches deadline_ns.
	void poll_until(int64_t deadline_ns, NetHandler& h);
	// One tick's send to one session: queue events, broadcast chunks and rel
	// frames on the reliable lane, then pack resends + unrel into datagrams.
	// Safe from several threads at once for different sessions, each with its own Tx.
	uint64_t send_tick(Tx& tx,
	                   Session* s,
	                   const Buf& events,
	                   const std::vector<Shared>& bcast,
	                   const Buf& rel,
	                   const Buf& unrel,
	                   uint32_t tick);
	void flush(Tx& tx);
	void tick_flush(); // per-tick rate counters
	void sweep(NetHandler& h); // idle timeouts and killed sessions
	NetStats stats;
	static std::vector<Shared> chunk_broadcast(const Buf& b);
	static int64_t now_ns();

private:
	std::vector<int> socks_;
	int ep_ = -1;
	uint64_t secret_[2];
	int64_t t0_;
	uint32_t next_conn_ = 1;
	std::unordered_map<uint64_t, std::unique_ptr<Session>> sessions_;
	std::atomic<bool> gso_{ true };
	int64_t last_sweep_ = 0;
	uint64_t flush_gen_ =
	    1; // tick_flush's generation: a session's per-tick counters are reset when first used in a new one

	uint64_t cookie(const sockaddr_in6& a, uint64_t nonce, uint64_t epoch) const;
	uint64_t epoch() const { return (uint64_t)((now_ns() - t0_) / 1000000000LL / 10); }
	void on_datagram(int si, const uint8_t* d, size_t n, const sockaddr_in6& from, NetHandler& h);
	void close(uint64_t key, bool bye, NetHandler& h);
	void reply(int si, const sockaddr_in6& to, const uint8_t* d, size_t n);
	bool deliver(Session* s, const uint8_t* body, size_t n, NetHandler& h);
	void push(Tx& tx, Out&& o);
	void flush_one(Tx& tx, size_t si);
	void send_batch(size_t si, std::vector<Out>& q);
	static Buf take_buf(Tx& tx);
};
