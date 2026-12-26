#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <vector>
#include "rdpplus/rdpt/wire.hpp"

namespace rdpplus::rdpt {
constexpr size_t udp_wire_overhead = envelope_overhead + 48; // UDP + IPv6
constexpr size_t shard_wire_overhead = shard_header_size + udp_wire_overhead;

struct WireCost {
  uint64_t media = 0, rs = 0, sliding_parity = 0, repairs = 0, transport_overhead = 0;
  uint64_t wire_bytes() const { return media + rs + sliding_parity + repairs + transport_overhead; }
  WireCost& operator+=(const WireCost& c) {
    media += c.media;
    rs += c.rs;
    sliding_parity += c.sliding_parity;
    repairs += c.repairs;
    transport_overhead += c.transport_overhead;
    return *this;
  }
};

// Shared by the pacer (one charge per successful transmission) and encoder.
// The rolling window estimates media share. The pacer always enforces the
// entire wire rate, including during repair bursts and after a queue flush.
class ProtectionBudget {
 public:
  static constexpr int64_t window_us = 500000;
  // Only the original batch is registered. The pacer may send other frames
  // and repair packets ahead of it, so aggregate queue depth is insufficient.
  void track_frame(uint32_t frame, size_t blocks, size_t wire_bytes) {
    std::lock_guard lock(mutex_);
    std::erase_if(flights_, [frame](const auto& e) { return frame - e.first > frame_repair_window; });
    flights_[frame] = {std::vector<int64_t>(blocks, -1), wire_bytes};
  }
  void clear_frames() {
    std::lock_guard lock(mutex_);
    flights_.clear();
  }
  void expire_t1(uint32_t frame, int64_t now_us) {
    std::lock_guard lock(mutex_);
    if (auto it = flights_.find(frame); it != flights_.end()) {
      // All remaining originals were retired. A whole-frame NACK can now
      // request one droppable marker even if the first shard was lost.
      it->second.finished_at.front() = now_us;
      it->second.pending_wire = 0;
    }
  }
  int64_t originals_finished_at(uint32_t frame, size_t block) const {
    std::lock_guard lock(mutex_);
    const auto it = flights_.find(frame);
    if (it == flights_.end() || block >= it->second.finished_at.size()) return -1;
    return it->second.finished_at[block];
  }
  // A failed send leaves the pacer permanently. Release the reservation
  // and allow future NACK repair, without charging wire bytes or waking CC.
  void abandon_originals(int64_t now_us, std::span<const ShardHeader> originals) {
    std::lock_guard lock(mutex_);
    finish_originals_locked(now_us, originals);
  }
  void charge(int64_t now_us, const WireCost& cost, std::span<const ShardHeader> originals = {}) {
    std::lock_guard lock(mutex_);
    if (cost.media && first_media_us_ < 0) first_media_us_ = now_us;
    finish_originals_locked(now_us, originals);
    while (!samples_.empty() && now_us - samples_.front().at >= window_us) samples_.pop_front();
    if (samples_.empty() || now_us - samples_.back().at >= 10000) samples_.push_back({now_us, {}});
    samples_.back().cost += cost;
    total_ += cost;
  }
  WireCost total() const {
    std::lock_guard lock(mutex_);
    return total_;
  }
  WireCost recent(int64_t now_us) const {
    std::lock_guard lock(mutex_);
    return recent_locked(now_us);
  }
  int64_t first_media_us() const {
    std::lock_guard lock(mutex_);
    return first_media_us_;
  }
  void reset_window() {
    std::lock_guard lock(mutex_);
    samples_.clear();
    first_media_us_ = -1;
  }
  // The encoder retains at least half the pacing rate. Spend only the
  // remaining wire share after padding, headers, repairs and sliding parity.
  size_t parity_shards(int64_t now_us, size_t media, size_t shards, size_t shard_wire,
                       uint32_t paced_bps, size_t queued_bytes) const {
    std::lock_guard lock(mutex_);
    const auto cost = recent_locked(now_us);
    uint64_t pending = 0;
    for (const auto& [id, flight] : flights_) pending += flight.pending_wire;
    const auto committed = cost.wire_bytes() + std::max<uint64_t>(pending, queued_bytes) + shards * shard_wire;
    uint64_t limit = 2 * (cost.media + media);
    // Unpaced senders can round up a single parity shard at startup.
    // Paced senders must earn even the first pair of transport headers.
    if (!paced_bps && !cost.wire_bytes() && shards == 1) limit += 2 * shard_wire_overhead;
    if (paced_bps) limit = std::min(limit, uint64_t(paced_bps) * window_us / 8000000);
    return limit > committed ? size_t((limit - committed) / shard_wire) : 0;
  }
  uint32_t encoder_budget_bps(int64_t now_us, uint32_t paced_bps, double parity_rate = 0) const {
    const auto cost = recent(now_us);
    const double nominal = (1 + parity_rate) * (1 + double(shard_wire_overhead) / max_shard_payload);
    // Ignore sparse header-only overhead, but account for actual protection
    // even when the media window is smaller than a full shard.
    const bool protected_media = cost.rs || cost.repairs || cost.sliding_parity;
    const double measured = cost.media && (protected_media || cost.media >= max_shard_payload)
        ? double(cost.wire_bytes()) / cost.media : 0;
    return std::max(paced_bps / 2, uint32_t(paced_bps / std::max(nominal, measured)));
  }
 private:
  void finish_originals_locked(int64_t now_us, std::span<const ShardHeader> originals) {
    for (const auto& h : originals) {
      auto it = flights_.find(h.frame);
      if (it == flights_.end() || h.block >= it->second.finished_at.size()) continue;
      auto& flight = it->second;
      flight.pending_wire -= std::min(flight.pending_wire, h.len + shard_wire_overhead);
      // Original data within one block uses one FIFO priority class.
      if (h.index + 1 == h.k) flight.finished_at[h.block] = now_us;
    }
  }
  WireCost recent_locked(int64_t now_us) const {
    WireCost c;
    for (const auto& s : samples_) if (now_us - s.at < window_us) c += s.cost;
    return c;
  }
  struct Flight { std::vector<int64_t> finished_at; size_t pending_wire; };
  struct Sample { int64_t at; WireCost cost; };
  mutable std::mutex mutex_;
  std::map<uint32_t, Flight> flights_;
  int64_t first_media_us_ = -1;
  std::deque<Sample> samples_;
  WireCost total_;
};

// A byte snapshot for rate sampling plus the live transmission clock. The
// controller can still observe a wake when no further feedback callback runs.
struct SentPayload {
  uint64_t bytes;
  std::shared_ptr<const ProtectionBudget> budget;
  operator uint64_t() const { return bytes; }
};
}  // namespace rdpplus::rdpt
