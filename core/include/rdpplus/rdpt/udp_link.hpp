#pragma once
// RDPT Windows transport. All encrypted packets go through the configured relay.
// An authenticated round trip selects one endpoint for the lifetime of the link.
#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <vector>
#include "rdpplus/rdpt/envelope.hpp"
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
  return datagram_size + envelope_overhead + 48;
}

inline PacedClass classify_paced_packet(const std::vector<uint8_t>& d, bool urgent = false) {
  auto c = decode_common(d.data(), d.size());
  if (!c) return urgent ? PacedClass::repair : PacedClass::t0;
  if (c->type == Type::window_parity) return PacedClass::swfec_parity;
  if (c->type == Type::shard) {
    auto h = decode_shard(d.data(), d.size());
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
  static constexpr int64_t t1_max_age_us = 120000;
  static constexpr size_t t1_backup_min_bytes = 9600;

  void enqueue(std::vector<uint8_t> datagram, bool urgent, int64_t now_us) {
    const PacedClass cls = classify_paced_packet(datagram, urgent);
    enqueue_class(std::move(datagram), cls, now_us);
  }
  void enqueue_class(std::vector<uint8_t> datagram, PacedClass cls, int64_t now_us) {
    PacedPacket pkt;
    pkt.wire_bytes = rdpt_wire_bytes(datagram.size());
    pkt.bytes = std::move(datagram);
    pkt.cls = cls;
    pkt.order = next_order_++;
    pkt.enqueued_us = now_us;
    queued_bytes_ += pkt.wire_bytes;
    queues_[size_t(cls)].push_back(std::move(pkt));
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
      if (!too_old && !backed_up) break;
      queued_bytes_ -= q.front().wire_bytes;
      q.pop_front();
      ++dropped;
    }
    expired_swfec_ += dropped;
    return dropped;
  }
  size_t expire_stale_t1(int64_t now_us, uint32_t pacing_bps) {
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
  std::vector<PacedPacket> take_ready(int64_t now_us, uint32_t pacing_bps) {
    std::vector<PacedPacket> ready;
    expire_stale_swfec(now_us, pacing_bps);
    expire_stale_t1(now_us, pacing_bps);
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
    while (ready.size() < max_packets_per_wake) {
      size_t pick = size_t(PacedClass::count);
      for (size_t i = 0; i < size_t(PacedClass::count); ++i) {
        if (!queues_[i].empty()) { pick = i; break; }
      }
      if (pick == size_t(PacedClass::count)) break;
      if (pacing_bps > 0 && next_send_us_ > now_us) break;
      PacedPacket pkt = std::move(queues_[pick].front());
      queues_[pick].pop_front();
      queued_bytes_ -= pkt.wire_bytes;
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
  void clear() {
    for (auto& q : queues_) q.clear();
    started_t1_frames_.clear();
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

 private:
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
  uint64_t next_order_ = 0;
  uint64_t expired_swfec_ = 0;
  uint64_t expired_t1_ = 0;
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
    running_ = false;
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
    for (const auto& c : relays) if (auto a = to_sockaddr(c); a && c.port && endpoints_.size() < max_relays) {
      if (std::none_of(endpoints_.begin(), endpoints_.end(), [&](const Endpoint& e) { return same_address(e.address, *a); }))
        endpoints_.push_back({*a});
    }
    if (endpoints_.empty()) return false;
    relay_token_ = token; relay_role_ = role; relay_user_ = std::move(username); relay_pass_ = std::move(password);
    configured_ = true;
    next_bind_us_.store(0, std::memory_order_release);
    return true;
  }
  bool locked() const { return locked_.load(); }
  std::optional<Candidate> peer() const {
    std::lock_guard lock(peer_mutex_);
    return selected_ ? std::optional<Candidate>(from_sockaddr(endpoints_[*selected_].address)) : std::nullopt;
  }
  bool relayed() const { return locked(); }
  bool relay_bound() const { return relay_bound_.load(); }
  bool relay_peer_bound() const { return relay_peer_bound_.load(); }
  int relay_refused() const { return relay_refused_.load(); }
  std::string path_kind() const {
    std::lock_guard lock(peer_mutex_);
    return selected_ ? (v4_mapped(endpoints_[*selected_].address.sin6_addr) ? "relay4" : "relay6") : "-";
  }
  double rtt_ms() const { return rtt_ms_.load(); }
  int64_t last_heard_us() const { return last_heard_us_.load(); }
  int64_t last_relay_verified_us() const { return relay_verified_us_.load(); }
  bool send_now(const std::vector<uint8_t>& datagram) {
    sockaddr_in6 to{};
    { std::lock_guard lock(peer_mutex_); if (!selected_) return false; to = endpoints_[*selected_].address; }
    return seal_send(datagram.data(), datagram.size(), to, datagram_priority(datagram));
  }
  void set_packet_handler_ex(HandlerEx handler) {
    std::lock_guard lock(handler_mutex_);
    has_handler_ex_.store(bool(handler), std::memory_order_release);
    handler_ex_ = std::move(handler);
  }
  bool open_ex(HandlerEx handler) {
    set_packet_handler_ex(std::move(handler));
    return open({});
  }
  void queue(std::vector<std::vector<uint8_t>> datagrams, bool urgent = false) {
    const int64_t now = link_now_us();
    std::lock_guard lock(queue_mutex_);
    for (auto& d : datagrams) pacer_.enqueue(std::move(d), urgent, now);
  }
  size_t queued_bytes() const { std::lock_guard lock(queue_mutex_); return pacer_.queued_bytes(); }
  void clear_queue() {
    std::lock_guard lock(queue_mutex_);
    pacer_.clear();
    queue_epoch_.fetch_add(1, std::memory_order_release);
  }
  void set_pacing_bps(uint32_t bps) { pacing_bps_ = bps; }
  void set_v2_options(bool prio, bool swfec) { prio_enabled_ = prio; swfec_enabled_ = swfec; }
  void set_swfec_loss(double loss, double burst) {
    std::lock_guard lock(fec_mutex_);
    swfec_loss_ = std::clamp(loss, 0.0, 1.0);
    swfec_burst_ = std::clamp(burst, 1.0, 64.0);
  }
  uint64_t swfec_recovered() const { return swfec_recovered_.load(); }
  uint64_t swfec_sent_bytes() const { return swfec_sent_bytes_.load(); }
  uint64_t swfec_expired() const { return swfec_expired_.load(); }
  uint64_t payload_sent_bytes() const { return payload_sent_bytes_.load(); }
  uint64_t sent_bytes() const { return sent_bytes_.load(); }
  uint64_t received_packets() const { return received_.load(); }
  uint64_t pongs() const { return pongs_.load(); }
  void simulate_loss(int permille, int burst = 1) { loss_permille_ = std::clamp(permille, 0, 1000); loss_burst_ = std::max(1, burst); }

 private:
  struct Endpoint { sockaddr_in6 address; bool bound = false, paired = false; };
  bool raw_send(const uint8_t* p, size_t n, const sockaddr_in6& to) {
    if (n > size_t(INT_MAX)) return false;
    return sendto(socket_, reinterpret_cast<const char*>(p), int(n), 0,
                  reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == int(n);
  }
  uint8_t datagram_priority(const std::vector<uint8_t>& d) const {
    if (!prio_enabled_) return 0;
    auto c = decode_common(d.data(), d.size());
    if (!c) return 0;
    if (c->type == Type::ping || c->type == Type::pong || c->type == Type::feedback) return 0;
    if (c->type == Type::window_parity) return 2;
    if (c->type == Type::shard) {
      auto h = decode_shard(d.data(), d.size());
      if (!h) return 0;
      if (h->index >= h->k) return 2;
      return h->droppable() && !h->key() && !h->recovery() ? 3 : 1;
    }
    return 0;
  }
  bool seal_send(const uint8_t* p, size_t n, const sockaddr_in6& to, uint8_t prio = 0) {
    std::lock_guard lock(seal_mutex_);
    auto sealed = send_aead_.seal(send_dir_, ++counter_, p, n, prio);
    if (sealed.empty()) return false;
    const bool ok = raw_send(sealed.data(), sealed.size(), to);
    if (ok) sent_bytes_ += sealed.size() + 48;
    return ok;
  }
  std::optional<size_t> endpoint_index(const sockaddr_in6& from) const {
    for (size_t i = 0; i < endpoints_.size(); ++i) if (same_address(endpoints_[i].address, from)) return i;
    return std::nullopt;
  }
  void on_relay_reply(const uint8_t* p, size_t n, size_t i) {
    auto reply = decode_relay_reply(p, n);
    std::lock_guard lock(peer_mutex_);
    if (!reply || reply->token != relay_token_ || reply->role != relay_role_ || (selected_ && *selected_ != i)) return;
    if (reply->type == RelayType::refused) { relay_refused_ = reply->value ? reply->value : 255; return; }
    endpoints_[i].bound = true; endpoints_[i].paired = reply->value != 0;
    if (!selected_ || *selected_ == i) {
      relay_bound_ = true; relay_peer_bound_ = endpoints_[i].paired;
    }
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
  void receive_loop() {
    uint8_t buffer[2048]; std::mt19937 rng(12345); int dropping = 0;
    while (running_) {
      sockaddr_in6 from{}; int len = sizeof(from);
      const int n = recvfrom(socket_, reinterpret_cast<char*>(buffer), sizeof(buffer), 0,
                             reinterpret_cast<sockaddr*>(&from), &len);
      if (n <= 0 || from.sin6_family != AF_INET6) continue;
      std::optional<size_t> i;
      { std::lock_guard lock(peer_mutex_); i = endpoint_index(from); if (!i || (selected_ && *selected_ != *i)) continue; }
      if (is_relay_control(buffer, size_t(n))) { on_relay_reply(buffer, size_t(n), *i); continue; }
      { std::lock_guard lock(peer_mutex_); if (!endpoints_[*i].bound || !endpoints_[*i].paired || relay_refused_) continue; }
      if (loss_permille_ > 0) {
        if (dropping > 0) { --dropping; continue; }
        if (int(rng() % 1000) < loss_permille_) { dropping = loss_burst_ - 1; continue; }
      }
      auto head = decode_envelope_head(buffer, size_t(n));
      if (!head || head->direction != recv_dir_ || !replay_.check(head->counter)) continue;
      auto plain = recv_aead_.open(buffer, size_t(n));
      if (!plain) continue;
      auto c = decode_common(plain->data(), plain->size());
      if (!c) continue;
      replay_.accept(head->counter);
      const int64_t now = link_now_us();
      if (c->type == Type::ping && plain->size() == common_size + 4) {
        auto pong = *plain; pong[3] = uint8_t(Type::pong); seal_send(pong.data(), pong.size(), from, 0);
      } else if (c->type == Type::pong && plain->size() == common_size + 4) {
        const uint32_t sent = uint32_t(detail::get(plain->data() + common_size, 4));
        const double rtt = double(uint32_t(uint32_t(now) - sent)) / 1000.0;
        bool has_selection = false;
        {
          std::lock_guard lock(peer_mutex_);
          has_selection = selected_.has_value();
        }
        if (rtt > (has_selection ? 3000 : 750)) continue;
        {
          std::lock_guard lock(peer_mutex_);
          if (!selected_) { selected_ = *i; locked_ = true; }
          relay_bound_ = endpoints_[*i].bound; relay_peer_bound_ = endpoints_[*i].paired;
        }
        relay_verified_us_ = now; ++pongs_;
        const double old = rtt_ms_.load(); rtt_ms_ = old <= 0 ? std::max(rtt, 0.001) : old + 0.2 * (rtt - old);
      } else if (c->type == Type::window_parity && swfec_enabled_) {
        if (!locked_) continue;
        auto rec = sliding_dec_.on_parity(plain->data(), plain->size());
        swfec_recovered_ += rec.size();
        for (const auto& d : rec) dispatch_packet(d.data(), d.size(), true);
      } else {
        if (!locked_) continue;
        dispatch_packet(plain->data(), plain->size(), false);
        if (c->type == Type::shard && swfec_enabled_) {
          auto rec = sliding_dec_.on_shard(plain->data(), plain->size());
          swfec_recovered_ += rec.size();
          for (const auto& d : rec) dispatch_packet(d.data(), d.size(), true);
        }
      }
      ++received_; last_heard_us_ = now;
    }
  }
  void send_binds(int64_t now) {
    if (now < next_bind_us_.load(std::memory_order_relaxed)) return;
    std::vector<std::pair<std::vector<uint8_t>, sockaddr_in6>> out;
    {
      std::lock_guard lock(peer_mutex_);
      if (!configured_ || relay_refused_) return;
      for (size_t i = 0; i < endpoints_.size(); ++i) {
        if (selected_ && i != *selected_) continue;
        out.push_back({encode_relay_bind(relay_role_, relay_token_, ++bind_nonce_, relay_user_, relay_pass_), endpoints_[i].address});
      }
      next_bind_us_.store(now + (locked_ ? 5000000 : 200000), std::memory_order_relaxed);
    }
    for (const auto& [d, to] : out) raw_send(d.data(), d.size(), to);
  }
  void send_loop() {
    timeBeginPeriod(1);
    int64_t next_ping = 0; uint32_t ping_seq = 0, shard_seq = 0;
    int64_t next_send_due_us = 0;
    uint64_t seen_queue_epoch = queue_epoch_.load(std::memory_order_acquire);
    uint32_t last_rate = 0;
    while (running_) {
      const int64_t now = link_now_us();
      const uint32_t rate = pacing_bps_.load(std::memory_order_relaxed);
      const uint64_t epoch = queue_epoch_.load(std::memory_order_acquire);
      if (epoch != seen_queue_epoch || rate != last_rate) {
        seen_queue_epoch = epoch;
        last_rate = rate;
        next_send_due_us = 0;
      }
      send_binds(now);
      if (now >= next_ping) {
        std::vector<sockaddr_in6> targets;
        { std::lock_guard lock(peer_mutex_);
          for (size_t i = 0; i < endpoints_.size(); ++i)
            if ((!selected_ || *selected_ == i) && endpoints_[i].bound && endpoints_[i].paired && !relay_refused_)
              targets.push_back(endpoints_[i].address);
        }
        for (const auto& to : targets) {
          auto ping = encode_ping(Type::ping, 0, ping_seq++, uint32_t(now)); seal_send(ping.data(), ping.size(), to, datagram_priority(ping));
        }
        next_ping = now + (locked_ ? 250000 : 50000);
      }
      bool has_more = false;
      int64_t wait_us = 1000;
      if (rate > 0 && now < next_send_due_us) {
        has_more = true;
        wait_us = next_send_due_us - now;
      } else {
        std::optional<sockaddr_in6> to;
        { std::lock_guard lock(peer_mutex_); if (selected_ && !relay_refused_) to = endpoints_[*selected_].address; }
        if (to) {
          std::vector<PacedPacket> ready;
          size_t expired = 0;
          {
            std::lock_guard lock(queue_mutex_);
            const uint64_t before = pacer_.expired_swfec();
            ready = pacer_.take_ready(now, rate);
            expired = size_t(pacer_.expired_swfec() - before);
            has_more = pacer_.queued_packets() > 0;
            if (has_more) {
              next_send_due_us = rate > 0 ? pacer_.next_send_us() : 0;
              wait_us = rate > 0 ? (next_send_due_us - now) : 0;
            } else {
              next_send_due_us = 0;
            }
          }
          if (expired) swfec_expired_ += expired;
          for (auto& pkt : ready) {
            const bool shard = set_shard_sequence(pkt.bytes, shard_seq);
            set_shard_capture_ms(pkt.bytes, uint32_t(now / 1000));
            const auto common = decode_common(pkt.bytes.data(), pkt.bytes.size());
            if (seal_send(pkt.bytes.data(), pkt.bytes.size(), *to, datagram_priority(pkt.bytes))) {
              if (shard) {
                ++shard_seq;
                if (auto h = decode_shard(pkt.bytes.data(), pkt.bytes.size())) payload_sent_bytes_ += h->len;
                if (swfec_enabled_ && common) {
                  std::vector<std::vector<uint8_t>> parity;
                  {
                    std::lock_guard lock(fec_mutex_);
                    const double swfec_loss = swfec_loss_;
                    const double swfec_burst = swfec_burst_;
                    if (swfec_loss >= 0.008)
                      parity = sliding_enc_.on_shard(pkt.bytes.data(), pkt.bytes.size(), common->session,
                                                     swfec_loss, swfec_burst);
                  }
                  if (!parity.empty()) {
                    std::lock_guard lock(queue_mutex_);
                    for (auto& p : parity)
                      pacer_.enqueue_class(std::move(p), PacedClass::swfec_parity, now);
                    has_more = true;
                    next_send_due_us = rate > 0 ? pacer_.next_send_us() : 0;
                  }
                }
              } else if (common && common->type == Type::window_parity) {
                swfec_sent_bytes_ += pkt.wire_bytes;
              }
            }
          }
          if (has_more && rate > 0 && !ready.empty()) wait_us = next_send_due_us - link_now_us();
        }
      }
      if (!has_more || wait_us > 100) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      } else if (wait_us > 0) {
        std::this_thread::yield();
      }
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
  std::vector<Endpoint> endpoints_;
  std::optional<size_t> selected_;
  RelayToken relay_token_{};
  uint8_t relay_role_ = relay_host;
  std::string relay_user_, relay_pass_;
  uint64_t bind_nonce_ = 0;
  std::atomic<int64_t> next_bind_us_{0};
  std::atomic<bool> relay_bound_{false}, relay_peer_bound_{false};
  std::atomic<int> relay_refused_{0};
  std::atomic<double> rtt_ms_{0};
  std::atomic<int64_t> last_heard_us_{0}, relay_verified_us_{0};
  std::atomic<uint64_t> sent_bytes_{0}, payload_sent_bytes_{0}, swfec_sent_bytes_{0}, swfec_expired_{0}, received_{0}, pongs_{0};
  mutable std::mutex queue_mutex_;
  UnifiedPacer pacer_;
  std::atomic<uint64_t> queue_epoch_{0};
  std::atomic<uint32_t> pacing_bps_{0};
  std::atomic<int> loss_permille_{0}, loss_burst_{1};
  std::atomic<bool> prio_enabled_{false}, swfec_enabled_{false};
  std::atomic<uint64_t> swfec_recovered_{0};
  std::mutex fec_mutex_;
  double swfec_loss_ = 0.0, swfec_burst_ = 4.0;
  SlidingFecEncoder sliding_enc_;
  SlidingFecDecoder sliding_dec_;
};
}  // namespace rdpplus::rdpt
#endif
