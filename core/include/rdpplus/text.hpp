#pragma once
#include "protocol.hpp"
namespace rdpplus {
// Reject malformed Unicode before sending any key event (including lone surrogates).
inline std::optional<std::vector<uint16_t>> text_units(std::span<const uint8_t> bytes) {
  if(!valid_payload_size(Type::text,bytes.size()))return std::nullopt;
  std::vector<uint16_t> units;
  for(size_t i=0;i<bytes.size();i+=2){
    uint16_t u=uint16_t(get(bytes,i,2));
    if(!u || (u>=0xdc00&&u<=0xdfff))return std::nullopt;
    units.push_back(u);
    if(u>=0xd800&&u<=0xdbff){
      if(i+3>=bytes.size())return std::nullopt;
      uint16_t low=uint16_t(get(bytes,i+2,2));if(low<0xdc00||low>0xdfff)return std::nullopt;
      units.push_back(low);i+=2;
    }
  }
  return units;
}
}
