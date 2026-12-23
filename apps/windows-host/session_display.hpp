#pragma once
#include <windows.h>
#include <iostream>
#include <optional>
#include "rdpplus/quality.hpp"

namespace rdpplus {
using DisplaySize = std::pair<int,int>;

// Legacy display hints only set encoder limits. Require an explicit session-level request.
inline std::optional<DisplaySize> requested_display(std::string_view offer) {
  std::optional<DisplaySize> target;
  bool windows=false, adapt=false;
  while(!offer.empty()){
    auto end=offer.find('\n');
    auto line=offer.substr(0,end);
    if(line.ends_with('\r'))line.remove_suffix(1);
    if(line.starts_with("m="))break;
    if(line=="a=x-rdpplus-client:windows")windows=true;
    if(line=="a=x-rdpplus-match-display:1")adapt=true;
    if(line.starts_with("a=x-rdpplus-display:")){
      if(target)return std::nullopt;
      target=display_hint(line);
      if(!target)return std::nullopt;
    }
    if(end==offer.npos)break;
    offer.remove_prefix(end+1);
  }
  return windows&&adapt?target:std::nullopt;
}

inline bool better_mode(DisplaySize target,DisplaySize candidate,std::optional<DisplaySize> best){
  if(candidate.first*static_cast<long long>(target.second)!=candidate.second*static_cast<long long>(target.first))return false;
  return !best||std::abs(candidate.first-target.first)<std::abs(best->first-target.first);
}

class SessionDisplay {
  DEVMODEW original_{};
  DISPLAY_DEVICEW primary_{};
  std::optional<DisplaySize> applied_;
  static DisplaySize size(const DEVMODEW& m){return {int(m.dmPelsWidth),int(m.dmPelsHeight)};}
  bool current(DEVMODEW& m) const {
    m.dmSize=sizeof(m);
    return EnumDisplaySettingsW(primary_.DeviceName,ENUM_CURRENT_SETTINGS,&m)!=FALSE;
  }
public:
  SessionDisplay(const SessionDisplay&)=delete;
  SessionDisplay& operator=(const SessionDisplay&)=delete;
  explicit SessionDisplay(std::optional<DisplaySize> target){
    if(!target)return;
    if(GetSystemMetrics(SM_REMOTESESSION)!=0){
      std::cerr<<"DISPLAY_MATCH skipped=remote_session\n";return;
    }
    if(GetSystemMetrics(SM_CMONITORS)!=1){
      std::cerr<<"DISPLAY_MATCH skipped=multiple_monitors\n";return;
    }
    primary_.cb=sizeof(primary_);
    for(DWORD i=0;;++i){
      if(!EnumDisplayDevicesW(nullptr,i,&primary_,0)){
        std::cerr<<"DISPLAY_MATCH failed=primary\n";return;
      }
      if(primary_.StateFlags&DISPLAY_DEVICE_PRIMARY_DEVICE)break;
    }
    if(!current(original_)){std::cerr<<"DISPLAY_MATCH failed=current_mode\n";return;}
    if(size(original_)==target)return;
    std::optional<DisplaySize> best;
    DEVMODEW mode{};
    mode.dmSize=sizeof(mode);
    for(DWORD i=0;EnumDisplaySettingsW(primary_.DeviceName,i,&mode);++i){
      if(mode.dmBitsPerPel!=original_.dmBitsPerPel||mode.dmDisplayOrientation!=original_.dmDisplayOrientation||
         (mode.dmDisplayFlags&DM_INTERLACED))continue;
      if(better_mode(*target,size(mode),best))best=size(mode);
    }
    if(!best){std::cerr<<"DISPLAY_MATCH skipped=no_matching_aspect\n";return;}
    if(best==size(original_))return;
    DEVMODEW change=original_;
    change.dmFields=DM_PELSWIDTH|DM_PELSHEIGHT;
    change.dmPelsWidth=best->first;
    change.dmPelsHeight=best->second;
    LONG result=DISP_CHANGE_FAILED;
    for(int attempt=0;attempt<5;++attempt){
      result=ChangeDisplaySettingsExW(primary_.DeviceName,&change,nullptr,CDS_TEST,nullptr);
      if(result==DISP_CHANGE_SUCCESSFUL)
        result=ChangeDisplaySettingsExW(primary_.DeviceName,&change,nullptr,CDS_FULLSCREEN,nullptr);
      if(result!=DISP_CHANGE_FAILED||attempt==4)break;
      Sleep(250);
    }
    if(result!=DISP_CHANGE_SUCCESSFUL){
      std::cerr<<"DISPLAY_MATCH failed=change code="<<result<<'\n';return;
    }
    applied_=best;
    std::cout<<"DISPLAY_MATCH applied="<<best->first<<'x'<<best->second<<'\n';
  }
  ~SessionDisplay(){
    if(!applied_)return;
    DEVMODEW now{};
    if(!current(now)||size(now)!=applied_||now.dmDisplayOrientation!=original_.dmDisplayOrientation){
      std::cerr<<"DISPLAY_RESTORE skipped=display_changed\n";return;
    }
    auto result=ChangeDisplaySettingsExW(primary_.DeviceName,&original_,nullptr,0,nullptr);
    if(result!=DISP_CHANGE_SUCCESSFUL)std::cerr<<"DISPLAY_RESTORE failed code="<<result<<'\n';
    else std::cout<<"DISPLAY_RESTORE ok\n";
  }
};
}
