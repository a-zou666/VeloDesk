#pragma once
#include <filesystem>

// Optional desktop launcher integration. Console and self-test entry points work
// without these variables. A dead launcher is treated as a graceful stop request.
class LauncherController {
 public:
  LauncherController() {
    auto event=environment(L"RDPPLUS_STOP_EVENT");
    auto parent=environment(L"RDPPLUS_PARENT_PID");
    status_path_=environment(L"RDPPLUS_STATUS_FILE");
    stop_path_=environment(L"RDPPLUS_STOP_FILE");
    if(!event.empty()) {
      stop_=OpenEventW(SYNCHRONIZE,FALSE,event.c_str());
      if(!stop_)throw std::runtime_error("Cannot open launcher stop event");
    }
    if(!parent.empty()) {
      parent_=OpenProcess(SYNCHRONIZE,FALSE,std::stoul(parent));
      if(!parent_)throw std::runtime_error("Launcher is no longer running");
    }
  }
  ~LauncherController(){if(stop_)CloseHandle(stop_);if(parent_)CloseHandle(parent_);}
  bool active() const {
    return running&&(stop_path_.empty()||GetFileAttributesW(stop_path_.c_str())==INVALID_FILE_ATTRIBUTES)&&(!stop_||WaitForSingleObject(stop_,0)==WAIT_TIMEOUT)&&
                    (!parent_||WaitForSingleObject(parent_,0)==WAIT_TIMEOUT);
  }
  void status(const std::string& value) {
    if(status_path_.empty()||value==last_)return;
    std::ofstream out(std::filesystem::path(status_path_),std::ios::trunc);
    out<<value<<'\n';out.close();if(out)last_=value;
  }
 private:
  static std::wstring environment(const wchar_t* name) {
    DWORD length=GetEnvironmentVariableW(name,nullptr,0);if(!length)return {};
    std::wstring value(length,L'\0');
    DWORD actual=GetEnvironmentVariableW(name,value.data(),length);
    if(!actual||actual>=length)return {};value.resize(actual);return value;
  }
  HANDLE stop_=nullptr,parent_=nullptr;std::wstring status_path_,stop_path_;std::string last_;
};
