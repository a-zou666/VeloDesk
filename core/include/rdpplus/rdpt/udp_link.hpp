#pragma once
// RDPT Windows transport. All encrypted packets go through the configured relay.
// The endpoint is fixed before BIND. Only an authenticated echo proves the path.
#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <vector>
#include <memory>
#include "rdpplus/rdpt/protection_budget.hpp"
#include "rdpplus/rdpt/wire.hpp"

namespace rdpplus::rdpt {
// Unified outbound scheduling tiers (lower value = higher priority).
// IDR/Recovery > Repair > T0 > RS parity > SWFEC parity > T1.
enum class PacedClass : uint8_t {
  idr_recovery = 0,
  repair = 1,
  t0 = 2,
  rs_parity = 3,
  swfec_parity = 4,
  t1 = 5,
  count = 6,
};

struct PacedPacket {
  std::vector<uint8_t> bytes;
  PacedClass cls = PacedClass::t0;
  size_t wire_bytes = 0;
  uint64_t order = 0;
  int64_t enqueued_us = 0;
};

inline size_t rdpt_wire_bytes(size_t datagram_size) {
  return datagram_size + udp_wire_overhead;
}

inline PacedClass classify_paced_packet(const std::vector<uint8_t>& d, bool urgent = false) {
  auto c = decode_common(d.data(), d.size());
  if (!c) return urgent ? PacedClass::repair : PacedClass::t0;
  if (c->type == Type::window_parity) return PacedClass::swfec_parity;
  if (c->type == Type::shard) {
    auto h = decode_shard(d.data(), d.size(), true);
    if (!h) return urgent ? PacedClass::repair : PacedClass::t0;
    if (h->index < h->k && (h->key() || h->recovery())) return PacedClass::idr_recovery;
    if (urgent) return PacedClass::repair;
    if (h->index >= h->k) return PacedClass::rs_parity;
    if (h->droppable()) return PacedClass::t1;
    return PacedClass::t0;
  }
  return PacedClass::idr_recovery;
}

// Per-packet priority pacer shared by media shards, repairs, RS parity, and SWFEC parity.
// Strict FIFO is preserved within each priority class. Uses exact wire_bytes pacing intervals
// with a bounded burst window (~4 ms), max 3 packets per wake, and no negative token debt.
class UnifiedPacer {
 public:
  static constexpr size_t max_packets_per_wake = 3;
  static constexpr int64_t burst_window_us = 4000;
  static constexpr int64_t swfec_max_age_us = 120000;
  static constexpr size_t swfec_backup_min_bytes = 4800;
  // A continuously busy T0/RS queue otherwise starves every sliding row.
  // Earn one normal pacing slot per full window of original media, with
  // no accumulated burst and no credit for parity or retransmissions.
  static constexpr size_t sliding_window_bytes = max_window_shards * (max_shard_payload + shard_wire_overhead);
  // Repairs are useful only while the receiver's NACK is fresh.
  static constexpr int64_t repair_max_age_us = 180000;
  static constexpr int64_t t1_max_age_us = 120000;
  static constexpr size_t t1_backup_min_bytes = 9600;

