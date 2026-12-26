#pragma once
// Test-only RDPT relay with the rules of services/signal/rdpt_relay.go: a BIND with a valid
// HMAC registers an end, envelopes go to the other end. Needs CHECK and udp_link.hpp first.
#include <atomic>
#include <cstring>
#include <mutex>
#include <memory>
#include <unordered_set>
#include <string>
#include <thread>
#include "rdpplus/rdpt/relay.hpp"
#include "rdpplus/rdpt/envelope.hpp"

namespace rdpplus::rdpt {
// Passive tap on the test sockets. Count authenticated plaintext before any
// shaping. Neither decoder completion nor a rounded FEC percentage proves that
// the encoder stopped sending. Only the relay thread touches the sets and AEAD.
class WireAudit {
 public:
  void attach(const Offer& offer) {
    std::lock_guard lock(mutex_);
    CHECK(!key_);
    key_ = std::make_unique<Aead>(offer.key);
    session_ = offer.session;
  }
  void observe(const uint8_t* bytes, size_t n) {
    std::lock_guard lock(mutex_);
    CHECK(key_ && n <= 1232);
    auto packet = key_->open(bytes, n);
    CHECK(packet);
    const auto* p = packet->data();
    const size_t len = packet->size();
    const auto header = decode_common(p, len);
    CHECK(header);
    wire_bytes += n;
    if (header->type == Type::ping || header->type == Type::pong) return;
    CHECK(header->session == session_);
    if (header->type == Type::feedback) {
      auto fb = decode_feedback(p, len, session_);
      CHECK(fb);
      if (fb->key_request) ++key_requests;
      if (fb->has_idle && fb->has_decoded) {
        decoded_frame = fb->decoded_frame;
        idle_epoch = fb->idle_epoch;
        ++idle_acks;
      }
      return;
    }
    if (header->type == Type::window_parity) {
      sliding_bytes += n;
      return;
    }
    auto count = [&](const uint8_t* data, size_t size) {
      const auto h = decode_shard(data, size, true);
      CHECK(h);
      if (h->index >= h->k) {
        rs_bytes += size;
        return;
      }
      const auto id = (uint64_t(h->frame) << 16) | (h->block << 8) | h->index;
      if (!seen_.insert(id).second) repair_bytes += size;
      else media_bytes += size;
      if (frames_.insert(h->frame).second) {
        if (h->key()) ++keys;
        if (h->final_static()) ++refinements;
        last_frame_us = link_now_us();
        ++frames;
      }
    };
    if (header->type == Type::bundle) {
      const auto b = decode_bundle(p, len, true);
      CHECK(b);
      for (size_t i = 0; i < b->count; ++i) count(b->shards[i].data(), b->shards[i].size());
    } else count(p, len);
  }
  std::atomic<uint64_t> wire_bytes{}, media_bytes{}, repair_bytes{}, rs_bytes{}, sliding_bytes{};
  std::atomic<uint32_t> frames{}, keys{}, key_requests{}, refinements{}, idle_acks{}, idle_epoch{}, decoded_frame{};
  std::atomic<int64_t> last_frame_us{};
 private:
  std::mutex mutex_;
  std::unique_ptr<Aead> key_;
  uint32_t session_ = 0;
  std::unordered_set<uint64_t> seen_;
  std::unordered_set<uint32_t> frames_;
};

class TestRelay {
 public:
  explicit TestRelay(std::string password) : password_(std::move(password)) {
    WSADATA wsa; CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    s_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(::bind(s_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
    int len = sizeof(a); getsockname(s_, reinterpret_cast<sockaddr*>(&a), &len); port_ = ntohs(a.sin_port);
    DWORD timeout = 20; setsockopt(s_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    thread_ = std::thread([this] { loop(); });
  }
  ~TestRelay() { running_ = false; thread_.join(); closesocket(s_); WSACleanup(); }
  WireAudit audit;
  void observe(const Offer& offer) { audit.attach(offer); observing_ = true; }
  uint16_t port() const { return port_; }
  int forwarded() const { return forwarded_; }
  int binds() const { return binds_; }
  void set_forwarding(bool enabled) { forwarding_ = enabled; }
  // Send from an unregistered UDP source, never configure a second relay.
  bool inject_unbound(uint8_t role, const std::vector<uint8_t>& packet) {
    std::lock_guard lock(mutex_);
    const int i = role - 1;
    if (i < 0 || i > 1 || !have_[i]) return false;
    SOCKET rogue = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(rogue != INVALID_SOCKET);
    const int n = sendto(rogue, reinterpret_cast<const char*>(packet.data()), int(packet.size()), 0,
                         reinterpret_cast<const sockaddr*>(&ends_[i]), sizeof(sockaddr_in));
    closesocket(rogue);
    return n == int(packet.size());
  }
  bool inject(uint8_t role, const std::vector<uint8_t>& packet) {
    std::lock_guard lock(mutex_);
    const int i = role - 1;
    if (i < 0 || i > 1 || !have_[i]) return false;
    return sendto(s_, reinterpret_cast<const char*>(packet.data()), int(packet.size()), 0,
                  reinterpret_cast<const sockaddr*>(&ends_[i]), sizeof(sockaddr_in)) == int(packet.size());
  }
 private:
  void loop() {
    uint8_t b[2048];
    while (running_) {
      sockaddr_in from{}; int len = sizeof(from);
      const int n = recvfrom(s_, reinterpret_cast<char*>(b), sizeof(b), 0, reinterpret_cast<sockaddr*>(&from), &len);
      if (n <= 0) continue;
      if (b[0] == relay_magic && n > 49 && b[2] == 1) {
        const size_t ulen = b[28];
        if (size_t(n) != 29 + ulen + 20) continue;
        const int role = b[3] - 1;
        if (role < 0 || role > 1) continue;
        auto mac = hmac_sha1(password_, b, 29 + ulen);
        std::lock_guard lock(mutex_);
        uint8_t reply[21]; std::memcpy(reply, b, 20); reply[2] = 2; reply[20] = have_[1 - role] ? 1 : 0;
        if (std::memcmp(mac.data(), b + 29 + ulen, 20) != 0) { reply[2] = 3; reply[20] = 1; }
        else if ((have_[0] || have_[1]) && std::memcmp(token_.data(), b + 4, 16) != 0) { reply[2] = 3; reply[20] = 3; }
        else {
          std::memcpy(token_.data(), b + 4, 16);
          ends_[role] = from; have_[role] = true; ++binds_;
        }
        sendto(s_, reinterpret_cast<const char*>(reply), 21, 0, reinterpret_cast<sockaddr*>(&from), sizeof(from));
      } else if (b[0] == envelope_magic && forwarding_) {
        std::lock_guard lock(mutex_);
        for (int i = 0; i < 2; ++i)
          if (have_[i] && have_[1 - i] && ends_[i].sin_port == from.sin_port && ends_[i].sin_addr.s_addr == from.sin_addr.s_addr) {
            if (observing_) audit.observe(b, size_t(n));
            sendto(s_, reinterpret_cast<const char*>(b), n, 0, reinterpret_cast<sockaddr*>(&ends_[1 - i]), sizeof(sockaddr_in));
            ++forwarded_;
          }
      }
    }
  }
  std::string password_;
  SOCKET s_;
  uint16_t port_ = 0;
  std::atomic<bool> running_{true};
  std::thread thread_;
  sockaddr_in ends_[2]{};
  std::mutex mutex_;
  RelayToken token_{};
  bool have_[2] = {false, false};
  std::atomic<int> forwarded_{0}, binds_{0};
  std::atomic<bool> forwarding_{true}, observing_{false};
};

}  // namespace rdpplus::rdpt
