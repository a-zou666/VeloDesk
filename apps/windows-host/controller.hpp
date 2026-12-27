#pragma once
#include <windows.h>
#include <filesystem>
#include <stdexcept>
#include "managed_launch.hpp"

// Optional desktop launcher integration. Console and self-test entry points work
// without these variables. A dead launcher is treated as a graceful stop request.
class LauncherController {
 public:
  LauncherController() {
    auto event=environment(L"RDPPLUS_STOP_EVENT");
    auto parent=environment(L"RDPPLUS_PARENT_PID");
    status_path_=environment(L"RDPPLUS_STATUS_FILE");
    stop_path_=environment(L"RDPPLUS_STOP_FILE");
    const auto policy=environment(L"RDPPLUS_MANAGED_CONSOLE");
    if(!policy.empty() || !parent.empty()){
      DWORD session=0;
      if(!ProcessIdToSessionId(GetCurrentProcessId(),&session) || !valid_console_id(session))
        throw std::runtime_error("Managed media requires an interactive session");
      if(!policy.empty()){
        const DWORD physical=stable_console_session();
        if(policy!=L"1" || (physical!=session && !rdp_session(session)))
          throw std::runtime_error("Managed console changed during startup");
        session_=session;
        on_console_=physical==session;
      }
    }
    if(!parent.empty()) {
      if(parent.size()>10 || parent.find_first_not_of(L"0123456789")!=std::wstring::npos)
        throw std::runtime_error("Invalid launcher PID");
      parent_=OpenProcess(SYNCHRONIZE,FALSE,std::stoul(parent));
      if(!parent_)throw std::runtime_error("Launcher is no longer running");
    }
    if(!event.empty()) {
      stop_=OpenEventW(SYNCHRONIZE,FALSE,event.c_str());
      if(!stop_){
        if(parent_)CloseHandle(parent_);
        throw std::runtime_error("Cannot open launcher stop event");
      }
    }
  }
  ~LauncherController(){if(stop_)CloseHandle(stop_);if(parent_)CloseHandle(parent_);}
  LauncherController(const LauncherController&)=delete;
  LauncherController& operator=(const LauncherController&)=delete;
  bool active() const {
    if(session_){
      if(retired_)return false;
      // An RDP host stays in its own session through disconnect. Once it
      // reaches the console, losing that console retires it permanently.
      const DWORD physical=stable_console_session();
      if(physical==session_)on_console_=true;
      else if(on_console_){
        retired_=true;
        return false;
      }
    }
    if(!stop_path_.empty()) {
      if(GetFileAttributesW(stop_path_.c_str())!=INVALID_FILE_ATTRIBUTES)return false;
      if(GetLastError()!=ERROR_FILE_NOT_FOUND)throw std::runtime_error("Launcher stop path unavailable");
    }
    return running&&(!stop_||WaitForSingleObject(stop_,0)==WAIT_TIMEOUT)&&
                    (!parent_||WaitForSingleObject(parent_,0)==WAIT_TIMEOUT);
  }
  void status(const std::string& value) {
    if(status_path_.empty()||value==last_)return;
    managed_io::write_status(status_path_,value);
    last_=value;
  }
 private:
  static std::wstring environment(const wchar_t* name) {
    DWORD length=GetEnvironmentVariableW(name,nullptr,0);if(!length)return {};
    std::wstring value(length,L'\0');
    DWORD actual=GetEnvironmentVariableW(name,value.data(),length);
    if(!actual||actual>=length)return {};value.resize(actual);return value;
  }
  DWORD session_=0;
  mutable bool on_console_=false,retired_=false;
  HANDLE stop_=nullptr,parent_=nullptr;std::wstring status_path_,stop_path_;std::string last_;
};
