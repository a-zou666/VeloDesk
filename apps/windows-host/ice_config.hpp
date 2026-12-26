#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>
#include <algorithm>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "rdpplus/rdpt/control.hpp"
#include "rdpplus/rdpt/relay.hpp"

struct IceConfig {
  using RelayServer = std::pair<std::string,uint16_t>;
  std::vector<std::string> urls;
  std::vector<RelayServer> rdpt_relays;
  std::string username,password;

  static std::optional<std::string> normalize_ip(const std::string& ip) {
    IN_ADDR v4{};IN6_ADDR v6{};char text[INET6_ADDRSTRLEN]={};
    if(InetPtonA(AF_INET,ip.c_str(),&v4)==1&&InetNtopA(AF_INET,&v4,text,sizeof(text)))return std::string(text);
    if(InetPtonA(AF_INET6,ip.c_str(),&v6)==1&&InetNtopA(AF_INET6,&v6,text,sizeof(text)))return std::string(text);
    return std::nullopt;
  }

  bool allows_rdpt_relay(const rdpplus::rdpt::Candidate& candidate) const {
    const auto ip=normalize_ip(candidate.ip);
    if(!ip)return false;
    return std::any_of(rdpt_relays.begin(),rdpt_relays.end(),[&](const RelayServer& relay) {
      return relay.first==*ip&&relay.second==candidate.port;
    });
  }

  // A legacy offer can list two addresses. The first rcand is the line
  // chosen by the viewer. Never search the rest for an alternate match.
  std::optional<rdpplus::rdpt::Candidate> selected_relay(const rdpplus::rdpt::Offer& offer) const {
    if (offer.relays.empty() || !allows_rdpt_relay(offer.relays.front())) return std::nullopt;
    return offer.relays.front();
  }

  static IceConfig parse(const std::string& text) {
    if(text.size()>4096)throw std::runtime_error("Relay configuration too large");
    std::istringstream in(text);std::string version,first,second,mode;IceConfig result;
    std::getline(in,version);std::getline(in,first);std::getline(in,second);
    std::getline(in,result.username);std::getline(in,result.password);std::getline(in,mode);
    if(version!="rdpplus-ice-v1"||!first.starts_with("turn:")||!second.starts_with("turn:")||
       result.username.empty()||result.password.empty()||mode!="relay")
      throw std::runtime_error("Invalid authenticated relay configuration");
    const auto add_rdpt_relay=[&](RelayServer endpoint) {
      if(std::find(result.rdpt_relays.begin(),result.rdpt_relays.end(),endpoint)!=result.rdpt_relays.end())return;
      if(result.rdpt_relays.size()>=rdpplus::rdpt::max_relays)throw std::runtime_error("Too many RDPT relay endpoints");
      result.rdpt_relays.push_back(std::move(endpoint));
    };
    for(const auto& url:{first,second}) {
      if(std::any_of(url.begin(),url.end(),[](unsigned char c){return c<=0x20||c==0x7f;}))throw std::runtime_error("Invalid TURN relay URL character");
      const auto query=url.find('?');
      const auto transport=query==std::string::npos?std::string("transport=udp"):url.substr(query+1);
      if(transport!="transport=udp"&&transport!="transport=tcp")throw std::runtime_error("Invalid TURN relay transport");
      auto endpoint=rdpplus::rdpt::relay_server_from_url(url.substr(0,query));
      if(!endpoint)throw std::runtime_error("Invalid TURN relay endpoint");
      const auto ip=normalize_ip(endpoint->first);
      if(!ip)throw std::runtime_error("TURN relay endpoint must use an IP address");
      const bool bracketed=url.size()>5&&url[5]=='[';
      if(bracketed!=(ip->find(':')!=std::string::npos))throw std::runtime_error("Invalid TURN relay address syntax");
      if(transport=="transport=udp")add_rdpt_relay({*ip,endpoint->second});
    }
    std::string line;
    while(std::getline(in,line)) {
      if(!line.empty()&&line.back()=='\r')line.pop_back();
      if(line.empty())continue;
      constexpr std::string_view prefix="rdpt-relay ";
      if(!line.starts_with(prefix))throw std::runtime_error("Invalid authenticated RDPT relay endpoint");
      auto endpoint=rdpplus::rdpt::relay_server_from_url("turn:"+line.substr(prefix.size()));
      if(!endpoint)throw std::runtime_error("Invalid authenticated RDPT relay endpoint");
      const auto ip=normalize_ip(endpoint->first);
      if(!ip)throw std::runtime_error("RDPT relay endpoint must use an IP address");
      endpoint->first=*ip;
      add_rdpt_relay(*endpoint);
    }
    result.urls={first};
    if(second!=first)result.urls.push_back(second);
    return result;
  }
  void apply(webrtc::PeerConnectionInterface::RTCConfiguration& config) const {
    // Empty configuration is used only by the in-process WebRTC self-test.
    if(urls.empty())return;
    webrtc::PeerConnectionInterface::IceServer server;
    server.urls={urls.front()};server.username=username;server.password=password;config.servers.push_back(server);
    config.type=webrtc::PeerConnectionInterface::kRelay;
  }
};
