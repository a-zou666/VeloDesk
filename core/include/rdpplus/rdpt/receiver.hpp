#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <vector>
#include "rdpplus/rdpt/control.hpp"
#include "rdpplus/rdpt/rs.hpp"
#include "rdpplus/rdpt/wire.hpp"

namespace rdpplus::rdpt {
// Loss accounting that tolerates reordering: a sequence number is judged lost only once the
// highest received number is 8 past it, so a late packet is never counted as a loss.
class LossWindow {
 public:
  static constexpr int64_t reorder = 8;
  LossWindow() { slots_.fill(-1); }
  bool add(uint32_t raw) {
    const int64_t seq = unwrap(raw);
    // Keep the actual receipt bitmap longer than the reorder allowance.
    // A late original still counts for throughput, once, even after FEC.
    if (seq < 0 || seq <= hi_ - int64_t(slots) || slots_[size_t(seq % slots)] == seq) return false;
    if (hi_ >= 0 && seq > hi_ + int64_t(slots) - reorder) {
      // Close the old reorder tail before skipping a large missing range.
      while (final_ < hi_) close_one();
      lost_ += uint32_t(seq - hi_ - reorder);
      if (!previous_lost_) ++runs_;
      previous_lost_ = true;
      final_ = seq - reorder;
    }
    slots_[size_t(seq % slots)] = seq;
    if (seq > hi_) hi_ = seq;
    while (final_ < hi_ - reorder) close_one();
    return true;
  }
  struct Counts { uint32_t received, lost, runs; };
  Counts take() { Counts c{received_, lost_, runs_}; received_ = lost_ = runs_ = 0; return c; }
 private:
  static constexpr size_t slots = 4096;
  void close_one() {
    ++final_;
    if (slots_[size_t(final_ % slots)] == final_) { ++received_; previous_lost_ = false; }
    else { ++lost_; if (!previous_lost_) ++runs_; previous_lost_ = true; }
  }
  int64_t unwrap(uint32_t raw) {
    if (hi_ < 0) {
      // Leave headroom for a late original just before a startup u32 wrap.
      const auto first = (int64_t(1) << 32) + raw;
      final_ = first - 1;
      return first;
    }
    return hi_ + int32_t(raw - uint32_t(hi_));
  }
  std::array<int64_t, slots> slots_{};
  int64_t hi_ = -1, final_ = -1;
  uint32_t received_ = 0, lost_ = 0, runs_ = 0;
  bool previous_lost_ = false;
};

struct Frame {
  uint32_t id = 0;
  bool key = false;
  std::vector<uint8_t> data;
  int64_t capture_ms = 0;  // sender clock
  bool recovery = false;
  bool droppable = false;
  bool final_static = false;
};

// RDPT receiver. Rebuilds frames from any k shards per block and hands them out strictly in
// order. A frame that cannot be completed within its assembly deadline is given up. Completed
// frames that have accumulated excessive queueing delay are discarded instead of being queued
// for stale display. Feedback carries loss counts, NACKs and optional decoder progress.
class Receiver {
 public:
  static constexpr int64_t give_up_us = 250000;
  static constexpr int64_t rfi_timeout_us = 500000;
  static constexpr uint16_t stale_queue_ms = 180;
  explicit Receiver(uint32_t session, bool rfi_enabled = false) : session_(session), rfi_enabled_(rfi_enabled) {}
  void set_negotiated(const Answer& caps) {
    rfi_enabled_ = caps.rfi;
    delivery_enabled_ = caps.deliv;
    idle_enabled_ = caps.idle && caps.decack;
    decack_enabled_ = caps.decack;
  }
  void set_decoded_frame(std::optional<uint32_t> frame) { decoded_frame_ = frame; }
  void set_idle_epoch(std::optional<uint32_t> epoch) {
    if (epoch == idle_epoch_) return;
    idle_epoch_ = epoch;
    // Epoch renewals must not restart accounting. A transition, however, also
    // retires the unfinalized reorder tail and the previous loss-run state.
    loss_ = LossWindow{};
    // A delayed original from the retired epoch can race the LIVE control
    // and arrive before the first new frame. It cannot seed the new window.
    if (delivered_any_) first_live_frame_ = next_;
    delivered_bytes_window_ = 0;
    delivery_window_started_ = false;
    delivery_window_start_us_ = 0;
  }
  bool recovery_pending() const { return need_key_ || need_recovery_ || !frames_.empty(); }
  void set_rfi_enabled(bool enabled) { rfi_enabled_ = enabled; }
  void set_rtt_ms(double rtt_ms) { if (rtt_ms > 0) rtt_ms_ = rtt_ms; }
  void set_queue_delay_ms(uint16_t queue_ms) { queue_delay_ms_ = queue_ms; }
  void set_delivery_enabled(bool enabled) { delivery_enabled_ = enabled; }
  void set_jitter_ms(int jitter_ms) { jitter_ms_ = jitter_ms; }
  void require_key() { need_key_ = true; need_recovery_ = false; recovery_requested_at_ = 0; key_reset_requested_ = true; }