  void enqueue(std::vector<uint8_t> datagram, bool urgent, int64_t now_us) {
    const PacedClass cls = classify_paced_packet(datagram, urgent);
    enqueue_class(std::move(datagram), cls, now_us);
  }
  void enqueue_class(std::vector<uint8_t> datagram, PacedClass cls, int64_t now_us) {
    if (cls == PacedClass::repair) {
      auto& repairs = queues_[size_t(PacedClass::repair)];
      const auto incoming = decode_shard(datagram.data(), datagram.size(), true);
      // Keep the newest copy of a repair request and discard packets that can
      // no longer arrive within the receiver's NACK horizon.
      for (auto it = repairs.begin(); it != repairs.end();) {
        const bool stale = now_us - it->enqueued_us > repair_max_age_us;
        const auto existing = incoming ? decode_shard(it->bytes.data(), it->bytes.size(), true) : std::nullopt;
        const bool duplicate = incoming && existing && incoming->frame == existing->frame &&
            incoming->block == existing->block && incoming->index == existing->index;
        if (stale || duplicate) {
          queued_bytes_ -= it->wire_bytes;
          it = repairs.erase(it);
          ++expired_repairs_;
        } else {
          ++it;
        }
      }
    }
    PacedPacket pkt;
    pkt.wire_bytes = rdpt_wire_bytes(datagram.size());
    pkt.bytes = std::move(datagram);
    pkt.cls = cls;
    pkt.order = next_order_++;
    pkt.enqueued_us = now_us;
    queued_bytes_ += pkt.wire_bytes;
    queues_[size_t(cls)].push_back(std::move(pkt));
  }
  void discard_sliding_parity() {
    sliding_media_bytes_ = 0;
    auto& q = queues_[size_t(PacedClass::swfec_parity)];
    for (const auto& p : q) queued_bytes_ -= p.wire_bytes;
    expired_swfec_ += q.size();
    q.clear();
  }
  size_t expire_stale_swfec(int64_t now_us, uint32_t pacing_bps) {
    auto& q = queues_[size_t(PacedClass::swfec_parity)];
    const size_t backup_threshold = pacing_bps
        ? std::max<size_t>(swfec_backup_min_bytes, size_t(double(pacing_bps) / 8.0 * 0.080))
        : 65536;
    size_t dropped = 0;
    while (!q.empty()) {
      const bool too_old = now_us - q.front().enqueued_us > swfec_max_age_us;
      const bool backed_up = queued_bytes_ > backup_threshold;
      const bool reserved = sliding_media_bytes_ >= sliding_window_bytes && q.size() == 1;
      if (!too_old && (!backed_up || reserved)) break;
      queued_bytes_ -= q.front().wire_bytes;
      q.pop_front();
      ++dropped;
    }
    expired_swfec_ += dropped;
    return dropped;
  }
  size_t expire_stale_t1(int64_t now_us, uint32_t pacing_bps, ProtectionBudget* budget = nullptr) {
    auto& q = queues_[size_t(PacedClass::t1)];
    auto& rs_q = queues_[size_t(PacedClass::rs_parity)];
    const size_t backup_threshold = pacing_bps
        ? std::max<size_t>(t1_backup_min_bytes, size_t(double(pacing_bps) / 8.0 * 0.120))
        : 131072;
    size_t dropped = 0;
    while (!q.empty()) {
      const bool too_old = now_us - q.front().enqueued_us > t1_max_age_us;
      const bool backed_up = queued_bytes_ > backup_threshold;
      if (!too_old && !backed_up) break;
      const auto h = decode_shard(q.front().bytes.data(), q.front().bytes.size());
      if (!h) {
        queued_bytes_ -= q.front().wire_bytes;
        q.pop_front();
        ++dropped;
        continue;
      }
      // Never drop an entirely unsent numbered T1 frame (0 shards sent so far),
      // or the receiver cannot tell the missing frame ID was droppable.
      if (!is_t1_frame_started(h->frame)) break;
      const uint32_t drop_frame = h->frame;
      if (budget) budget->expire_t1(drop_frame, now_us);
      // Drop remaining shards of this already-started stale T1 frame.
      for (auto it = q.begin(); it != q.end(); ) {
        const auto ih = decode_shard(it->bytes.data(), it->bytes.size());
        if (ih && ih->frame == drop_frame) {
          queued_bytes_ -= it->wire_bytes;
          it = q.erase(it);
          ++dropped;
        } else {
          ++it;
        }
      }
      // Also drop any queued RS parity shards belonging to the expired T1 frame.
      for (auto it = rs_q.begin(); it != rs_q.end(); ) {
        const auto ih = decode_shard(it->bytes.data(), it->bytes.size());
        if (ih && ih->frame == drop_frame) {
          queued_bytes_ -= it->wire_bytes;
          it = rs_q.erase(it);
          ++dropped;
        } else {
          ++it;
        }
      }
    }
    expired_t1_ += dropped;
    return dropped;
  }
  size_t expire_stale_repairs(int64_t now_us) {
    auto& q = queues_[size_t(PacedClass::repair)];
    size_t dropped = 0;
    while (!q.empty() && now_us - q.front().enqueued_us > repair_max_age_us) {
      queued_bytes_ -= q.front().wire_bytes;
      q.pop_front();
      ++dropped;
    }
    expired_repairs_ += dropped;
    return dropped;
  }
  std::vector<PacedPacket> take_ready(int64_t now_us, uint32_t pacing_bps, bool pack = false,
                                      ProtectionBudget* budget = nullptr) {
    std::vector<PacedPacket> ready;
    expire_stale_swfec(now_us, pacing_bps);
    expire_stale_t1(now_us, pacing_bps, budget);
    expire_stale_repairs(now_us);
    if (!schedule_started_) {
      next_send_us_ = now_us;
      schedule_started_ = true;
    } else if (pacing_bps > 0) {
      const int64_t min_next = now_us - burst_window_us;
      if (next_send_us_ < min_next) next_send_us_ = min_next;
      if (next_send_us_ > now_us + 250000) next_send_us_ = now_us + 250000;
    } else {
      next_send_us_ = now_us;
    }
    while (ready.size() < (pack ? max_bundle_shards : max_packets_per_wake)) {
      size_t pick = size_t(PacedClass::count);
      for (size_t i = 0; i < size_t(PacedClass::count); ++i) {
        if (!queues_[i].empty()) { pick = i; break; }
      }
      if (pick >= size_t(PacedClass::t0) && sliding_media_bytes_ >= sliding_window_bytes &&
          !queues_[size_t(PacedClass::swfec_parity)].empty()) pick = size_t(PacedClass::swfec_parity);
      if (pick == size_t(PacedClass::count)) break;
      if (pacing_bps > 0 && next_send_us_ > now_us) break;
      // Admit a fourth inner shard only when all four will leave as one
      // datagram. Never borrow a future pacing slot to fill a bundle.
      if (ready.size() == max_packets_per_wake && !fits_bundle(ready, queues_[pick].front())) break;
      PacedPacket pkt = std::move(queues_[pick].front());
      queues_[pick].pop_front();
      queued_bytes_ -= pkt.wire_bytes;
      if (pkt.cls == PacedClass::swfec_parity) sliding_media_bytes_ = 0;
      if (pkt.cls == PacedClass::t0 || pkt.cls == PacedClass::t1 || pkt.cls == PacedClass::idr_recovery)
        sliding_media_bytes_ = std::min(sliding_window_bytes, sliding_media_bytes_ + pkt.wire_bytes);
      if (pick == size_t(PacedClass::t1)) {
        if (const auto h = decode_shard(pkt.bytes.data(), pkt.bytes.size())) {
          mark_t1_frame_started(h->frame);
        }
      }
      if (pacing_bps > 0) {
        const int64_t interval_us = int64_t((uint64_t(pkt.wire_bytes) * 8000000ULL + pacing_bps - 1) / pacing_bps);
        next_send_us_ += interval_us;
      } else {
        next_send_us_ = now_us;
      }
      ready.push_back(std::move(pkt));
    }
    return ready;
  }
  // take_ready debits complete standalone datagrams. Once a ready group is
  // sealed together, replace those intervals with the actual wire interval.
  void account_bundle(std::span<const PacedPacket> group, size_t wire, uint32_t bps) {
    if (!bps) return;
    auto interval = [bps](size_t bytes) { return int64_t((bytes * 8000000ULL + bps - 1) / bps); };
    for (const auto& p : group) next_send_us_ -= interval(p.wire_bytes);
    next_send_us_ += interval(wire);
  }
  void clear() {
    for (auto& q : queues_) q.clear();
    started_t1_frames_.clear();
    sliding_media_bytes_ = 0;
    queued_bytes_ = 0;
    next_send_us_ = 0;
    schedule_started_ = false;
  }
  size_t queued_bytes() const { return queued_bytes_; }
  size_t queued_packets() const {
    size_t total = 0;
    for (const auto& q : queues_) total += q.size();
    return total;
  }
  int64_t next_send_us() const { return next_send_us_; }
  uint64_t expired_swfec() const { return expired_swfec_; }
  uint64_t expired_t1() const { return expired_t1_; }
  uint64_t expired_repairs() const { return expired_repairs_; }

