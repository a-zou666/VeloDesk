#include "rdpplus/rdpt/udp_link.hpp"
#include <cstdio>
#include <cstdlib>
using namespace rdpplus::rdpt;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while (0)
#include "rdpt_test_relay.hpp"

template<class Predicate> bool wait_for(int ms, Predicate predicate) {
  const auto until = link_now_us() + int64_t(ms) * 1000;
  while (link_now_us() < until) {
    if (predicate()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return predicate();
}

int main() {
  std::array<uint8_t, 32> key{}; RelayToken token{}; token[0] = 13;
  {
    TestRelay relay("pw");
    UdpLink bad(key, to_host, to_client);
    CHECK(bad.open([](const uint8_t*, size_t) {}));
    CHECK(bad.set_relay({{"127.0.0.1", relay.port()}}, token, relay_client, "u", "wrong"));
    CHECK(wait_for(1000, [&] { return bad.relay_refused() != 0; }));
    CHECK(bad.relay_refused() == 1 && !bad.locked());
  }
  {
    TestRelay relay("pw");
    UdpLink single(key, to_host, to_client);
    std::atomic<int> received{0};
    CHECK(single.open([&](const uint8_t*, size_t) { ++received; }));
    CHECK(single.set_relay({{"127.0.0.1", relay.port()}}, token, relay_client, "u", "pw"));
    CHECK(wait_for(1000, [&] { return single.relay_bound(); }));
    CHECK(!single.locked() && !single.relay_peer_bound());
    Aead aead(key);
    auto ping = encode_ping(Type::pong, 0, 1, uint32_t(link_now_us()));
    CHECK(relay.inject(relay_client, aead.seal(to_client, 100, ping.data(), ping.size())));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(!single.locked() && received == 0);
    CHECK(!single.send_now(ping));
  }
  {
    TestRelay primary("pw");
    std::atomic<int> received{0};
    UdpLink host(key, to_client, to_host), client(key, to_host, to_client);
    CHECK(host.open([](const uint8_t*, size_t) {}));
    CHECK(client.open([&](const uint8_t*, size_t) { ++received; }));
    const std::vector<Candidate> relays = {{"127.0.0.1", primary.port()}};
    const auto invalid_port = uint16_t(primary.port() == 65535 ? 65534 : primary.port() + 1);
    const Candidate forbidden{"127.0.0.1", invalid_port};
    CHECK(host.set_relay(relays, token, relay_host, "u", "pw"));
    CHECK(client.set_relay(relays, token, relay_client, "u", "pw"));
    CHECK(wait_for(2000, [&] { return host.locked() && client.locked(); }));
    CHECK(host.relayed() && client.relayed());
    CHECK(host.peer()->port == primary.port() && client.peer()->port == primary.port());
    CHECK(host.last_relay_verified_us() > 0 && client.last_relay_verified_us() > 0);
    CHECK(!host.set_relay({forbidden}, token, relay_host, "u", "pw"));
    Feedback fb; fb.session = 13;
    CHECK(host.send_now(encode_feedback(fb)));
    CHECK(wait_for(500, [&] { return received > 0; }));
    Aead aead(key);
    uint64_t unbound_counter = 10000;
    for (const int outage_ms : {500, 2000, 5000}) {
      primary.set_forwarding(false);
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      const auto before = received.load();
      const auto until = link_now_us() + outage_ms * 1000;
      for (int i = 0; i < 10; ++i) {
        for (const auto& packet : {encode_ping(Type::pong, 0, 2, uint32_t(link_now_us())), encode_feedback(fb)})
          CHECK(primary.inject_unbound(relay_client, aead.seal(to_client, unbound_counter++, packet.data(), packet.size())));
      }
      while (link_now_us() < until) {
        CHECK(host.locked() && client.locked());
        CHECK(host.peer()->port == primary.port() && client.peer()->port == primary.port());
        ++fb.seq;
        CHECK(host.send_now(encode_feedback(fb)));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      CHECK(received == before);
      primary.set_forwarding(true);
      CHECK(wait_for(1500, [&] {
        ++fb.seq;
        CHECK(host.send_now(encode_feedback(fb)));
        return received.load() > before;
      }));
      CHECK(host.peer()->port == primary.port() && client.peer()->port == primary.port());
    }
  }
  std::puts("RDPT fixed relay checks passed");
}