  std::vector<Frame> on_packet(int64_t now_us, const uint8_t* p, size_t n, bool count_loss = true) {
    std::vector<Frame> out;
    auto h = decode_shard(p, n, idle_enabled_);
    if (!h || h->session != session_) return out;
    // Unwrap relative to the playout cursor, so map order stays transitive
    // across UINT32_MAX. The ambiguous half-range is always considered old.
    const int64_t id = started_ ? next_ + int32_t(h->frame - uint32_t(next_)) : h->frame;
    auto it = frames_.find(id);
    if (it != frames_.end() && (it->second.size != h->size || it->second.flags != h->flags)) return out;
    const size_t data_count = (h->size + max_shard_payload - 1) / max_shard_payload;
    const size_t blocks = (data_count + max_data_shards_per_block - 1) / max_data_shards_per_block;
    if (h->blocks != blocks || h->k != data_count / blocks + (h->block < data_count % blocks) ||
        h->len != (h->size + data_count - 1) / data_count) return out;
    if (count_loss && !idle_epoch_ && id >= first_live_frame_ && loss_.add(h->seq) && delivery_enabled_) {
      if (!delivery_window_started_) { delivery_window_start_us_ = now_us; delivery_window_started_ = true; }
      delivered_bytes_window_ = uint32_t(std::min<uint64_t>(uint64_t(delivered_bytes_window_) + h->len, UINT32_MAX));
    }
    if (!started_) { started_ = true; next_ = id; }
    // A later P-frame can reach us before the startup key because of loss or reordering.
    // Until any frame is displayed, a complete older key is still the best recovery point.
    if (id < next_) {
      if (delivered_any_ || !h->key() || next_ - id > frame_repair_window) return out;
      next_ = id;
      frames_.erase(frames_.upper_bound(next_ + frame_repair_window), frames_.end());
    }
    if (id - next_ > frame_repair_window) {
      // The missing reference is already outside the sender's repair cache.
      // Resynchronize once, without admitting an unbounded run of dependents.
      if (!need_key_ && !need_recovery_) request_repair(now_us);
      skip_to(id);
    }
    if (it == frames_.end()) {
      auto lay = layout(h->size);
      if (!lay || lay->ks.size() != h->blocks || lay->shard_len != h->len) return out;
      Pending pf;
      pf.size = h->size; pf.flags = h->flags; pf.layout = *lay; pf.key = h->key(); pf.recovery = h->recovery(); pf.droppable = h->droppable();
      pf.capture_ms = h->capture_ms; pf.first_us = now_us;
      pf.blocks.resize(lay->ks.size());
      it = frames_.emplace(id, std::move(pf)).first;
    }
    auto& pf = it->second;
    if (h->block >= pf.blocks.size() || h->k != pf.layout.ks[h->block] || pf.done) { deliver(now_us, out); return out; }
    auto& b = pf.blocks[h->block];
    if (b.shards.empty()) b.shards.resize(max_shards);
    if (!b.done && b.shards[h->index].empty()) {
      pf.last_us = now_us;
      b.highest_index = std::max(b.highest_index, h->index);
      b.shards[h->index].assign(p + shard_header_size, p + shard_header_size + h->len);
      if (++b.count >= h->k) complete_block(pf, h->block);
    }
    if (!pf.done && std::all_of(pf.blocks.begin(), pf.blocks.end(), [](const Block& x) { return x.done; })) assemble(pf);
    deliver(now_us, out);
    return out;
  }
  // Frames freed by giving up on a stalled one.
  std::vector<Frame> poll(int64_t now_us) { std::vector<Frame> out; deliver(now_us, out); return out; }