 private:
  static bool fits_bundle(const std::vector<PacedPacket>& group, const PacedPacket& next) {
    const auto h = decode_shard(next.bytes.data(), next.bytes.size(), true);
    if (!h) return false;
    size_t bytes = bundle_header_size + 2 + next.bytes.size();
    for (const auto& p : group) {
      bytes += 2 + p.bytes.size();
      if (bytes > max_plaintext || p.cls != next.cls) return false;
      const auto inner = decode_shard(p.bytes.data(), p.bytes.size(), true);
      if (!inner || !same_bundle_class(*h, *inner)) return false;
    }
    return true;
  }
  bool is_t1_frame_started(uint32_t frame) const {
    return std::find(started_t1_frames_.begin(), started_t1_frames_.end(), frame) != started_t1_frames_.end();
  }
  void mark_t1_frame_started(uint32_t frame) {
    if (is_t1_frame_started(frame)) return;
    if (started_t1_frames_.size() >= 16) started_t1_frames_.pop_front();
    started_t1_frames_.push_back(frame);
  }
  std::array<std::deque<PacedPacket>, size_t(PacedClass::count)> queues_{};
  std::deque<uint32_t> started_t1_frames_;
  size_t queued_bytes_ = 0;
  size_t sliding_media_bytes_ = 0;
  uint64_t next_order_ = 0;
  uint64_t expired_swfec_ = 0;
  uint64_t expired_t1_ = 0;
  uint64_t expired_repairs_ = 0;
  int64_t next_send_us_ = 0;
  bool schedule_started_ = false;
};
}  // namespace rdpplus::rdpt

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winmm.lib")
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "rdpplus/rdpt/control.hpp"
#include "rdpplus/rdpt/envelope.hpp"
#include "rdpplus/rdpt/relay.hpp"
#include "rdpplus/rdpt/sliding_fec.hpp"
#include "rdpplus/rdpt/wire.hpp"

