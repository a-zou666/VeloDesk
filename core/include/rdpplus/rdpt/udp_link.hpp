#pragma once
// RDPT Windows transport. All encrypted packets go through the configured relay.
// An authenticated round trip selects one endpoint for the lifetime of the link.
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
  void queue(std::vector<std::vector<uint8_t>> datagrams, bool urgent = false) {
    std::lock_guard lock(queue_mutex_);
    for (const auto& d : datagrams) queued_bytes_ += d.size();
    if (urgent) for (auto it = datagrams.rbegin(); it != datagrams.rend(); ++it) queue_.push_front(std::move(*it));
    else for (auto& d : datagrams) queue_.push_back(std::move(d));
  }
  size_t queued_bytes() const { std::lock_guard lock(queue_mutex_); return queued_bytes_; }
  void clear_queue() { std::lock_guard lock(queue_mutex_); queue_.clear(); queued_bytes_ = 0; }
  void set_pacing_bps(uint32_t bps) { pacing_bps_ = bps; }
  void set_v2_options(bool prio, bool swfec) { prio_enabled_ = prio; swfec_enabled_ = swfec; }
  void set_swfec_loss(double loss, double burst) {
    std::lock_guard lock(fec_mutex_);
    swfec_loss_ = std::clamp(loss, 0.0, 1.0);
    swfec_burst_ = std::clamp(burst, 1.0, 64.0);
  }
  uint64_t swfec_recovered() const { return swfec_recovered_.load(); }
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
        for (const auto& d : rec) if (handler_) handler_(d.data(), d.size());
      } else {
        if (!locked_) continue;
        if (handler_) handler_(plain->data(), plain->size());
        if (c->type == Type::shard && swfec_enabled_) {
          auto rec = sliding_dec_.on_shard(plain->data(), plain->size());
          swfec_recovered_ += rec.size();
          for (const auto& d : rec) if (handler_) handler_(d.data(), d.size());
        }
      }
      ++received_; last_heard_us_ = now;
    }
  }
  void send_binds(int64_t now) {
    std::vector<std::pair<std::vector<uint8_t>, sockaddr_in6>> out;
    {
      std::lock_guard lock(peer_mutex_);
      if (!configured_ || relay_refused_ || now < next_bind_us_) return;
      for (size_t i = 0; i < endpoints_.size(); ++i) {
        if (selected_ && i != *selected_) continue;
        out.push_back({encode_relay_bind(relay_role_, relay_token_, ++bind_nonce_, relay_user_, relay_pass_), endpoints_[i].address});
      }
      next_bind_us_ = now + (locked_ ? 5000000 : 200000);
    }
    for (const auto& [d, to] : out) raw_send(d.data(), d.size(), to);
  }
  void send_loop() {
    timeBeginPeriod(1);
    int64_t last = link_now_us(), next_ping = 0; double tokens = 0; uint32_t ping_seq = 0, shard_seq = 0;
    while (running_) {
      const int64_t now = link_now_us();
      const double dt = double(now - last) / 1e6; last = now;
      const uint32_t rate = pacing_bps_.load();
      const double capacity = rate ? std::clamp(rate / 8.0 * 0.025, 4500.0, 50000.0) : 24000.0;
      tokens = std::min(capacity, tokens + (rate ? rate / 8.0 * 1.015 : 1e12) * dt);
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
      std::optional<sockaddr_in6> to;
      { std::lock_guard lock(peer_mutex_); if (selected_ && !relay_refused_) to = endpoints_[*selected_].address; }
      if (to) {
        std::deque<std::vector<uint8_t>> ready;
        { std::lock_guard lock(queue_mutex_);
          while (!queue_.empty() && (rate == 0 || tokens >= double(queue_.front().size() + envelope_overhead + 48))) {
            tokens -= double(queue_.front().size() + envelope_overhead + 48);
            queued_bytes_ -= queue_.front().size(); ready.push_back(std::move(queue_.front())); queue_.pop_front();
          }
        }
        for (auto& d : ready) {
          const bool shard = set_shard_sequence(d, shard_seq);
          set_shard_capture_ms(d, uint32_t(now / 1000));
          if (seal_send(d.data(), d.size(), *to, datagram_priority(d)) && shard) {
            ++shard_seq;
            if (swfec_enabled_) {
              std::vector<std::vector<uint8_t>> parity;
              const auto common = decode_common(d.data(), d.size());
              if (common) {
                std::lock_guard lock(fec_mutex_);
                const double swfec_loss = swfec_loss_;
                const double swfec_burst = swfec_burst_;
                if (swfec_loss >= 0.005)
                  parity = sliding_enc_.on_shard(d.data(), d.size(), common->session,
                                                 swfec_loss, swfec_burst);
              }
              for (const auto& p : parity) {
                if (seal_send(p.data(), p.size(), *to, 2))
                  tokens -= double(p.size() + envelope_overhead + 48);
              }
            }
          }
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    timeEndPeriod(1);
  }

  Aead send_aead_, recv_aead_;
  const uint8_t send_dir_, recv_dir_;
  bool wsa_ = false;
  SOCKET socket_ = INVALID_SOCKET;
  uint16_t port_ = 0;
  Handler handler_;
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
  int64_t next_bind_us_ = 0;
  std::atomic<bool> relay_bound_{false}, relay_peer_bound_{false};
  std::atomic<int> relay_refused_{0};
  std::atomic<double> rtt_ms_{0};
  std::atomic<int64_t> last_heard_us_{0}, relay_verified_us_{0};
  std::atomic<uint64_t> sent_bytes_{0}, received_{0}, pongs_{0};
  mutable std::mutex queue_mutex_;
  std::deque<std::vector<uint8_t>> queue_;
  size_t queued_bytes_ = 0;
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