  Feedback feedback(int64_t now_us) {
    Feedback f;
    f.session = session_; f.seq = feedback_seq_++;
    const auto c = loss_.take();
    f.received = c.received; f.lost = c.lost; f.runs = c.runs;
    f.key_request = need_key_;
    f.ref_invalid = rfi_enabled_ && need_recovery_ && !need_key_ && delivered_any_;
    f.has_ack = rfi_enabled_ && delivered_any_ && !need_key_;
    f.ack_frame = last_delivered_;
    if (decack_enabled_ && decoded_frame_) {
      f.has_decoded = true;
      f.decoded_frame = *decoded_frame_;
      if (idle_enabled_ && idle_epoch_ && !f.key_request && !f.ref_invalid) {
        f.has_idle = true;
        f.idle_epoch = *idle_epoch_;
      }
    }
    if (delivery_enabled_) {
      f.has_delivery = true;
      f.delivered_bytes = delivered_bytes_window_;
      const auto elapsed = delivery_window_started_ ? now_us - delivery_window_start_us_ : 0;
      f.delivery_window_ms = uint16_t(std::clamp<int64_t>(elapsed / 1000, 1, 65535));
      delivered_bytes_window_ = 0;
      delivery_window_start_us_ = now_us;
      delivery_window_started_ = true;
    }
    const int64_t hi = frames_.empty() ? next_ : frames_.rbegin()->first;
    const int64_t settle_us = std::clamp<int64_t>(int64_t(rtt_ms_ * 250.0), 5000, 40000);
    for (auto& [id, pf] : frames_) {
      if (pf.done || is_useless(pf) || f.nacks.size() >= max_nacks) continue;
      if (pf.droppable && (now_us - pf.first_us > 15000 || id < hi)) continue;
      // A paced tail alone is not loss. Shorten the wait only for an
      // overtaken frame or a hole inside a block, after allowing reordering.
      const auto quiet_us = now_us - pf.last_us;
      if (quiet_us < reorder_us) continue;
      const bool overtaken = overtaken_after_reorder(id, now_us);
      for (size_t b = 0; b < pf.blocks.size() && f.nacks.size() < max_nacks; ++b) {
        const auto& block = pf.blocks[b];
        if (block.done || (quiet_us < settle_us && !has_gap(pf, block, overtaken))) continue;
        f.nacks.push_back({uint32_t(id), uint8_t(b), uint8_t(std::min(block.count, 254))});
      }
    }
    if (!need_key_ && !need_recovery_) {
      int64_t gap = next_;
      for (const auto& [id, pf] : frames_) {
        if (now_us - pf.first_us >= reorder_us) {
          for (; gap < id && f.nacks.size() < max_nacks; ++gap)
            f.nacks.push_back({uint32_t(gap), whole_frame, 0});
        }
        gap = id + 1;
      }
    }
    fast_nack_ = false;
    return f;
  }
  bool key_needed() const { return need_key_; }
  // The viewer uses this to enter its 10 ms feedback cadence. Only a
  // failed repair (need_recovery_) invalidates references on the wire.
  bool recovery_needed() const { return need_recovery_ || fast_nack_; }
  uint64_t recovered_shards() const { return recovered_; }
  uint64_t dropped_frames() const { return dropped_; }
  uint64_t t1_dropped() const { return t1_dropped_; }
  uint16_t queue_delay_ms() const { return queue_delay_ms_; }
  uint16_t effective_stale_queue_ms() const {
    return delivery_enabled_ ? uint16_t(std::clamp(3 * jitter_ms_ + 120, 140, 320)) : stale_queue_ms;
  }

