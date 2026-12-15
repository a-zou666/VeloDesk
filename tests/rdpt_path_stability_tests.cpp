#include <cstdlib>
#include <iostream>
#include "rdpplus/rdpt/udp_link.hpp"

using rdpplus::rdpt::path_change_is_mature;
using rdpplus::rdpt::ipv6_direct_allowed;
using rdpplus::rdpt::relay_path_is_verified;
using rdpplus::rdpt::remote_candidate_allowed;
using rdpplus::rdpt::relay_reply_matches_active;
using rdpplus::rdpt::media_ingress_allowed;
using rdpplus::rdpt::to_sockaddr;

namespace {
void check(bool ok, const char* message) {
  if (!ok) { std::cerr << message; std::exit(1); }
}
}

int main() {
  constexpr int64_t path_switch_us = 300'000;
  constexpr int64_t failover_us = 1'500'000;

  check(path_change_is_mature(false, false, 100, 0, failover_us),
        "initial candidate selection was delayed");
  check(path_change_is_mature(true, true, 100, 100, failover_us),
        "packets from the selected peer were incorrectly gated");
  check(!path_change_is_mature(true, false, 200'000, 100, path_switch_us),
        "a short quiet spell allowed an alternate candidate to replace a live route");
  check(path_change_is_mature(true, false, 300'100, 100, path_switch_us),
        "a quiet direct route could not migrate to a replacement address");
  check(!path_change_is_mature(true, false, 1'000'000, 100, failover_us),
        "a relay displaced a direct route before direct failure was established");
  check(path_change_is_mature(true, false, 1'500'100, 100, failover_us),
        "a verified relay could not replace a failed direct route");
  check(!relay_path_is_verified(false, true, 200'000, 100'000, 750'000),
        "an unbound relay was treated as a proven media path");
  check(!relay_path_is_verified(true, false, 200'000, 100'000, 750'000),
        "a relay without its peer binding was treated as a proven media path");
  check(relay_path_is_verified(true, true, 200'000, 100'000, 750'000),
        "a fresh authenticated relay round trip was rejected");
  check(!relay_path_is_verified(true, true, 850'001, 100'000, 750'000),
        "a stale relay round trip was accepted as proof");
  check(relay_reply_matches_active(false, false),
        "the first valid relay reply could not select the active relay");
  check(relay_reply_matches_active(true, true),
        "the active relay reply was rejected");
  check(!relay_reply_matches_active(true, false),
        "a standby relay reply could overwrite active relay readiness");
  check(!media_ingress_allowed(false, false, true),
        "a relay probe could lock a peer before the direct preference window started");
  check(!media_ingress_allowed(false, false, false),
        "direct ingress was accepted before the remote candidate plan was published");
  check(!media_ingress_allowed(true, false, false),
        "unsolicited direct ingress was accepted in relay-only mode");
  check(media_ingress_allowed(true, true, false),
        "direct ingress was rejected when direct candidates were published");
  check(media_ingress_allowed(true, false, true),
        "relay ingress was rejected in relay-only mode");

  const auto public_v4 = to_sockaddr({"203.0.113.8", 4000});
  const auto lan_v4 = to_sockaddr({"192.168.1.8", 4000});
  const auto public_v6 = to_sockaddr({"2001:db8::8", 4000});
  check(public_v4 && remote_candidate_allowed(*public_v4, false),
        "public IPv4 direct candidate was discarded when relay was available");
  check(lan_v4 && remote_candidate_allowed(*lan_v4, false),
        "LAN IPv4 direct candidate was discarded when relay was available");
  check(public_v6 && !remote_candidate_allowed(*public_v6, false),
        "IPv6 was enabled while IPv6 direct transport was disabled");
  check(public_v6 && remote_candidate_allowed(*public_v6, true),
        "explicit IPv6 direct mode discarded IPv6 candidate");
  check(!ipv6_direct_allowed(false, true, true),
        "IPv6 direct candidate was allowed despite IPv4 being available and policy being disabled");
  check(ipv6_direct_allowed(true, true, true),
        "explicit IPv6 direct policy was ignored");
  check(ipv6_direct_allowed(false, false, false),
        "IPv6-only peer without a relay lost its fallback candidate");
  check(!ipv6_direct_allowed(false, false, true),
        "IPv6 direct candidate was allowed when only a relay was configured");

  std::cout << "RDPT path stability checks passed" << std::endl;
}
