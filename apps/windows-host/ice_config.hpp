#pragma once
#include <algorithm>
#include <optional>
#include <sstream>

struct IceConfig {
  std::vector<std::string> urls;
  std::string username,password;
  bool relay_only=false;
  static IceConfig parse(const std::string& text) {
    if(text.size()>4096)throw std::runtime_error("Relay configuration too large");
    std::istringstream in(text);std::string version,first,second,mode;IceConfig result;
    std::getline(in,version);std::getline(in,first);std::getline(in,second);
    std::getline(in,result.username);std::getline(in,result.password);std::getline(in,mode);
    if(version!="rdpplus-ice-v1"||!first.starts_with("turn:")||!second.starts_with("turn:")||
       result.username.empty()||result.password.empty()||(mode!="all"&&mode!="relay"))
      throw std::runtime_error("Invalid authenticated relay configuration");
    result.urls={first};
    if(second!=first)result.urls.push_back(second);
    result.relay_only=mode=="relay";return result;
  }
  // Relayed over TCP from both ends: carriers that throttle long UDP flows leave it alone.
  std::optional<IceConfig> tcp_only() const {
    IceConfig tcp=*this;tcp.relay_only=true;tcp.urls.clear();
    for(const auto& url:urls)if(url.find("transport=tcp")!=std::string::npos)tcp.urls.push_back(url);
    if(tcp.urls.empty())return std::nullopt;
    return tcp;
  }
  void apply(webrtc::PeerConnectionInterface::RTCConfiguration& config) const {
    if(!urls.empty()) {
      webrtc::PeerConnectionInterface::IceServer server;
      server.urls=urls;server.username=username;server.password=password;config.servers.push_back(server);
      if(relay_only)config.type=webrtc::PeerConnectionInterface::kRelay;
      else {
        webrtc::PeerConnectionInterface::IceServer stun;
        for(const auto& url:urls)if(url.starts_with("turn:")&&url.find("transport=tcp")==std::string::npos){
          auto address=url.substr(5,url.find('?')==std::string::npos?std::string::npos:url.find('?')-5);
          auto value="stun:"+address;
          if(!address.empty()&&address.find_first_of(" /@\r\n")==std::string::npos&&std::find(stun.urls.begin(),stun.urls.end(),value)==stun.urls.end())stun.urls.push_back(value);
        }
        if(!stun.urls.empty())config.servers.push_back(stun);
      }
    }
  }
};