 private:
  static constexpr int64_t reorder_us = 5000;
  // Bridge the first normal feedback interval. Once a NACK is sent the
  // viewer maintains repair cadence while the gap remains outstanding.
  static bool new_gap(int64_t age_us) { return age_us >= reorder_us && age_us < 40000; }
  struct Block {
    std::vector<std::vector<uint8_t>> shards;
    int count = 0;
    uint8_t highest_index = 0;
    bool done = false;
    std::vector<std::vector<uint8_t>> data;
  };
  struct Pending {
    uint32_t size = 0;
    uint8_t flags = 0;
    Layout layout;
    bool key = false, recovery = false, done = false, droppable = false;
    int64_t capture_ms = 0, first_us = 0, last_us = 0;
    std::vector<Block> blocks;
    std::vector<uint8_t> data;
  };
  static bool has_gap(const Pending& pf, const Block& block, bool overtaken) {
    return !pf.droppable && !block.done &&
        (overtaken || (block.count && block.highest_index >= block.count));
  }
  bool overtaken_after_reorder(int64_t id, int64_t now_us) const {
    const auto later = frames_.upper_bound(id);
    return later != frames_.end() && now_us - later->second.first_us >= reorder_us;
  }
  void complete_block(Pending& pf, size_t block) {
    auto& b = pf.blocks[block];
    const int k = pf.layout.ks[block];
    std::vector<const uint8_t*> ptrs(max_shards, nullptr);
    for (int i = 0; i < max_shards; ++i) if (!b.shards[size_t(i)].empty()) ptrs[size_t(i)] = b.shards[size_t(i)].data();
    int had = 0;
    for (int i = 0; i < k; ++i) had += ptrs[size_t(i)] != nullptr;
    if (!recover(k, pf.layout.shard_len, ptrs, b.data)) return;
    recovered_ += uint64_t(k - had);
    b.done = true;
    b.shards.clear();
    b.shards.shrink_to_fit();
  }
  void assemble(Pending& pf) {
    pf.data.reserve(pf.layout.shards() * pf.layout.shard_len);
    for (auto& b : pf.blocks) for (auto& s : b.data) pf.data.insert(pf.data.end(), s.begin(), s.end());
    pf.data.resize(pf.size);
    pf.blocks.clear();
    pf.done = true;
  }
  bool is_useless(const Pending& pf) const {
    return (need_key_ && !pf.key && !(pf.recovery && !key_reset_requested_)) ||
        (need_recovery_ && !pf.key && !pf.recovery);
  }
  bool is_stale(const Pending& pf, int64_t now_us) const {
    // Independent recovery points must remain deliverable even when the queue is deep.
    if (pf.key || pf.recovery) return false;
    // Keep startup capable of displaying its first complete key frame. There is no prior image
    // to preserve and its first shards may be spread over several pacing intervals.
    if (!delivered_any_ || !pf.done || queue_delay_ms_ <= effective_stale_queue_ms())
      return false;
    if (!delivery_enabled_) return true;
    // Path delay alone cannot be drained by discarding the only decodable
    // frame. Breaking that reference would stall playback until a repair
    // traverses the same queue. Require a sustained delay and a local backlog.
    return stale_queue_since_us_ != 0 &&
        now_us - stale_queue_since_us_ >= 350000 &&
        frames_.size() >= 4;
  }
  void drop(int64_t id) { frames_.erase(id); next_ = id + 1; }
  void skip_to(int64_t id) {
    dropped_ += uint64_t(id - next_);
    next_ = id;
    frames_.erase(frames_.begin(), frames_.lower_bound(id));
  }
  int64_t effective_give_up_us() const {
    if (rfi_enabled_ && delivered_any_)
      return std::clamp<int64_t>(int64_t(rtt_ms_ * 2200.0) + 40000, 120000, 450000);
    return give_up_us;
  }
  void request_repair(int64_t now_us) {
    if (rfi_enabled_ && delivered_any_) {
      need_recovery_ = true;
      if (recovery_requested_at_ == 0) recovery_requested_at_ = now_us;
    } else {
      // A recovery request may already be in flight. Keep that independent
      // recovery point eligible unless the decoder explicitly demanded a key.
      need_key_ = true;
      key_reset_requested_ = false;
    }
  }
  void deliver(int64_t now_us, std::vector<Frame>& out) {
    fast_nack_ = false;
    if (queue_delay_ms_ > effective_stale_queue_ms()) {
      if (stale_queue_since_us_ == 0) stale_queue_since_us_ = now_us;
    } else {
      stale_queue_since_us_ = 0;
    }
    const int64_t limit_us = effective_give_up_us();
    if (need_recovery_ && !need_key_ && recovery_requested_at_ > 0 && now_us - recovery_requested_at_ > rfi_timeout_us) {
      need_key_ = true;
    }
    while (true) {
      auto it = frames_.find(next_);
      if (it != frames_.end() && !it->second.done && it->second.droppable &&
          !it->second.key && !it->second.recovery) {
        auto newer = frames_.upper_bound(next_);
        const bool newer_complete_aged = std::any_of(newer, frames_.end(), [&](const auto& entry) {
          return entry.second.done && now_us - entry.second.first_us >= reorder_us;
        });
        const int64_t droppable_wait = std::min<int64_t>(25000, int64_t(rtt_ms_ * 500));
        if (newer != frames_.end() &&
            (now_us - it->second.first_us > droppable_wait || newer_complete_aged)) {
          ++t1_dropped_;
          ++dropped_;
          drop(next_);
          continue;
        }
      }
      // A complete independent frame can replace an incomplete frame and every gap before it.
      // Normal delta frames still wait for their references or the normal recovery deadline.
      if (it == frames_.end() || !it->second.done || is_useless(it->second)) {
        auto usable = std::find_if(frames_.upper_bound(next_), frames_.end(), [&](const auto& entry) {
          return entry.second.done && !is_stale(entry.second, now_us) &&
                 (entry.second.key || (need_recovery_ && entry.second.recovery));
        });
        if (usable != frames_.end()) {
          skip_to(usable->first);
          continue;
        }
      }
      if (it != frames_.end()) {
        auto& pf = it->second;
        if (is_useless(pf)) { ++dropped_; drop(next_); continue; }
        if (pf.done) {
          if (is_stale(pf, now_us)) {
            request_repair(now_us);
            ++dropped_;
            drop(next_);
            continue;
          }
          if (pf.key || pf.recovery) {
            need_key_ = false;
            need_recovery_ = false;
            recovery_requested_at_ = 0;
            if (pf.key) key_reset_requested_ = false;
          }
          out.push_back({uint32_t(next_), pf.key, std::move(pf.data), pf.capture_ms, pf.recovery, pf.droppable,
                         (pf.flags & shard_flag_final_static) != 0});
          delivered_any_ = true;
          last_delivered_ = uint32_t(next_);
          drop(next_);
          continue;
        }
        // Every independent refresh gets a stall deadline based on unique
        // shard progress, including refreshes during healthy playback.
        const bool progressing = (pf.key || pf.recovery) &&
            now_us - pf.first_us < 1000000 && now_us - pf.last_us <= limit_us;
        if (!progressing && now_us - pf.first_us > limit_us) {
          if (pf.droppable) ++t1_dropped_;
          else request_repair(now_us);
          ++dropped_;
          drop(next_);
          continue;
        }
        const bool overtaken = overtaken_after_reorder(next_, now_us);
        fast_nack_ = new_gap(now_us - pf.last_us) &&
            std::any_of(pf.blocks.begin(), pf.blocks.end(), [&](const Block& block) {
              return has_gap(pf, block, overtaken);
            });
        return;
      }
      auto later = frames_.upper_bound(next_);
      if (later != frames_.end() && ((need_key_ || need_recovery_) && later->second.done && !is_useless(later->second))) {
        skip_to(later->first);
        continue;
      }
      if (later != frames_.end()) {
        const auto gap = later->first - next_;
        // Bound stalls for small whole-frame gaps (e.g. a fully lost T1 or unrecoverable frame)
        // while still leaving >= 1.5*RTT + 25 ms for real reference-frame FEC/NACK repair.
        const int64_t gap_limit_us = (delivered_any_ && gap <= 2 && !need_key_ && !need_recovery_)
            ? std::clamp<int64_t>(int64_t(rtt_ms_ * 1500.0) + 25000, 75000, limit_us)
            : limit_us;
        if (now_us - later->second.first_us > gap_limit_us) {
          request_repair(now_us);
          skip_to(later->first);
          continue;
        }
        fast_nack_ = !need_key_ && !need_recovery_ && new_gap(now_us - later->second.first_us);
      }
      return;
    }
  }
  uint32_t session_, feedback_seq_ = 0, last_delivered_ = 0;
  int64_t next_ = 0, first_live_frame_ = INT64_MIN;
  bool started_ = false, delivered_any_ = false, need_key_ = true, need_recovery_ = false, rfi_enabled_ = false;
  bool key_reset_requested_ = false;
  bool fast_nack_ = false;
  bool delivery_enabled_ = false, delivery_window_started_ = false;
  int jitter_ms_ = 0;
  double rtt_ms_ = 60.0;
  int64_t recovery_requested_at_ = 0, delivery_window_start_us_ = 0;
  int64_t stale_queue_since_us_ = 0;
  std::map<int64_t, Pending> frames_;
  LossWindow loss_;
  uint16_t queue_delay_ms_ = 0;
  uint64_t recovered_ = 0, dropped_ = 0, t1_dropped_ = 0;
  uint32_t delivered_bytes_window_ = 0;
  bool idle_enabled_ = false, decack_enabled_ = false;
  std::optional<uint32_t> decoded_frame_, idle_epoch_;
};
}  // namespace rdpplus::rdpt
