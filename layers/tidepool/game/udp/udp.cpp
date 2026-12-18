#include "udp.hpp"
#include "flow/Trace.h"
#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <netinet/udp.h>
#include <random>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif

constexpr uint8_t K_HELLO = 1, K_CHALLENGE = 2, K_CONNECT = 3, K_ACCEPT = 4, K_DATA = 5, K_BYE = 6;
constexpr uint32_t RESEND_TICKS = 5, NEVER = UINT32_MAX;
constexpr int64_t IDLE_TIMEOUT_NS = 5'000'000'000LL;
constexpr int SOCK_BUF = 32 << 20;
constexpr size_t BATCH = 32, MAX_SEGS = 40;

bool utf8_valid(const std::string& s) {
	const unsigned char *p = (const unsigned char*)s.data(), *e = p + s.size();
	while (p < e) {
		unsigned c = *p++;
		int n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
		if (n < 0 || e - p < n)
			return false;
		unsigned cp = n == 0 ? c : n == 1 ? (c & 0x1F) : n == 2 ? (c & 0x0F) : (c & 0x07);
		for (int i = 0; i < n; i++) {
			if ((*p >> 6) != 2)
				return false;
			cp = (cp << 6) | (*p++ & 0x3F);
		}
		if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) || cp > 0x10FFFF ||
		    (cp >= 0xD800 && cp <= 0xDFFF))
			return false;
	}
	return true;
}

int64_t Udp::now_ns() {
	timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

static uint64_t mix(uint64_t z) {
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	return z ^ (z >> 31);
}

// The sockets are dual-stack (AF_INET6, IPV6_V6ONLY off): an IPv4 client's
// address arrives v4-mapped (::ffff:a.b.c.d) and keys exactly as before.
static bool v4_mapped(const sockaddr_in6& a) {
	return IN6_IS_ADDR_V4MAPPED(&a.sin6_addr);
}
static uint32_t v4_of(const sockaddr_in6& a) { // network byte order
	uint32_t x;
	std::memcpy(&x, a.sin6_addr.s6_addr + 12, 4);
	return x;
}

// IPv4: socket, address and port, exact. IPv6: bit 63 set and a 63-bit hash
// of socket, address and port (a collision would only reconnect a client).
static uint64_t addr_key(int si, const sockaddr_in6& a) {
	if (v4_mapped(a))
		return ((uint64_t)si << 48) | ((uint64_t)ntohl(v4_of(a)) << 16) | ntohs(a.sin6_port);
	uint64_t w[2];
	std::memcpy(w, a.sin6_addr.s6_addr, 16);
	return (1ull << 63) | (mix(w[0] ^ mix(w[1] ^ ((uint64_t)a.sin6_port << 8) ^ (uint64_t)si)) >> 1);
}

uint64_t Udp::cookie(const sockaddr_in6& a, uint64_t nonce, uint64_t ep) const {
	uint64_t h = secret_[0];
	if (v4_mapped(a))
		h = mix(h ^ ((uint64_t)v4_of(a) << 16 | a.sin6_port));
	else {
		uint64_t w[2];
		std::memcpy(w, a.sin6_addr.s6_addr, 16);
		h = mix(mix(h ^ w[0]) ^ w[1] ^ a.sin6_port);
	}
	h = mix(h ^ nonce ^ secret_[1]);
	return mix(h ^ ep);
}

bool Udp::start(const char* bind, uint16_t port, int nports) {
	std::random_device rd;
	secret_[0] = ((uint64_t)rd() << 32) | rd();
	secret_[1] = ((uint64_t)rd() << 32) | rd();
	t0_ = now_ns();
	ep_ = epoll_create1(0);
	for (int i = 0; i < nports; i++) {
		int s = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0);
		if (s < 0)
			return false;
		int v6only = 0; // IPv4 and IPv6 on one socket
		setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof v6only);
		sockaddr_in6 a{};
		a.sin6_family = AF_INET6;
		a.sin6_port = htons((uint16_t)(port + i));
		in_addr v4{};
		if (inet_pton(AF_INET, bind, &v4) == 1) {
			if (v4.s_addr == htonl(INADDR_ANY))
				a.sin6_addr = in6addr_any;
			else { // v4-mapped
				a.sin6_addr.s6_addr[10] = a.sin6_addr.s6_addr[11] = 0xff;
				std::memcpy(a.sin6_addr.s6_addr + 12, &v4, 4);
			}
		} else if (inet_pton(AF_INET6, bind, &a.sin6_addr) != 1) {
			TraceEvent(SevError, "TidepoolUdpBadBindAddress").detail("Address", bind);
			return false;
		}
		if (::bind(s, (sockaddr*)&a, sizeof a) < 0) {
			perror("bind");
			return false;
		}
		setsockopt(s, SOL_SOCKET, SO_SNDBUF, &SOCK_BUF, sizeof SOCK_BUF);
		setsockopt(s, SOL_SOCKET, SO_RCVBUF, &SOCK_BUF, sizeof SOCK_BUF);
		int df = IP_PMTUDISC_DO, df6 = IPV6_PMTUDISC_DO; // never fragment, on either family
		setsockopt(s, IPPROTO_IP, IP_MTU_DISCOVER, &df, sizeof df);
		setsockopt(s, IPPROTO_IPV6, IPV6_MTU_DISCOVER, &df6, sizeof df6);
		epoll_event ev{};
		ev.events = EPOLLIN;
		ev.data.u32 = (uint32_t)i;
		epoll_ctl(ep_, EPOLL_CTL_ADD, s, &ev);
		socks_.push_back(s);
	}
	return true;
}

