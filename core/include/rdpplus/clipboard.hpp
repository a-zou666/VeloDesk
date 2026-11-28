#pragma once
#include <span>
#include <cstdint>
namespace rdpplus {
// Text only, UTF-16LE, at most 32K code units. Empty text clears the clipboard.
inline bool valid_clipboard(std::span<const uint8_t> b) {
  if(b.size()>65536||b.size()%2)return false;
  auto unit=[&](size_t i){return uint16_t(b[i])|(uint16_t(b[i+1])<<8);};
  for(size_t i=0;i<b.size();i+=2){auto c=unit(i);if(!c)return false;
    if(c>=0xd800&&c<=0xdbff){if(i+3>=b.size())return false;auto low=unit(i+2);if(low<0xdc00||low>0xdfff)return false;i+=2;}
    else if(c>=0xdc00&&c<=0xdfff)return false;
  }return true;
}
}
