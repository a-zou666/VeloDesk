#pragma once
#include <charconv>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <cstdint>
namespace rdpplus {
inline std::optional<uint64_t> media_request(const std::string& sdp) {
  constexpr std::string_view prefix="a=x-rdpplus-media-request:";
  std::optional<uint64_t> result;
  size_t pos=0;
  while(pos<sdp.size()){
    auto end=sdp.find('\n',pos);if(end==std::string::npos)end=sdp.size();
    std::string_view line(sdp.data()+pos,end-pos);
    if(!line.empty()&&line.back()=='\r')line.remove_suffix(1);
    if(line.starts_with(prefix)){
      line.remove_prefix(prefix.size());uint64_t id=0;
      auto parsed=std::from_chars(line.data(),line.data()+line.size(),id);
      if(result||parsed.ec!=std::errc()||parsed.ptr!=line.data()+line.size()||id==0)throw std::runtime_error("Invalid media request identifier");
      result=id;
    }
    pos=end+1;
  }
  return result;
}
inline std::string media_request_sdp(std::string sdp,uint64_t id){
  if(!id||media_request(sdp))throw std::runtime_error("Duplicate media request identifier");
  const auto at=sdp.find("m=");if(at==std::string::npos)throw std::runtime_error("Media SDP section missing");
  sdp.insert(at,"a=x-rdpplus-media-request:"+std::to_string(id)+"\r\n");return sdp;
}
class MediaAnswerGate {
 public:
  void start(uint64_t request){request_=request;answered_=false;}
  bool accept(std::optional<uint64_t> request){
    if(!request_||answered_||(request&&*request!=request_))return false;
    answered_=true;return true;
  }
 private:
  uint64_t request_=0;bool answered_=false;
};
}
