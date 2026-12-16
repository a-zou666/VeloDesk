#pragma once
// Test-only RDPT relay with the rules of services/signal/rdpt_relay.go: a BIND with a valid
// HMAC registers an end, envelopes go to the other end. Needs CHECK and udp_link.hpp first.
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include "rdpplus/rdpt/relay.hpp"
#include "rdpplus/rdpt/envelope.hpp"

namespace rdpplus::rdpt {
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
  uint16_t port() const { return port_; }
  int forwarded() const { return forwarded_; }
  int binds() const { return binds_; }
  void set_forwarding(bool enabled) { forwarding_ = enabled; }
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
  std::atomic<bool> forwarding_{true};
};

}  // namespace rdpplus::rdpt