namespace rdpplus::rdpt {
inline int64_t link_now_us() { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
inline std::optional<sockaddr_in6> to_sockaddr(const Candidate& c) {
  sockaddr_in6 a{}; a.sin6_family = AF_INET6; a.sin6_port = htons(c.port);
  in_addr v4{};
  if (inet_pton(AF_INET, c.ip.c_str(), &v4) == 1) {
    a.sin6_addr.u.Byte[10] = 0xFF; a.sin6_addr.u.Byte[11] = 0xFF;
    std::memcpy(&a.sin6_addr.u.Byte[12], &v4, 4);
    return a;
  }
  if (inet_pton(AF_INET6, c.ip.c_str(), &a.sin6_addr) == 1) return a;
  return std::nullopt;
}
inline bool v4_mapped(const in6_addr& a) {
  for (int i = 0; i < 10; ++i) if (a.u.Byte[i]) return false;
  return a.u.Byte[10] == 0xFF && a.u.Byte[11] == 0xFF;
}
inline Candidate from_sockaddr(const sockaddr_in6& a) {
  char text[INET6_ADDRSTRLEN] = {};
  if (v4_mapped(a.sin6_addr)) inet_ntop(AF_INET, &a.sin6_addr.u.Byte[12], text, sizeof(text));
  else inet_ntop(AF_INET6, &a.sin6_addr, text, sizeof(text));
  return {text, ntohs(a.sin6_port)};
}
inline bool same_address(const sockaddr_in6& a, const sockaddr_in6& b) {
  return a.sin6_port == b.sin6_port && a.sin6_scope_id == b.sin6_scope_id &&
      std::memcmp(&a.sin6_addr, &b.sin6_addr, sizeof(in6_addr)) == 0;
}

class UdpLink {
 public:
  using Handler = std::function<void(const uint8_t*, size_t)>;
  using HandlerEx = std::function<void(const uint8_t*, size_t, bool recovered)>;
  UdpLink(const std::array<uint8_t, 32>& key, uint8_t send_dir, uint8_t recv_dir)
      : send_aead_(key), recv_aead_(key), send_dir_(send_dir), recv_dir_(recv_dir) {
    WSADATA wsa; wsa_ = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  }
  ~UdpLink() { stop(); if (wsa_) WSACleanup(); }
  UdpLink(const UdpLink&) = delete;
  UdpLink& operator=(const UdpLink&) = delete;

  bool open(Handler handler) {
    if (!wsa_ || socket_ != INVALID_SOCKET || !send_aead_.ok() || !recv_aead_.ok()) return false;
    socket_ = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (socket_ == INVALID_SOCKET) return false;
    DWORD off = 0;
    if (setsockopt(socket_, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof(off))) {
      closesocket(socket_); socket_ = INVALID_SOCKET; return false;
    }
    int rcv = 4 << 20, snd = 1 << 20;
    setsockopt(socket_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
    setsockopt(socket_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&snd), sizeof(snd));
    DWORD timeout = 20;
    setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    BOOL report = FALSE; DWORD bytes = 0;
    WSAIoctl(socket_, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &bytes, nullptr, nullptr);
    sockaddr_in6 any{}; any.sin6_family = AF_INET6; any.sin6_addr = in6addr_any;
    if (::bind(socket_, reinterpret_cast<sockaddr*>(&any), sizeof(any))) {
      closesocket(socket_); socket_ = INVALID_SOCKET; return false;
    }
    int tos = 0x88;
    setsockopt(socket_, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tos), sizeof(tos));
    setsockopt(socket_, IPPROTO_IPV6, IPV6_TCLASS, reinterpret_cast<const char*>(&tos), sizeof(tos));
    sockaddr_in6 bound{}; int len = sizeof(bound);
    if (getsockname(socket_, reinterpret_cast<sockaddr*>(&bound), &len)) {
      closesocket(socket_); socket_ = INVALID_SOCKET; return false;
    }
    port_ = ntohs(bound.sin6_port); handler_ = std::move(handler); running_ = true;
    receiver_ = std::thread([this] { receive_loop(); });
    sender_ = std::thread([this] { send_loop(); });
    return true;
  }
  void stop() {
    { std::lock_guard lock(queue_mutex_); running_ = false; }
    queue_wake_.notify_one();
    if (receiver_.joinable()) receiver_.join();
    if (sender_.joinable()) sender_.join();
    if (socket_ != INVALID_SOCKET) { closesocket(socket_); socket_ = INVALID_SOCKET; }
  }
  uint16_t port() const { return port_; }

  // Configuration is immutable. A failed session needs a new UdpLink and fresh key.
  bool set_relay(const std::vector<Candidate>& relays, const RelayToken& token, uint8_t role,
                 std::string username, std::string password) {
    std::lock_guard lock(peer_mutex_);
    if (configured_ || (role != relay_host && role != relay_client) || username.empty() ||
        username.size() > max_relay_username || password.empty()) return false;
    // Legacy v1 offers can list two addresses. Never contact the second one,
    // even when the first is invalid, unreachable or later stops responding.
    if (relays.empty() || !relays.front().port) return false;
    const auto address = to_sockaddr(relays.front());
    if (!address) return false;
    relay_address_ = *address;
    relay_token_ = token; relay_role_ = role; relay_user_ = std::move(username); relay_pass_ = std::move(password);
    configured_ = true;
    next_bind_us_.store(0, std::memory_order_release);
    return true;
  }
  bool locked() const { return locked_.load(); }
  std::optional<Candidate> peer() const {
    std::lock_guard lock(peer_mutex_);
    return locked_ ? std::optional<Candidate>(from_sockaddr(relay_address_)) : std::nullopt;
  }
  bool relayed() const { return locked(); }
  bool relay_bound() const { return relay_bound_.load() &&
      relay_bound_generation_.load() == bind_generation_.load(); }
  bool relay_peer_bound() const { return relay_peer_bound_.load() &&
      relay_peer_bound_generation_.load() == bind_generation_.load(); }
  int relay_refused() const { return relay_refused_.load(); }
  std::string path_kind() const {
    std::lock_guard lock(peer_mutex_);
    return locked_ ? (v4_mapped(relay_address_.sin6_addr) ? "relay4" : "relay6") : "-";
  }
  double rtt_ms() const { return rtt_ms_.load(); }
  int64_t last_heard_us() const { return last_heard_us_.load(); }
  int64_t last_relay_verified_us() const { return relay_verified_us_.load(); }
  // Feedback is unpaced. All media and repair traffic must use queue()
  // so it shares one sequence space and one transmission budget.
  bool send_now(const std::vector<uint8_t>& datagram) {
    if (!relay_ready() || !running_) return false;
    const auto c = decode_common(datagram.data(), datagram.size());
    if (!c || c->type != Type::feedback || !valid_control(datagram, negotiated()) || !accept_session(c->session)) return false;
    return seal_send(datagram.data(), datagram.size(), relay_address_);
  }
  // Fires once after the first verified encrypted PONG. Invocation is outside
  // peer_mutex_ so the callback can inspect the link and queue initial work.
  void set_transport_locked_callback(std::function<void()> callback) {
    {
      std::lock_guard lock(peer_mutex_);
      if (!locked_) { on_locked_ = std::move(callback); return; }
    }
    if (callback) callback();
  }
  bool set_negotiated(const Answer& caps, uint32_t session = 0) {
    if (!valid_capabilities(caps) || (session && !accept_session(session))) return false;
    features_.store(caps);
    return true;
  }
  Answer negotiated() const { return features_.load(); }
  void set_idle(bool idle) {
    {
      std::lock_guard lock(queue_mutex_);
      if (idle_.exchange(idle) == idle) return;
      last_feedback_us_ = -1;
      budget_->reset_window();
    }
    queue_wake_.notify_one();
    if (idle) set_swfec_loss(0, 1);
  }
  bool idle() const { return idle_.load(); }
  int feedback_interval_ms(bool recovery = false) const {
    return recovery ? 10 : idle() ? 1000 : 40;
  }
  bool feedback_due(int64_t now_us, bool recovery = false) {
    const auto interval = int64_t(feedback_interval_ms(recovery)) * 1000;
    auto last = last_feedback_us_.load();
    int64_t next = now_us;
    do {
      if (last >= 0 && now_us - last < interval) return false;
      next = (last >= 0 && now_us - last < interval * 2) ? (last + interval) : now_us;
    } while (!last_feedback_us_.compare_exchange_weak(last, next));
    return true;
  }
  int64_t feedback_wait_us(int64_t now_us, bool recovery = false) const {
    const auto interval = int64_t(feedback_interval_ms(recovery)) * 1000;
    const auto last = last_feedback_us_.load();
    if (last < 0) return 0;
    return std::max<int64_t>(0, (last + interval) - now_us);
  }
  std::shared_ptr<ProtectionBudget> protection_budget() const { return budget_; }
  void set_packet_handler_ex(HandlerEx handler) {
    std::lock_guard lock(handler_mutex_);
    has_handler_ex_.store(bool(handler), std::memory_order_release);
    handler_ex_ = std::move(handler);
  }
  bool open_ex(HandlerEx handler) {
    set_packet_handler_ex(std::move(handler));
    return open({});
  }
  bool queue(std::vector<std::vector<uint8_t>> datagrams, bool urgent = false) {
    const auto caps = negotiated();
    uint32_t session = 0;
    for (const auto& d : datagrams) {
      const auto h = decode_shard(d.data(), d.size(), caps.idle);
      if (!h || (session && session != h->session)) return false;
      session = h->session;
    }
    if (!accept_session(session)) return false;
    const int64_t now = link_now_us();
    std::lock_guard lock(queue_mutex_);
    for (auto& d : datagrams) pacer_.enqueue(std::move(d), urgent, now);
    queue_wake_.notify_one();
    return true;
  }
  size_t queued_bytes() const { std::lock_guard lock(queue_mutex_); return pacer_.queued_bytes(); }
  void clear_queue() {
    std::lock_guard fec_lock(fec_mutex_);
    std::lock_guard lock(queue_mutex_);
    sliding_enc_.clear_window();
    pacer_.clear();
    budget_->clear_frames();
    queue_epoch_.fetch_add(1, std::memory_order_release);
  }
  void set_pacing_bps(uint32_t bps) { pacing_bps_ = bps; }
  // Compatibility entry point for legacy peers only. New sessions pass
  // the complete answer and session ID to set_negotiated on both ends.
  void set_v2_options(bool prio, bool swfec) {
    Answer caps;
    caps.prio = prio;
    caps.swfec = swfec;
    set_negotiated(caps);
  }
  void set_swfec_loss(double loss, double burst) {
    std::lock_guard lock(fec_mutex_);
    swfec_loss_ = idle_ ? 0.0 : std::clamp(loss, 0.0, 1.0);
    swfec_burst_ = std::clamp(burst, 1.0, 64.0);
    if (!sliding_fec_active(swfec_loss_, swfec_burst_)) {
      sliding_enc_.clear_window();
      std::lock_guard queue_lock(queue_mutex_);
      const auto before = pacer_.expired_swfec();
      pacer_.discard_sliding_parity();
      swfec_expired_ += pacer_.expired_swfec() - before;
    }
  }
  uint64_t swfec_recovered() const { return swfec_recovered_.load(); }
  uint64_t swfec_sent_bytes() const { return swfec_sent_bytes_.load(); }
  uint64_t swfec_expired() const { return swfec_expired_.load(); }
  SentPayload payload_sent_bytes() const { return {payload_sent_bytes_.load(), budget_}; }
  uint64_t sent_bytes() const { return sent_bytes_.load(); }
  uint64_t received_packets() const { return received_.load(); }
  uint64_t bundles_sent() const { return bundles_sent_.load(); }
  uint64_t send_failures() const { return send_failures_.load(); }
  uint64_t pongs() const { return pongs_.load(); }
  void simulate_loss(int permille, int burst = 1) { loss_permille_ = std::clamp(permille, 0, 1000); loss_burst_ = std::max(1, burst); }

 private:
  bool accept_session(uint32_t session) {
    uint32_t expected = 0;
    return session && (session_.compare_exchange_strong(expected, session) || expected == session);
  }
  static bool valid_control(const std::vector<uint8_t>& d, const Answer& caps) {
    const auto f = decode_feedback(d.data(), d.size());
    return f && (!f->has_decoded || caps.decack) && (!f->has_idle || caps.idle);
  }
  bool raw_send(const uint8_t* p, size_t n, const sockaddr_in6& to) {
    if (!n || n > max_udp_payload) return false;
    return sendto(socket_, reinterpret_cast<const char*>(p), int(n), 0,
                  reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == int(n);
  }
  uint8_t datagram_priority(const std::vector<uint8_t>& d) const {
    if (!negotiated().prio) return 0;
    auto c = decode_common(d.data(), d.size());
    if (!c) return 0;
    if (c->type == Type::ping || c->type == Type::pong || c->type == Type::feedback) return 0;
    if (c->type == Type::window_parity) return 2;
    if (c->type == Type::shard) {
      auto h = decode_shard(d.data(), d.size(), true);
      if (!h) return 0;
      if (h->index >= h->k) return 2;
      return h->droppable() && !h->key() && !h->recovery() ? 3 : 1;
    }
    return 0;
  }
  bool seal_send(const uint8_t* p, size_t n, const sockaddr_in6& to, uint8_t prio = 0) {
    std::lock_guard lock(seal_mutex_);
    if (counter_ == UINT64_MAX) { ++send_failures_; return false; }
    auto sealed = send_aead_.seal(send_dir_, ++counter_, p, n, prio);
    if (sealed.empty()) { ++send_failures_; return false; }
    const bool ok = raw_send(sealed.data(), sealed.size(), to);
    if (ok) sent_bytes_ += sealed.size() + 48;
    else ++send_failures_;
    return ok;
  }
  bool relay_ready() const {
    const uint64_t generation = bind_generation_.load();
    return !relay_refused_.load() && relay_bound_.load() && relay_peer_bound_.load() &&
        relay_bound_generation_.load() == generation &&
        relay_peer_bound_generation_.load() == generation;
  }
  void on_relay_reply(const uint8_t* p, size_t n) {
    auto reply = decode_relay_reply(p, n);
    if (!reply || reply->token != relay_token_ || reply->role != relay_role_) return;
    std::lock_guard lock(peer_mutex_);
    if (reply->type == RelayType::refused) {
      relay_bound_ = false;
      relay_peer_bound_ = false;
      relay_bound_generation_ = relay_peer_bound_generation_ = 0;
      relay_refused_ = reply->value ? reply->value : 255;
      next_bind_us_ = link_now_us() + 200000;
      return;
    }
    const uint64_t generation = bind_generation_.load();
    relay_refused_ = 0;
    relay_bound_ = true;
    relay_bound_generation_ = generation;
    relay_peer_bound_ = reply->value != 0;
    relay_peer_bound_generation_ = reply->value != 0 ? generation : 0;
  }
  void dispatch_packet(const uint8_t* p, size_t n, bool recovered) {
    if (has_handler_ex_.load(std::memory_order_acquire)) {
      HandlerEx hx;
      {
        std::lock_guard lock(handler_mutex_);
        hx = handler_ex_;
      }
      if (hx) { hx(p, n, recovered); return; }
    }
    if (handler_) handler_(p, n);
  }
  void dispatch_recovered(const std::vector<std::vector<uint8_t>>& recovered) {
    swfec_recovered_ += recovered.size();
    for (const auto& d : recovered) dispatch_packet(d.data(), d.size(), true);
  }
  void receive_shard(DatagramView d, const Answer& caps) {
    dispatch_packet(d.data(), d.size(), false);
    if (caps.swfec) dispatch_recovered(sliding_dec_.on_shard(d.data(), d.size(), caps.idle));
  }
  bool verify_pong(const Common& c, uint32_t stamp, int64_t now) {
    std::function<void()> callback;
    {
      std::lock_guard lock(peer_mutex_);
      auto& ping = pending_pings_[c.seq % pending_pings_.size()];
      if (!ping || ping->seq != c.seq || uint32_t(ping->at) != stamp) return false;
      const double rtt = double(now - ping->at) / 1000;
      ping.reset();
      if (rtt < 0 || rtt > (locked_ ? 3000 : 750)) return false;
      relay_verified_us_ = now;
      ++pongs_;
      const double old = rtt_ms_.load();
      rtt_ms_ = old <= 0 ? std::max(rtt, 0.001) : old + 0.2 * (rtt - old);
      if (!locked_) {
        next_bind_us_ = now + 5000000;
        locked_ = true;
        callback = std::move(on_locked_);
      }
    }
    if (callback) callback();
    return true;
  }
  bool receive_payload(const Common& c, const std::vector<uint8_t>& d) {
    if (!locked_ || (session_ && session_ != c.session)) return false;
    const auto caps = negotiated();
    sliding_dec_.set_swrs(caps.swrs);
    switch (c.type) {
      case Type::feedback:
        if (!valid_control(d, caps) || !accept_session(c.session)) return false;
        dispatch_packet(d.data(), d.size(), false);
        return true;
      case Type::shard:
        if (!decode_shard(d.data(), d.size(), caps.idle) || !accept_session(c.session)) return false;
        receive_shard(d, caps);
        return true;
      case Type::bundle: {
        if (!caps.pack) return false;
        const auto b = decode_bundle(d.data(), d.size(), caps.idle);
        if (!b || !accept_session(c.session)) return false;
        for (size_t i = 0; i < b->count; ++i) receive_shard(b->shards[i], caps);
        return true;
      }
      case Type::window_parity:
        if (!caps.swfec || !decode_window_parity(d.data(), d.size(), caps.swrs) ||
            !accept_session(c.session)) return false;
        dispatch_recovered(sliding_dec_.on_parity(d.data(), d.size(), caps.idle));
        return true;
      default: return false;
    }
  }
  void receive_loop() {
    uint8_t buffer[max_udp_payload + 1];
    std::mt19937 rng(12345);
    int dropping = 0;
    while (running_) {
      sockaddr_in6 from{}; int len = sizeof(from);
      const int n = recvfrom(socket_, reinterpret_cast<char*>(buffer), sizeof(buffer), 0,
                             reinterpret_cast<sockaddr*>(&from), &len);
      if (n <= 0 || size_t(n) > max_udp_payload || from.sin6_family != AF_INET6) continue;
      {
        std::lock_guard lock(peer_mutex_);
        if (!configured_ || !same_address(relay_address_, from)) continue;
      }
      if (is_relay_control(buffer, size_t(n))) { on_relay_reply(buffer, size_t(n)); continue; }
      if (!relay_ready()) continue;
      if (loss_permille_ > 0) {
        if (dropping > 0) { --dropping; continue; }
        if (int(rng() % 1000) < loss_permille_) { dropping = loss_burst_ - 1; continue; }
      }
      const auto head = decode_envelope_head(buffer, size_t(n));
      if (!head || head->direction != recv_dir_ || !replay_.check(head->counter)) continue;
      auto plain = recv_aead_.open(buffer, size_t(n));
      if (!plain) continue;
      replay_.accept(head->counter);
      const auto c = decode_common(plain->data(), plain->size());
      if (!c) continue;
      const int64_t now = link_now_us();
      if (c->type == Type::ping || c->type == Type::pong) {
        // v1 reserves session zero for path proof (before media negotiation).
        if (c->session != 0) continue;
        if (c->type == Type::ping) {
          (*plain)[3] = uint8_t(Type::pong);
          if (!seal_send(plain->data(), plain->size(), from)) continue;
        } else if (!verify_pong(*c, uint32_t(detail::get(plain->data() + common_size, 4)), now)) continue;
      } else if (!receive_payload(*c, *plain)) continue;
      ++received_;
      last_heard_us_ = now;
    }
  }
  void send_binds(int64_t now) {
    if (now < next_bind_us_.load()) return;
    std::lock_guard lock(peer_mutex_);
    if (!configured_ || now < next_bind_us_.load()) return;
    if (relay_refused_.load()) {
      ++bind_generation_;
      relay_bound_ = false;
      relay_peer_bound_ = false;
      relay_bound_generation_ = relay_peer_bound_generation_ = 0;
    }
    const auto d = encode_relay_bind(relay_role_, relay_token_, ++bind_nonce_, relay_user_, relay_pass_);
    if (!raw_send(d.data(), d.size(), relay_address_)) ++send_failures_;
    next_bind_us_ = now + (locked_ ? 5000000 : 200000);
  }
  void send_ping(int64_t now, uint32_t seq) {
    std::lock_guard lock(peer_mutex_);
    if (!configured_ || !relay_ready()) return;
    auto ping = encode_ping(Type::ping, 0, seq, uint32_t(now));
    if (seal_send(ping.data(), ping.size(), relay_address_))
      pending_pings_[seq % pending_pings_.size()] = Ping{seq, now};
  }
  static void account_shard(WireCost& cost, const ShardHeader& h, PacedClass cls) {
    if (cls == PacedClass::repair) cost.repairs += h.len;
    else if (h.index >= h.k) cost.rs += h.len;
    else {
      const size_t count = (h.size + max_shard_payload - 1) / max_shard_payload;
      const size_t first = (count / h.blocks) * h.block + std::min<size_t>(h.block, count % h.blocks);
      const size_t offset = (first + h.index) * h.len;
      // Padding is a transport cost, not an encoder byte.
      if (offset < h.size) cost.media += std::min<size_t>(h.len, h.size - offset);
    }
  }
  void feed_sliding(std::span<const PacedPacket> group, const Answer& caps, int64_t now, uint64_t epoch) {
    if (!caps.swfec) return;
    std::lock_guard lock(fec_mutex_);
    if (!sliding_fec_active(swfec_loss_, swfec_burst_) || epoch != queue_epoch_.load()) return;
    sliding_enc_.set_swrs(caps.swrs);
    for (const auto& pkt : group) {
      auto parity = sliding_enc_.on_shard(pkt.bytes.data(), pkt.bytes.size(), session_,
                                         swfec_loss_, swfec_burst_, caps.idle);
      if (parity.empty()) continue;
      std::lock_guard queue_lock(queue_mutex_);
      for (auto& d : parity) pacer_.enqueue_class(std::move(d), PacedClass::swfec_parity, now);
    }
  }
  void transmit_ready(std::span<PacedPacket> ready, uint32_t& seq, uint32_t rate, uint64_t epoch) {
    const auto caps = negotiated();
    while (!ready.empty() && epoch == queue_epoch_.load()) {
      const auto& first = ready.front();
      if (first.cls == PacedClass::swfec_parity) {
        std::lock_guard lock(fec_mutex_);
        if (sliding_fec_active(swfec_loss_, swfec_burst_) &&
            seal_send(first.bytes.data(), first.bytes.size(), relay_address_, datagram_priority(first.bytes))) {
          const auto payload = first.bytes.size() - parity_header_size;
          budget_->charge(link_now_us(), {0, 0, payload, 0, first.wire_bytes - payload});
          swfec_sent_bytes_ += first.wire_bytes;
        }
        ready = ready.subspan(1);
        continue;
      }
      // Only inspect packets the pacer has already released on this wake.
      // Sequence numbers are committed per inner shard after one successful seal/send.
      BundleView b{session_.load(), seq, 0};
      size_t packed = bundle_header_size, payload = 0;
      std::array<ShardHeader, max_bundle_shards> headers;
      WireCost cost;
      const uint32_t tx_ms = uint32_t(link_now_us() / 1000);
      for (auto& pkt : ready) {
        if (b.count && (!caps.pack || b.count == max_bundle_shards || pkt.cls != first.cls ||
                        packed + 2 + pkt.bytes.size() > max_plaintext)) break;
        const auto h = decode_shard(pkt.bytes.data(), pkt.bytes.size(), caps.idle);
        if (!h || (b.count && !same_bundle_class(headers[0], *h))) break;
        headers[b.count] = *h;
        set_shard_sequence(pkt.bytes, seq + uint32_t(b.count));
        set_shard_capture_ms(pkt.bytes, tx_ms);
        b.shards[b.count++] = pkt.bytes;
        packed += 2 + pkt.bytes.size();
        payload += h->len;
        account_shard(cost, *h, pkt.cls);
      }
      if (!b.count) { ++send_failures_; ready = ready.subspan(1); continue; }
      const auto group = ready.first(b.count);
      const auto bundle = b.count > 1 ? encode_bundle(b, caps.idle) : std::vector<uint8_t>{};
      const auto& d = b.count > 1 ? bundle : first.bytes;
      const std::span<const ShardHeader> originals(headers.data(), first.cls == PacedClass::repair ? 0 : b.count);
      if (seal_send(d.data(), d.size(), relay_address_, datagram_priority(first.bytes))) {
        const int64_t now = link_now_us();
        cost.transport_overhead = rdpt_wire_bytes(d.size()) - cost.wire_bytes();
        budget_->charge(now, cost, originals);
        payload_sent_bytes_ += payload;
        seq += uint32_t(b.count);
        if (b.count > 1) {
          ++bundles_sent_;
          std::lock_guard lock(queue_mutex_);
          if (epoch == queue_epoch_.load()) pacer_.account_bundle(group, rdpt_wire_bytes(d.size()), rate);
        }
        feed_sliding(group, caps, now, epoch);
      } else if (!originals.empty()) {
        budget_->abandon_originals(link_now_us(), originals);
      }
      ready = ready.subspan(b.count);
    }
  }
  void send_loop() {
    timeBeginPeriod(1);
    int64_t last_ping = 0;
    uint32_t ping_seq = 0, shard_seq = 0;
    while (running_) {
      const int64_t now = link_now_us();
      send_binds(now);
      const int64_t ping_interval = !locked_ ? 50000 : idle_ ? 1000000 : 250000;
      if (now - last_ping >= ping_interval) {
        send_ping(now, ping_seq++);
        last_ping = now;
      }
      int64_t wait_us = 1000;
      if (locked_ && relay_ready()) {
        const uint32_t rate = pacing_bps_.load();
        std::vector<PacedPacket> ready;
        uint64_t epoch;
        {
          std::lock_guard lock(queue_mutex_);
          epoch = queue_epoch_.load();
          const auto before = pacer_.expired_swfec();
          ready = pacer_.take_ready(now, rate, negotiated().pack, budget_.get());
          swfec_expired_ += pacer_.expired_swfec() - before;
        }
        if (!ready.empty()) transmit_ready(ready, shard_seq, rate, epoch);
        std::unique_lock lock(queue_mutex_);
        if (pacer_.queued_packets()) wait_us = rate ? pacer_.next_send_us() - link_now_us() : 0;
        else {
          // An empty queue needs no periodic pacer tick. A new enqueue,
          // idle transition or stop wakes this wait immediately.
          const bool was_idle = idle_;
          const auto next_ping = last_ping + (was_idle ? 1000000 : 250000);
          const auto due = std::min(next_bind_us_.load(), next_ping);
          queue_wake_.wait_for(lock, std::chrono::microseconds(due - link_now_us()), [this, was_idle] {
            return !running_ || idle_ != was_idle || pacer_.queued_packets() != 0;
          });
          continue;
        }
      }
      if (wait_us > 100) std::this_thread::sleep_for(std::chrono::milliseconds(1));
      else if (wait_us > 0) std::this_thread::yield();
    }
    timeEndPeriod(1);
  }

  Aead send_aead_, recv_aead_;
  const uint8_t send_dir_, recv_dir_;
  bool wsa_ = false;
  SOCKET socket_ = INVALID_SOCKET;
  uint16_t port_ = 0;
  Handler handler_;
  std::mutex handler_mutex_;
  std::atomic<bool> has_handler_ex_{false};
  HandlerEx handler_ex_;
  std::atomic<bool> running_{false}, locked_{false};
  std::thread receiver_, sender_;
  std::mutex seal_mutex_;
  uint64_t counter_ = 0;
  ReplayWindow replay_;
  mutable std::mutex peer_mutex_;
  bool configured_ = false;
  sockaddr_in6 relay_address_{};
  struct Ping { uint32_t seq; int64_t at; };
  std::array<std::optional<Ping>, 16> pending_pings_;
  std::function<void()> on_locked_;
  RelayToken relay_token_{};
  uint8_t relay_role_ = relay_host;
  std::string relay_user_, relay_pass_;
  uint64_t bind_nonce_ = 0;
  std::atomic<uint64_t> bind_generation_{0};
  std::atomic<int64_t> next_bind_us_{0};
  std::atomic<bool> relay_bound_{false}, relay_peer_bound_{false};
  std::atomic<uint64_t> relay_bound_generation_{0}, relay_peer_bound_generation_{0};
  std::atomic<int> relay_refused_{0};
  std::atomic<double> rtt_ms_{0};
  std::atomic<int64_t> last_heard_us_{0}, relay_verified_us_{0};
  std::atomic<uint64_t> sent_bytes_{0}, payload_sent_bytes_{0}, swfec_sent_bytes_{0}, swfec_expired_{0}, received_{0}, pongs_{0};
  mutable std::mutex queue_mutex_;
  std::condition_variable queue_wake_;
  UnifiedPacer pacer_;
  std::atomic<uint64_t> queue_epoch_{0};
  std::atomic<uint32_t> pacing_bps_{0};
  std::atomic<int> loss_permille_{0}, loss_burst_{1};
  std::atomic<Answer> features_{Answer{}};
  std::atomic<uint32_t> session_{0};
  std::atomic<bool> idle_{false};
  std::atomic<int64_t> last_feedback_us_{-1};
  std::atomic<uint64_t> bundles_sent_{0}, send_failures_{0};
  std::shared_ptr<ProtectionBudget> budget_ = std::make_shared<ProtectionBudget>();
  std::atomic<uint64_t> swfec_recovered_{0};
  std::mutex fec_mutex_;
  double swfec_loss_ = 0.0, swfec_burst_ = 4.0;
  SlidingFecEncoder sliding_enc_;
  SlidingFecDecoder sliding_dec_;
};
}  // namespace rdpplus::rdpt
#endif
