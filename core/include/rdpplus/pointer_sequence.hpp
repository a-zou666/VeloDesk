#pragma once
#include <cstdint>
#include <optional>
namespace rdpplus {
class PointerSequence {
 public:
  enum class Arrival { fresh, old, expired, invalid };
  void reset(uint64_t epoch) { epoch_=epoch;last_=0;minimum_.reset(); }
  Arrival arrive(uint64_t epoch,uint64_t seq,int64_t sent_ms,int64_t received_ms) {
    if(epoch!=epoch_||!epoch_||!seq||sent_ms<0)return Arrival::invalid;
    if(seq<=last_)return Arrival::old;
    last_=seq;
    const auto offset=received_ms-sent_ms;
    if(!minimum_||offset<*minimum_)minimum_=offset;
    return offset-*minimum_>50 ? Arrival::expired : Arrival::fresh;
  }
 private:
  uint64_t epoch_=0,last_=0;
  std::optional<int64_t> minimum_;
};
}
