#pragma once
// RDPT UDP path (Windows): one dual-stack socket, AES-GCM envelopes, STUN for the public
// address, connectivity checks to every candidate of the other side (the first authenticated
// answer picks the path), keepalive pings for RTT, and a token-bucket pacer so a key frame
// leaves as a short train instead of one burst that a shallow 4G buffer would drop.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <mstcpip.h>
#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "winmm.lib")
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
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
#include "rdpplus/rdpt/stun.hpp"
#include "rdpplus/rdpt/relay.hpp"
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
  return a.sin6_port == b.sin6_port && std::memcmp(&a.sin6_addr, &b.sin6_addr, sizeof(in6_addr)) == 0;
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

  // Binds the socket and starts receiving. The caller's packets go to handler on the receive thread.
  bool open(Handler handler) {
    if (!send_aead_.ok() || !recv_aead_.ok()) return false;
    socket_ = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (socket_ == INVALID_SOCKET) return false;
    DWORD off = 0; setsockopt(socket_, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof(off));
    int rcv = 4 << 20, snd = 1 << 20;
    setsockopt(socket_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcv), sizeof(rcv));
    setsockopt(socket_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&snd), sizeof(snd));
    DWORD timeout = 20; setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    // An ICMP "port unreachable" from a dead candidate must not fail later receives.
    BOOL report = FALSE; DWORD bytes = 0; WSAIoctl(socket_, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &bytes, nullptr, nullptr);
    sockaddr_in6 any{}; any.sin6_family = AF_INET6; any.sin6_addr = in6addr_any;
    if (bind(socket_, reinterpret_cast<sockaddr*>(&any), sizeof(any)) != 0) { closesocket(socket_); socket_ = INVALID_SOCKET; return false; }
    sockaddr_in6 bound{}; int len = sizeof(bound);
    getsockname(socket_, reinterpret_cast<sockaddr*>(&bound), &len);
    port_ = ntohs(bound.sin6_port);
    handler_ = std::move(handler);
    running_ = true;
    receiver_ = std::thread([this] { receive_loop(); });
    sender_ = std::thread([this] { send_loop(); });
    return true;
  }
  void stop() {
    if (running_.exchange(false)) {
      stun_cv_.notify_all();
      if (receiver_.joinable()) receiver_.join();
      if (sender_.joinable()) sender_.join();
    }
    if (socket_ != INVALID_SOCKET) { closesocket(socket_); socket_ = INVALID_SOCKET; }
  }
  uint16_t port() const { return port_; }

  // Addresses of the up interfaces with this socket's port; loopback only on request (tests).
  std::vector<Candidate> local_candidates(bool loopback = false) const {
    std::vector<Candidate> out;
    if (loopback) { out.push_back({"127.0.0.1", port_}); return out; }
    ULONG size = 16384; std::vector<uint8_t> buffer(size);
    auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG r = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, list, &size);
    if (r == ERROR_BUFFER_OVERFLOW) { buffer.resize(size); list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); r = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, list, &size); }
    if (r != NO_ERROR) return out;
    std::vector<Candidate> v4, v6;
    for (auto* a = list; a; a = a->Next) {
      if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL) continue;
      for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
        if (u->DadState != IpDadStatePreferred) continue;
        auto* sa = u->Address.lpSockaddr;
        char text[INET6_ADDRSTRLEN] = {};
        if (sa->sa_family == AF_INET) {
          auto* in = reinterpret_cast<sockaddr_in*>(sa);
          const auto* b = reinterpret_cast<const uint8_t*>(&in->sin_addr);
          if (b[0] == 127 || (b[0] == 169 && b[1] == 254)) continue;
          inet_ntop(AF_INET, &in->sin_addr, text, sizeof(text));
          v4.push_back({text, port_});
        } else if (sa->sa_family == AF_INET6) {
          auto* in = reinterpret_cast<sockaddr_in6*>(sa);
          const uint8_t* b = in->sin6_addr.u.Byte;
          if ((b[0] == 0xFE && (b[1] & 0xC0) == 0x80) || IN6_IS_ADDR_LOOPBACK(&in->sin6_addr) || v4_mapped(in->sin6_addr)) continue;
          if (u->SuffixOrigin == IpSuffixOriginRandom) continue;  // temporary privacy address
          inet_ntop(AF_INET6, &in->sin6_addr, text, sizeof(text));
          v6.push_back({text, port_});
        }
      }
    }
    for (size_t i = 0; i < v4.size() && out.size() < 6; ++i) out.push_back(v4[i]);
    for (size_t i = 0; i < v6.size() && out.size() < 9; ++i) out.push_back(v6[i]);
    return out;
  }

  // Server-reflexive addresses from STUN; blocks up to timeout_ms.
  std::vector<Candidate> stun(const std::vector<std::pair<std::string, uint16_t>>& servers, int timeout_ms) {
    std::vector<Candidate> found;
    if (servers.empty() || socket_ == INVALID_SOCKET) return found;
    std::mt19937_64 rng(std::random_device{}());
    size_t sent = 0;
    { std::lock_guard lock(stun_mutex_); stun_txns_.clear(); stun_found_.clear(); }
    for (const auto& [host, port] : servers) {
      addrinfo hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_DGRAM;
      addrinfo* result = nullptr;
      if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &result) != 0) continue;
      for (auto* ai = result; ai; ai = ai->ai_next) {
        sockaddr_in6 to{};
        if (ai->ai_family == AF_INET) {
          auto* in = reinterpret_cast<sockaddr_in*>(ai->ai_addr);
          to.sin6_family = AF_INET6; to.sin6_port = in->sin_port; to.sin6_addr.u.Byte[10] = 0xFF; to.sin6_addr.u.Byte[11] = 0xFF;
          std::memcpy(&to.sin6_addr.u.Byte[12], &in->sin_addr, 4);
        } else if (ai->ai_family == AF_INET6) to = *reinterpret_cast<sockaddr_in6*>(ai->ai_addr);
        else continue;
        std::array<uint8_t, 12> txn{};
        for (auto& b : txn) b = uint8_t(rng());
        { std::lock_guard lock(stun_mutex_); stun_txns_.push_back(txn); }
        auto req = stun_request(txn);
        for (int i = 0; i < 2; ++i) raw_send(req.data(), req.size(), to);
        ++sent;
      }
      freeaddrinfo(result);
    }
    std::unique_lock lock(stun_mutex_);
    stun_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return !running_ || stun_found_.size() >= std::min<size_t>(2, sent); });
    found = stun_found_;
    stun_txns_.clear();
    return found;
  }

  // Starts connectivity checks to the other side's candidates for probe_ms.
  void set_remote(const std::vector<Candidate>& candidates, int probe_ms = 8000) {
    std::lock_guard lock(peer_mutex_);
    remote_.clear();
    for (const auto& c : candidates) if (auto a = to_sockaddr(c)) remote_.push_back(*a);
    probe_until_us_ = link_now_us() + int64_t(probe_ms) * 1000;
  }
  // Relay (rdpplus/rdpt/relay.hpp): bind with the room's TURN credentials, then the relay is one
  // more candidate. A direct path always wins; the bound relay stays warm (a ping a second) so
  // that when the direct path goes silent for 0.8 s the stream continues through the relay.
  void set_relay(const std::vector<Candidate>& relays, const RelayToken& token, uint8_t role, std::string username, std::string password) {
    std::lock_guard lock(peer_mutex_);
    relays_.clear();
    for (const auto& c : relays) if (auto a = to_sockaddr(c); a && relays_.size() < max_relays) relays_.push_back(*a);
    relay_token_ = token; relay_role_ = role; relay_user_ = std::move(username); relay_pass_ = std::move(password);
    relay_active_.reset(); relay_bound_ = false; relay_peer_bound_ = false; relay_refused_ = 0; bind_unanswered_ = 0; next_bind_us_ = 0;
  }
  // Extra candidates to probe while already locked (the client's second network, "rdpt-second"):
  // pinging them opens this side's NAT so the client's cellular packets get in.
  void add_probe(const std::vector<Candidate>& candidates, int probe_ms = 8000) {
    std::lock_guard lock(peer_mutex_);
    extra_.clear();
    for (const auto& c : candidates) if (auto a = to_sockaddr(c); a && extra_.size() < max_candidates) extra_.push_back(*a);
    extra_until_us_ = link_now_us() + int64_t(probe_ms) * 1000;
  }
  bool locked() const { return locked_.load(); }
  std::optional<Candidate> peer() const { std::lock_guard lock(peer_mutex_); if (!locked_) return std::nullopt; return from_sockaddr(peer_); }
  bool relayed() const { std::lock_guard lock(peer_mutex_); return locked_ && is_relay(peer_); }
  bool relay_bound() const { return relay_bound_.load(); }
  bool relay_peer_bound() const { return relay_peer_bound_.load(); }
  int relay_refused() const { return relay_refused_.load(); }
  uint32_t path_changes() const { return path_changes_.load(); }
  // Kind of the current path for logs: lan4, ipv6, wan4, cgnat4, relay4, relay6 or "-".
  std::string path_kind() const {
    std::lock_guard lock(peer_mutex_);
    if (!locked_) return "-";
    if (is_relay(peer_)) return v4_mapped(peer_.sin6_addr) ? "relay4" : "relay6";
    return address_class(from_sockaddr(peer_).ip);
  }
  // Tests only: drop what arrives over the direct path or through the relay.
  void block_direct(bool on) { block_direct_ = on; }
  void block_relay(bool on) { block_relay_ = on; }
  void set_relay_degraded(bool on) { relay_degraded_ = on; }
  void set_failback_timing_ms(int64_t cooldown_base_ms, int64_t stable_ms) {
    std::lock_guard lock(peer_mutex_);
    failback_base_us_ = cooldown_base_ms * 1000;
    direct_stable_us_ = stable_ms * 1000;
  }
  double rtt_ms() const { return rtt_ms_.load(); }
  int64_t last_heard_us() const { return last_heard_us_.load(); }

  // Sealed and sent right away (feedback); false without a path.
  bool send_now(const std::vector<uint8_t>& datagram) {
    sockaddr_in6 to;
    { std::lock_guard lock(peer_mutex_); if (!locked_) return false; to = peer_; }
    return seal_send(datagram.data(), datagram.size(), to);
  }
  // Paced; repairs go first so they make the receiver's deadline.
  // both: also over the client's second network when it is alive (key frames and repairs:
  // the datagrams whose loss costs a stall), so a Wi-Fi hiccup does not freeze the picture.
  void queue(std::vector<std::vector<uint8_t>> datagrams, bool urgent = false, bool both = false) {
    std::lock_guard lock(queue_mutex_);
    for (auto& d : datagrams) queued_bytes_ += d.size();
    if (urgent) for (auto it = datagrams.rbegin(); it != datagrams.rend(); ++it) queue_.push_front({std::move(*it), both});
    else for (auto& d : datagrams) queue_.push_back({std::move(d), both});
  }
  // The client's second network (direction 3): alive = heard within 1.5 s and not the path in use.
  bool alt_alive() const { std::lock_guard lock(peer_mutex_); return alt_known_ && link_now_us() - alt_heard_us_ < 1500000 && !same_address(alt_peer_, peer_); }
  bool alt_seen() const { std::lock_guard lock(peer_mutex_); return alt_known_; }
  std::string alt_kind() const { std::lock_guard lock(peer_mutex_); return alt_known_ ? std::string(address_class(from_sockaddr(alt_peer_).ip)) : std::string("-"); }
  double alt_rtt_ms() const { return alt_rtt_ms_.load(); }
  uint64_t duplicate_bytes() const { return duplicate_bytes_.load(); }
  size_t queued_bytes() const { std::lock_guard lock(queue_mutex_); return queued_bytes_; }
  void clear_queue() { std::lock_guard lock(queue_mutex_); queue_.clear(); queued_bytes_ = 0; }
  void set_pacing_bps(uint32_t bps) { pacing_bps_ = bps; }
  uint64_t sent_bytes() const { return sent_bytes_.load(); }
  uint64_t received_packets() const { return received_.load(); }
  uint64_t pongs() const { return pongs_.load(); }
  // Tests only: drop this share of received datagrams (per mille), in runs of burst.
  void simulate_loss(int permille, int burst = 1) { loss_permille_ = permille; loss_burst_ = std::max(1, burst); }

 private:
  bool raw_send(const uint8_t* p, size_t n, const sockaddr_in6& to) {
    return sendto(socket_, reinterpret_cast<const char*>(p), int(n), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == int(n);
  }
  bool seal_send(const uint8_t* p, size_t n, const sockaddr_in6& to) {
    std::lock_guard lock(seal_mutex_);
    auto sealed = send_aead_.seal(send_dir_, ++counter_, p, n);
    if (sealed.empty()) return false;
    const bool ok = raw_send(sealed.data(), sealed.size(), to);
    if (ok) sent_bytes_ += sealed.size() + 48;  // + IPv6/UDP headers
    return ok;
  }
  void receive_loop() {
    std::vector<uint8_t> buffer(2048);
    std::mt19937 rng(12345);
    int dropping = 0;
    while (running_) {
      sockaddr_in6 from{}; int len = sizeof(from);
      const int n = recvfrom(socket_, reinterpret_cast<char*>(buffer.data()), int(buffer.size()), 0, reinterpret_cast<sockaddr*>(&from), &len);
      if (n <= 0 || from.sin6_family != AF_INET6) continue;
      const uint8_t* p = buffer.data();
      if (is_stun(p, size_t(n))) { on_stun(p, size_t(n)); continue; }
      bool from_relay;
      { std::lock_guard lock(peer_mutex_); from_relay = is_relay(from); }
      if (is_relay_control(p, size_t(n))) { if (from_relay) on_relay_reply(p, size_t(n), from); continue; }
      if (from_relay ? block_relay_.load() : block_direct_.load()) continue;
      if (loss_permille_ > 0) {
        if (dropping > 0) { --dropping; continue; }
        if (int(rng() % 1000) < loss_permille_) { dropping = loss_burst_ - 1; continue; }
      }
      auto head = decode_envelope_head(p, size_t(n));
      // Direction 3: the client's second network (cellular next to Wi-Fi), own counter space.
      const bool alt = head && recv_dir_ == to_host && head->direction == to_host_alt;
      if (!head || (head->direction != recv_dir_ && !alt)) continue;
      ReplayWindow& window = alt ? replay_alt_ : replay_;
      if (!window.check(head->counter)) continue;
      auto plain = recv_aead_.open(p, size_t(n));
      if (!plain) continue;
      window.accept(head->counter);
      ++received_;
      auto c = decode_common(plain->data(), plain->size());
      if (!c) continue;
      const bool is_host = (recv_dir_ == to_host);
      const bool is_feedback = (c->type == Type::feedback);
      const bool is_pong = (c->type == Type::pong);
      const bool is_shard = (c->type == Type::shard);
      bool from_peer = false;
      if (alt) {
        std::lock_guard lock(peer_mutex_);
        const int64_t now = link_now_us();
        last_heard_us_ = now;
        if (!alt_known_ || (!same_address(alt_peer_, from) && head->counter > alt_counter_)) { alt_peer_ = from; alt_known_ = true; }
        if (same_address(alt_peer_, from)) { alt_counter_ = std::max(alt_counter_, head->counter); alt_heard_us_ = now; }
        if (!locked_) { peer_ = from; locked_ = true; peer_counter_ = 0; }  // only the second network gets through
        else if (is_host && is_feedback) {
          const bool newer = !have_feedback_ || int32_t(c->seq - last_feedback_seq_) > 0 || (c->seq == last_feedback_seq_ && head->counter > alt_feedback_counter_);
          if (newer) {
            have_feedback_ = true; last_feedback_seq_ = c->seq; alt_feedback_counter_ = head->counter;
            if (!same_address(peer_, from)) { peer_ = from; ++path_changes_; relay_degraded_ = false; }
          }
        } else if ((!is_host || !have_feedback_) && !same_address(peer_, from) && now - peer_heard_us_ > failover_us) {
          peer_ = from; ++path_changes_;  // main network silent
        }
        from_peer = same_address(peer_, from);
        if (from_peer && (!is_host || !have_feedback_ || is_feedback)) peer_heard_us_ = now;
      } else {
        std::lock_guard lock(peer_mutex_);
        const int64_t now = link_now_us();
        if (is_host && is_feedback) {
          const bool newer = !have_feedback_ || int32_t(c->seq - last_feedback_seq_) > 0 || (c->seq == last_feedback_seq_ && head->counter > peer_feedback_counter_);
          if (newer) {
            have_feedback_ = true; last_feedback_seq_ = c->seq; peer_feedback_counter_ = head->counter;
            if (!locked_ || !same_address(peer_, from)) {
              const bool was_relay = locked_ && is_relay(peer_);
              if (locked_) ++path_changes_;
              if (!from_relay) {
                relay_degraded_ = false;
                if (was_relay) direct_returned_us_ = now;
              } else {
                direct_returned_us_ = 0;
                relay_since_us_ = now;
                relay_degraded_ = false;
              }
              peer_ = from; locked_ = true; peer_counter_ = head->counter;
            }
          }
          from_peer = same_address(peer_, from);
          if (from_peer) {
            last_heard_us_ = now; peer_counter_ = std::max(peer_counter_, head->counter); peer_heard_us_ = now;
            if (!from_relay && direct_returned_us_ > 0 && now - direct_returned_us_ >= 60000000) {
              failover_count_ = 0;
              direct_returned_us_ = 0;
            }
          }
        } else if (is_host && have_feedback_) {
          // Once the client is sending FEEDBACK, side-pings never steer or pin the host's path.
          from_peer = same_address(peer_, from);
          if (from_peer) last_heard_us_ = now;
        } else {
          bool take = !locked_;
          if (!locked_ && from_relay) relay_since_us_ = now;
          if (locked_ && !same_address(peer_, from)) {
            const bool on_relay = is_relay(peer_);
            if (from_relay && !on_relay) {
              const bool uplink_dead = !is_host && peer_pong_seen_ && (now - peer_pong_us_ > uplink_failover_us);
              const bool shard_stalled = !is_host && peer_shard_seen_ && (now - peer_shard_us_ > failover_us);
              take = (now - peer_heard_us_ > failover_us) || uplink_dead || shard_stalled;
              if (take) { ++failover_count_; relay_since_us_ = now; relay_degraded_ = false; }
            } else if (!from_relay && on_relay) {
              // Back to direct: at once when the relay went silent, degraded, or on initial probe,
              // otherwise after exponential cooldown and steady answers.
              if (!same_address(direct_seen_, from) || now - direct_last_us_ > 1500000) direct_since_us_ = now;
              direct_seen_ = from; direct_last_us_ = now;
              if (now - peer_heard_us_ > failover_us) take = true;
              else if (now < probe_until_us_ && failover_count_ == 0) take = true;
              else if (relay_degraded_.load() && now - direct_since_us_ >= std::min<int64_t>(direct_stable_us_, 1000000)) take = true;
              else {
                const int64_t mult = failover_count_ <= 1 ? 1 : failover_count_ == 2 ? 4 : failover_count_ == 3 ? 10 : 20;
                const int64_t cooldown = failback_base_us_ * mult;
                take = (now - relay_since_us_ >= cooldown) && (now - direct_since_us_ >= direct_stable_us_);
              }
            } else take = head->counter > peer_counter_;  // same kind: follow NAT rebinding
          }
          if (take) {
            const bool was_relay = locked_ && is_relay(peer_);
            if (locked_) ++path_changes_;
            if (!from_relay) {
              relay_degraded_ = false;
              if (was_relay) direct_returned_us_ = now;
            } else direct_returned_us_ = 0;
            peer_ = from; locked_ = true; peer_counter_ = head->counter;
            peer_pong_seen_ = false; peer_shard_seen_ = false; peer_pong_us_ = now; peer_shard_us_ = now;
          }
          from_peer = same_address(peer_, from);
          if (from_peer) {
            last_heard_us_ = now; peer_counter_ = std::max(peer_counter_, head->counter); peer_heard_us_ = now;
            if (is_pong) { peer_pong_seen_ = true; peer_pong_us_ = now; }
            if (is_shard) { peer_shard_seen_ = true; peer_shard_us_ = now; }
            if (!from_relay && direct_returned_us_ > 0 && now - direct_returned_us_ >= 60000000) {
              failover_count_ = 0;
              direct_returned_us_ = 0;
            }
          }
        }
      }
      if (c->type == Type::ping && plain->size() == common_size + 4) {
        auto pong = *plain; pong[3] = uint8_t(Type::pong);
        seal_send(pong.data(), pong.size(), from);
      } else if (c->type == Type::pong && plain->size() == common_size + 4) {
        const uint32_t sent = uint32_t(detail::get(plain->data() + 12, 4));
        const double rtt = double(uint32_t(uint32_t(link_now_us()) - sent)) / 1000.0;
        ++pongs_;
        if (rtt < 5000 && from_peer) { const double old = rtt_ms_.load(); rtt_ms_ = old <= 0 ? std::max(rtt, 0.001) : old + 0.2 * (rtt - old); }
        else if (rtt < 5000 && alt) { const double old = alt_rtt_ms_.load(); alt_rtt_ms_ = old <= 0 ? std::max(rtt, 0.001) : old + 0.2 * (rtt - old); }
      } else if (handler_) handler_(plain->data(), plain->size());
    }
  }
  bool is_relay(const sockaddr_in6& a) const {  // peer_mutex_ held
    for (const auto& r : relays_) if (same_address(r, a)) return true;
    return false;
  }
  void on_relay_reply(const uint8_t* p, size_t n, const sockaddr_in6& from) {
    auto r = decode_relay_reply(p, n);
    std::lock_guard lock(peer_mutex_);
    if (!r || r->token != relay_token_ || r->role != relay_role_) return;
    bind_unanswered_ = 0;
    if (r->type == RelayType::refused) { relay_refused_ = r->value ? r->value : 255; return; }
    if (!relay_active_) relay_active_ = from;
    relay_bound_ = true; relay_peer_bound_ = r->value != 0;
  }
  void send_binds(int64_t now) {
    std::vector<std::pair<std::vector<uint8_t>, sockaddr_in6>> out;
    {
      std::lock_guard lock(peer_mutex_);
      if (relays_.empty() || relay_refused_ || now < next_bind_us_) return;
      // A relay that never answers (not deployed, UDP blocked) is given up after ~6 s.
      if (!relay_bound_ && bind_unanswered_ >= 30) return;
      ++bind_unanswered_; ++binds_;
      std::vector<sockaddr_in6> to = relay_active_ ? std::vector<sockaddr_in6>{*relay_active_} : relays_;
      for (const auto& a : to) out.push_back({encode_relay_bind(relay_role_, relay_token_, ++bind_nonce_, relay_user_, relay_pass_), a});
      // Fast until both ends are in; then a refresh that keeps the NAT mapping and the relay slot alive.
      next_bind_us_ = now + (relay_bound_ && (relay_peer_bound_ || binds_ > 50) ? 5000000 : 200000);
    }
    for (auto& [d, a] : out) raw_send(d.data(), d.size(), a);
  }
  void on_stun(const uint8_t* p, size_t n) {
    std::lock_guard lock(stun_mutex_);
    for (const auto& txn : stun_txns_) if (auto m = stun_mapped(p, n, txn)) {
      char text[INET6_ADDRSTRLEN] = {};
      inet_ntop(m->v6 ? AF_INET6 : AF_INET, m->ip.data(), text, sizeof(text));
      Candidate c{text, m->port};
      if (std::find(stun_found_.begin(), stun_found_.end(), c) == stun_found_.end()) stun_found_.push_back(c);
      stun_cv_.notify_all();
    }
  }
  void send_loop() {
    timeBeginPeriod(1);
    int64_t last = link_now_us(), next_ping = 0, next_side_ping = 0;
    double tokens = 0;
    uint32_t ping_seq = 0;
    while (running_) {
      const int64_t now = link_now_us();
      const double dt = double(now - last) / 1e6; last = now;
      const uint32_t rate = pacing_bps_.load();
      tokens = std::min(24000.0, tokens + (rate ? rate / 8.0 * 1.25 : 1e12) * dt);
      if (now >= next_ping) {
        std::vector<sockaddr_in6> targets;
        const bool probing = !locked_;
        bool suspect;  // the path in use has gone quiet: ping both paths fast so failover is quick
        {
          std::lock_guard lock(peer_mutex_);
          const bool direct_bad = (recv_dir_ == to_client) && !is_relay(peer_) &&
                                  ((peer_pong_seen_ && now - peer_pong_us_ > 800000) ||
                                   (peer_shard_seen_ && now - peer_shard_us_ > 500000));
          suspect = locked_ && (now - peer_heard_us_ > 300000 || direct_bad || (relay_degraded_.load() && is_relay(peer_)));
        }
        const bool side = suspect || now >= next_side_ping;  // the path not in use, once a second
        if (side) next_side_ping = now + 1000000;
        {
          std::lock_guard lock(peer_mutex_);
          std::vector<sockaddr_in6> relay;
          if (relay_bound_) relay = relay_active_ ? std::vector<sockaddr_in6>{*relay_active_} : relays_;
          if (locked_) {
            targets.push_back(peer_);
            if (is_relay(peer_)) { if (now < probe_until_us_ || side) targets.insert(targets.end(), remote_.begin(), remote_.end()); }
            else if (side) targets.insert(targets.end(), relay.begin(), relay.end());
          } else if (now < probe_until_us_) {
            targets = remote_;
            targets.insert(targets.end(), relay.begin(), relay.end());
          }
          if (now < extra_until_us_ && !alt_known_) targets.insert(targets.end(), extra_.begin(), extra_.end());
          // Keep the client's second network open and measured while it is alive.
          if (alt_known_ && now - alt_heard_us_ < 5000000 && !(locked_ && same_address(alt_peer_, peer_))) targets.push_back(alt_peer_);
        }
        for (const auto& t : targets) { auto ping = encode_ping(Type::ping, 0, ping_seq++, uint32_t(now)); seal_send(ping.data(), ping.size(), t); }
        next_ping = now + (probing ? 50000 : suspect ? 100000 : 250000);
      }
      send_binds(now);
      std::deque<Item> ready;
      {
        std::lock_guard lock(queue_mutex_);
        while (!queue_.empty() && (rate == 0 || tokens >= double(queue_.front().data.size()))) {
          tokens -= double(queue_.front().data.size() + envelope_overhead + 48);
          queued_bytes_ -= queue_.front().data.size();
          ready.push_back(std::move(queue_.front())); queue_.pop_front();
        }
      }
      if (!ready.empty()) {
        sockaddr_in6 to, second; bool have, two;
        {
          std::lock_guard lock(peer_mutex_);
          have = locked_; to = peer_; second = alt_peer_;
          two = alt_known_ && now - alt_heard_us_ < 1500000 && !same_address(alt_peer_, peer_);
        }
        if (have) for (auto& d : ready) {
          seal_send(d.data.data(), d.data.size(), to);
          if (two && d.both && seal_send(d.data.data(), d.data.size(), second)) duplicate_bytes_ += d.data.size() + envelope_overhead + 48;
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
  sockaddr_in6 peer_{};
  uint64_t peer_counter_ = 0;
  std::vector<sockaddr_in6> remote_;
  int64_t probe_until_us_ = 0;
  std::atomic<double> rtt_ms_{0};
  std::atomic<int64_t> last_heard_us_{0};
  std::atomic<uint64_t> sent_bytes_{0}, received_{0}, pongs_{0};
  struct Item { std::vector<uint8_t> data; bool both = false; };
  mutable std::mutex queue_mutex_;
  std::deque<Item> queue_;
  size_t queued_bytes_ = 0;
  std::atomic<uint32_t> pacing_bps_{0};
  std::mutex stun_mutex_;
  std::condition_variable stun_cv_;
  std::vector<std::array<uint8_t, 12>> stun_txns_;
  std::vector<Candidate> stun_found_;
  int loss_permille_ = 0, loss_burst_ = 1;
  static constexpr int64_t failover_us = 1500000;
  static constexpr int64_t uplink_failover_us = 2500000;
  int64_t peer_heard_us_ = 0, direct_since_us_ = 0, direct_last_us_ = 0;
  int failover_count_ = 0;
  int64_t relay_since_us_ = 0, direct_returned_us_ = 0, failback_base_us_ = 30000000, direct_stable_us_ = 3000000;
  bool have_feedback_ = false;
  uint32_t last_feedback_seq_ = 0;
  uint64_t peer_feedback_counter_ = 0, alt_feedback_counter_ = 0;
  bool peer_pong_seen_ = false, peer_shard_seen_ = false;
  int64_t peer_pong_us_ = 0, peer_shard_us_ = 0;
  sockaddr_in6 direct_seen_{};
  std::atomic<uint32_t> path_changes_{0};
  std::vector<sockaddr_in6> relays_;
  std::optional<sockaddr_in6> relay_active_;
  RelayToken relay_token_{};
  uint8_t relay_role_ = relay_host;
  std::string relay_user_, relay_pass_;
  uint64_t bind_nonce_ = 0;
  int64_t next_bind_us_ = 0;
  int bind_unanswered_ = 0, binds_ = 0;
  std::atomic<bool> relay_bound_{false}, relay_peer_bound_{false}, block_direct_{false}, block_relay_{false}, relay_degraded_{false};
  std::atomic<int> relay_refused_{0};
  ReplayWindow replay_alt_;
  std::vector<sockaddr_in6> extra_;
  int64_t extra_until_us_ = 0;
  sockaddr_in6 alt_peer_{};
  bool alt_known_ = false;
  uint64_t alt_counter_ = 0;
  int64_t alt_heard_us_ = 0;
  std::atomic<double> alt_rtt_ms_{0};
  std::atomic<uint64_t> duplicate_bytes_{0};
};
}  // namespace rdpplus::rdpt
#endif