void Udp::reply(int si, const sockaddr_in6& to, const uint8_t* d, size_t n) {
	sendto(socks_[si], d, n, 0, (const sockaddr*)&to, sizeof to);
}

void Udp::poll_until(int64_t deadline_ns, NetHandler& h) {
	static uint8_t bufs[64][2048];
	static mmsghdr msgs[64];
	static iovec iov[64];
	static sockaddr_in6 from[64];
	epoll_event evs[32];
	for (;;) {
		int64_t now = now_ns();
		if (now - last_sweep_ >= 50'000'000LL) {
			last_sweep_ = now;
			sweep(h);
		}
		// A late tick still drains every ready socket once (a zero wait) before it returns: returning first
		// starves the receive while the server runs behind, the socket buffers overflow, every session's
		// last_rx goes stale and all of them time out together (round 3, seed 19), and a USE waits unread
		// (the late USE answers).
		bool late = now >= deadline_ns;
		int ms = late ? 0 : (int)((deadline_ns - now + 999'999) / 1'000'000);
		if (ms > 20)
			ms = 20;
		int k = epoll_wait(ep_, evs, 32, ms);
		for (int e = 0; e < k; e++) {
			int si = (int)evs[e].data.u32;
			for (;;) {
				for (int i = 0; i < 64; i++) {
					iov[i] = { bufs[i], sizeof bufs[i] };
					msgs[i].msg_hdr = {};
					msgs[i].msg_hdr.msg_name = &from[i];
					msgs[i].msg_hdr.msg_namelen = sizeof from[i];
					msgs[i].msg_hdr.msg_iov = &iov[i];
					msgs[i].msg_hdr.msg_iovlen = 1;
				}
				int r = recvmmsg(socks_[si], msgs, 64, MSG_DONTWAIT, nullptr);
				if (r <= 0) {
					if (r < 0 && errno == EINTR)
						continue;
					break;
				}
				for (int i = 0; i < r; i++) {
					stats.bytes_in += msgs[i].msg_len;
					on_datagram(si, bufs[i], msgs[i].msg_len, from[i], h);
				}
				if (r < 64)
					break;
			}
		}
		if (late)
			return;
	}
}

void Udp::close(uint64_t key, bool bye, NetHandler& h) {
	auto it = sessions_.find(key);
	if (it == sessions_.end())
		return;
	Session* s = it->second.get();
	if (bye) {
		uint8_t d[5] = { K_BYE };
		std::memcpy(d + 1, &s->id, 4);
		reply(s->sock, s->addr, d, 5);
	}
	s->kill = true;
	h.on_close(s);
	stats.closed++;
	sessions_.erase(it);
}

void Udp::sweep(NetHandler& h) {
	int64_t now = now_ns();
	std::vector<uint64_t> dead;
	for (auto& [k, s] : sessions_)
		if (s->kill || now - s->last_rx > IDLE_TIMEOUT_NS)
			dead.push_back(k);
	for (uint64_t k : dead)
		close(k, true, h);
}

void Udp::tick_flush() {
	flush_gen_++; // O(1): each session resets its counters when it next receives (a walk over every session was serial)
}

static uint64_t u64at(const uint8_t* d) {
	uint64_t v;
	std::memcpy(&v, d, 8);
	return v;
}
static uint32_t u32at(const uint8_t* d) {
	uint32_t v;
	std::memcpy(&v, d, 4);
	return v;
}

bool Udp::deliver(Session* s, const uint8_t* body, size_t n, NetHandler& h) {
	size_t p = 0;
	CMsg m;
	while (n - p >= 2) {
		uint16_t len;
		std::memcpy(&len, body + p, 2);
		if (len == 0)
			return false;
		if (n - p - 2 < len)
			break;
		uint8_t opc = body[p + 2];
		if (!parse_client(opc, body + p + 3, len - 1, m))
			return false;
		s->msgs++;
		if (m.kind != 0 && !h.on_msg(s, m))
			return false;
		p += 2 + (size_t)len;
	}
	return p == n;
}

void Udp::on_datagram(int si, const uint8_t* d, size_t n, const sockaddr_in6& from, NetHandler& h) {
	if (n == 0)
		return;
	uint64_t key = addr_key(si, from);
	switch (d[0]) {
	case K_HELLO: {
		if (n < HELLO_MIN)
			return;
		uint64_t nonce = u64at(d + 1), c = cookie(from, nonce, epoch());
		uint8_t r[17] = { K_CHALLENGE };
		std::memcpy(r + 1, &nonce, 8);
		std::memcpy(r + 9, &c, 8);
		reply(si, from, r, 17);
		return;
	}
	case K_CONNECT: {
		if (n < 17)
			return;
		uint64_t nonce = u64at(d + 1), c = u64at(d + 9), e = epoch();
		if (c != cookie(from, nonce, e) && c != cookie(from, nonce, e - 1))
			return;
		auto it = sessions_.find(key);
		if (it != sessions_.end()) {
			if (it->second->nonce == nonce) {
				uint8_t r[13] = { K_ACCEPT };
				std::memcpy(r + 1, &nonce, 8);
				std::memcpy(r + 9, &it->second->id, 4);
				reply(si, from, r, 13);
				return;
			}
			close(key, false, h); // a new connection from the same address
		}
		auto s = std::make_unique<Session>();
		s->id = (uint32_t)cookie(from, nonce, UINT64_MAX) | 1;
		s->conn = next_conn_++;
		s->addr = from;
		s->sock = si;
		s->nonce = nonce;
		s->key = key;
		s->last_rx = now_ns();
		Session* sp = s.get();
		sessions_[key] = std::move(s);
		stats.accepted++;
		h.on_open(sp);
		uint8_t r[13] = { K_ACCEPT };
		std::memcpy(r + 1, &nonce, 8);
		std::memcpy(r + 9, &sp->id, 4);
		reply(si, from, r, 13);
		return;
	}
	case K_DATA: {
		if (n < DATA_HDR)
			return;
		auto it = sessions_.find(key);
		if (it == sessions_.end())
			return;
		Session* s = it->second.get();
		if (u32at(d + 1) != s->id)
			return;
		// parse the reliable messages first (a malformed datagram is ignored whole)
		uint32_t ack = u32at(d + 5);
		uint16_t nrel;
		std::memcpy(&nrel, d + 19, 2);
		struct R {
			uint32_t seq;
			const uint8_t* b;
			size_t n;
		};
		R rel[128];
		size_t p = DATA_HDR, k = 0;
		for (uint16_t i = 0; i < nrel; i++) {
			if (n < p + REL_HDR)
				return;
			uint32_t seq = u32at(d + p);
			uint16_t len;
			std::memcpy(&len, d + p + 4, 2);
			p += REL_HDR;
			if (n < p + len)
				return;
			if (k < 128)
				rel[k++] = { seq, d + p, len };
			p += len;
		}
		s->last_rx = now_ns();
		if (s->counted != flush_gen_)
			s->counted = flush_gen_, s->msgs = 0, s->bytes = 0;
		s->bytes += n;
		bool ok = s->bytes <= MAX_BYTES_PER_TICK;
		while (!s->out.empty() && s->out.front().seq < ack) {
			s->out_bytes -= s->out.front().bytes().size();
			s->out.pop_front();
		}
		for (size_t i = 0; i < k && ok; i++) {
			if (rel[i].seq < s->recv_next)
				continue;
			if (rel[i].seq > s->recv_next) {
				if (s->ooo.size() < 64)
					s->ooo.emplace(rel[i].seq, Buf(rel[i].b, rel[i].b + rel[i].n));
				continue;
			}
			ok &= deliver(s, rel[i].b, rel[i].n, h);
			if (s->kill)
				return; // the handler dropped it
			s->recv_next++;
			for (auto o = s->ooo.find(s->recv_next); ok && o != s->ooo.end(); o = s->ooo.find(s->recv_next)) {
				Buf b = std::move(o->second);
				s->ooo.erase(o);
				ok &= deliver(s, b.data(), b.size(), h);
				s->recv_next++;
			}
		}
		if (!ok || s->msgs > MAX_MSGS_PER_TICK)
			close(key, true, h);
		return;
	}
	case K_BYE: {
		auto it = sessions_.find(key);
		if (it != sessions_.end() && n >= 5 && u32at(d + 1) == it->second->id)
			close(key, false, h);
		return;
	}
	}
}

// ---- sending ----

static void
put_data_header(Buf& b, uint32_t session, uint32_t ack, uint32_t tick, uint32_t rel_next, uint8_t seg, uint8_t nseg) {
	b.push_back(K_DATA);
	put(b, session), put(b, ack), put(b, tick), put(b, rel_next);
	b.push_back(seg), b.push_back(nseg);
	put<uint16_t>(b, 0);
}

namespace {
struct Packer {
	Buf& buf;
	size_t start = 0, nrel_at = 0, segs = 0;
	uint64_t recs = 0; // STATE records taken in, whether a frame fits whole or is split
	uint16_t n = 0;
	uint32_t s, a, t, r;
	Packer(Buf& b, uint32_t s_, uint32_t a_, uint32_t t_, uint32_t r_) : buf(b), s(s_), a(a_), t(t_), r(r_) { open(); }
	void open() {
		start = buf.size();
		put_data_header(buf, s, a, t, r, (uint8_t)segs, 0);
		nrel_at = buf.size() - 2;
		n = 0;
		segs++;
	}
	size_t room() const { return DGRAM_MAX - (buf.size() - start); }
	bool has_content() const { return buf.size() - start > DATA_HDR; }
	void set_nrel() { std::memcpy(&buf[nrel_at], &n, 2); }
	void next() {
		set_nrel();
		buf.resize(start + DGRAM_MAX, 0);
		open();
	}
	void rel(uint32_t seq, const Buf& body) {
		if (REL_HDR + body.size() > room() && has_content())
			next();
		put(buf, seq);
		put<uint16_t>(buf, (uint16_t)body.size());
		buf.insert(buf.end(), body.begin(), body.end());
		n++;
	}
	void unrel(const Buf& frames) {
		constexpr size_t STATE_HDR = 3 + 4 + 2;
		size_t p = 0;
		while (p + 2 <= frames.size()) {
			uint16_t l16;
			std::memcpy(&l16, &frames[p], 2);
			size_t len = 2 + (size_t)l16;
			const uint8_t* f = &frames[p];
			if (len >= STATE_HDR && f[2] == op::S_STATE)
				recs += (len - STATE_HDR) / STATE_RECORD;
			p += len;
			if (len <= room()) {
				buf.insert(buf.end(), f, f + len);
				continue;
			}
			if (f[2] == op::S_STATE) {
				const uint8_t* tick = f + 3;
				const uint8_t* recs = f + STATE_HDR;
				size_t left = len - STATE_HDR;
				while (left) {
					size_t fit = room() > STATE_HDR ? (room() - STATE_HDR) / STATE_RECORD : 0;
					if (fit == 0) {
						next();
						continue;
					}
					size_t k = std::min(fit, left / STATE_RECORD);
					put<uint16_t>(buf, (uint16_t)(1 + 4 + 2 + k * STATE_RECORD));
					buf.push_back(op::S_STATE);
					buf.insert(buf.end(), tick, tick + 4);
					put<uint16_t>(buf, (uint16_t)k);
					buf.insert(buf.end(), recs, recs + k * STATE_RECORD);
					recs += k * STATE_RECORD;
					left -= k * STATE_RECORD;
				}
			} else {
				if (has_content())
					next();
				buf.insert(buf.end(), f, f + len);
			}
		}
	}
	size_t finish() {
		set_nrel();
		for (size_t k = 0; k < segs; k++)
			buf[k * DGRAM_MAX + NSEG_AT] = (uint8_t)segs;
		return segs;
	}
};

// split a frame stream into reliable messages of at most REL_MAX bytes of whole frames
template <class F>
void split_frames(const Buf& b, F f) {
	size_t start = 0, p = 0;
	while (p + 2 <= b.size()) {
		uint16_t l16;
		std::memcpy(&l16, &b[p], 2);
		size_t len = 2 + (size_t)l16;
		if (p + len > b.size())
			break;
		if (p + len - start > REL_MAX && p > start) {
			f(start, p);
			start = p;
		}
		p += len;
	}
	if (p > start)
		f(start, p);
}
} // namespace

std::vector<Shared> Udp::chunk_broadcast(const Buf& b) {
	std::vector<Shared> v;
	split_frames(b,
	             [&](size_t a, size_t e) { v.push_back(std::make_shared<const Buf>(b.begin() + a, b.begin() + e)); });
	return v;
}

Buf Udp::take_buf(Tx& tx) {
	auto& pool_ = tx.pool;
	if (pool_.empty()) {
		Buf b;
		b.reserve(4 * DGRAM_MAX);
		return b;
	}
	Buf b = std::move(pool_.back());
	pool_.pop_back();
	b.clear();
	return b;
}

uint64_t Udp::send_tick(Tx& tx,
                        Session* s,
                        const Buf& events,
                        const std::vector<Shared>& bcast,
                        const Buf& rel,
                        const Buf& unrel,
                        uint32_t tick) {
	if (tx.queues.size() < socks_.size())
		tx.queues.resize(socks_.size());
	auto add = [&](RelOut&& m) {
		s->out_bytes += m.bytes().size();
		m.seq = s->next_seq++;
		m.sent_tick = NEVER;
		s->out.push_back(std::move(m));
	};
	split_frames(
	    events, [&](size_t a, size_t e) { add(RelOut{ 0, nullptr, Buf(events.begin() + a, events.begin() + e), 0 }); });
	for (auto& b : bcast)
		add(RelOut{ 0, b, {}, 0 });
	split_frames(rel, [&](size_t a, size_t e) { add(RelOut{ 0, nullptr, Buf(rel.begin() + a, rel.begin() + e), 0 }); });
	if (s->out_bytes > MAX_BACKLOG) {
		stats.slow_kicks++;
		s->kill = true;
		return 0;
	}
	Buf buf = take_buf(tx);
	Packer pk(buf, s->id, s->recv_next, tick, s->next_seq);
	for (auto& m : s->out) {
		if (m.sent_tick != NEVER && tick - m.sent_tick < RESEND_TICKS)
			continue;
		pk.rel(m.seq, m.bytes());
		m.sent_tick = tick;
	}
	pk.unrel(unrel);
	stats.state_records += pk.recs;
	size_t segs = pk.finish();
	uint64_t total = buf.size();
	if (segs <= MAX_SEGS) {
		push(tx, Out{ s->sock, s->addr, std::move(buf), segs });
	} else {
		for (size_t off = 0; off < buf.size(); off += MAX_SEGS * DGRAM_MAX) {
			size_t e = std::min(buf.size(), off + MAX_SEGS * DGRAM_MAX);
			Buf b = take_buf(tx);
			b.assign(buf.begin() + off, buf.begin() + e);
			size_t ns = (b.size() + DGRAM_MAX - 1) / DGRAM_MAX;
			push(tx, Out{ s->sock, s->addr, std::move(b), ns });
		}
		tx.pool.push_back(std::move(buf));
	}
	return total;
}

void Udp::push(Tx& tx, Out&& o) {
	size_t si = (size_t)o.sock;
	tx.queues[si].push_back(std::move(o));
	if (tx.queues[si].size() >= BATCH)
		flush_one(tx, si);
}

void Udp::flush(Tx& tx) {
	for (size_t i = 0; i < tx.queues.size(); i++)
		flush_one(tx, i);
}

void Udp::flush_one(Tx& tx, size_t si) {
	auto& q = tx.queues[si];
	if (q.empty())
		return;
	send_batch(si, q);
	for (auto& o : q)
		if (tx.pool.size() < 256)
			tx.pool.push_back(std::move(o.buf));
	q.clear();
}

void Udp::send_batch(size_t si, std::vector<Out>& q) {
	std::vector<mmsghdr> msgs;
	std::vector<iovec> iovs;
	std::vector<std::array<uint64_t, 4>> cms;
	std::vector<size_t> segs;
	size_t cap = 0;
	bool gso = gso_.load(std::memory_order_relaxed);
	for (auto& o : q)
		cap += gso ? 1 : o.segs;
	msgs.reserve(cap), iovs.reserve(cap), cms.resize(cap), segs.reserve(cap);
	for (auto& o : q) {
		if (gso) {
			iovs.push_back({ o.buf.data(), o.buf.size() });
			segs.push_back(o.segs);
		} else {
			for (size_t off = 0; off < o.buf.size(); off += DGRAM_MAX) {
				iovs.push_back({ o.buf.data() + off, std::min(DGRAM_MAX, o.buf.size() - off) });
				segs.push_back(1);
			}
		}
	}
	size_t j = 0;
	for (auto& o : q) {
		size_t parts = gso ? 1 : o.segs;
		for (size_t p = 0; p < parts; p++, j++) {
			mmsghdr m{};
			m.msg_hdr.msg_name = (void*)&o.addr;
			m.msg_hdr.msg_namelen = sizeof o.addr;
			m.msg_hdr.msg_iov = &iovs[j];
			m.msg_hdr.msg_iovlen = 1;
			if (segs[j] > 1) {
				m.msg_hdr.msg_control = cms[j].data();
				m.msg_hdr.msg_controllen = CMSG_SPACE(2);
				cmsghdr* c = CMSG_FIRSTHDR(&m.msg_hdr);
				c->cmsg_level = SOL_UDP;
				c->cmsg_type = UDP_SEGMENT;
				c->cmsg_len = CMSG_LEN(2);
				uint16_t sz = (uint16_t)DGRAM_MAX;
				std::memcpy(CMSG_DATA(c), &sz, 2);
			}
			msgs.push_back(m);
		}
	}
	size_t done = 0;
	while (done < msgs.size()) {
		int r = sendmmsg(socks_[si], msgs.data() + done, (unsigned)(msgs.size() - done), 0);
		if (r <= 0) {
			if (errno == EINTR)
				continue;
			if (gso && (errno == EIO || errno == EINVAL || errno == ENOPROTOOPT) && segs[done] > 1) {
				TraceEvent(SevWarnAlways, "TidepoolUdpSegmentationRefused").detail("Error", strerror(errno));
				gso_ = false;
				std::vector<Out> rest;
				size_t idx = 0;
				for (auto& o : q) {
					if (idx++ >= done)
						rest.push_back(Out{ o.sock, o.addr, o.buf, o.segs });
				}
				send_batch(si, rest);
				return;
			}
			break;
		}
		for (int i = 0; i < r; i++)
			stats.bytes_out += msgs[done + i].msg_len, stats.dgrams_out += segs[done + i];
		done += (size_t)r;
	}
	for (size_t i = done; i < segs.size(); i++)
		stats.tx_drops += segs[i];
}
