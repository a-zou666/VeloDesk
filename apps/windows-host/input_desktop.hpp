#pragma once
#include <windows.h>
#include <wtsapi32.h>
#include <chrono>
#include <cwchar>
#include <iostream>
#include <mutex>
#include <string>
#include "managed_launch.hpp"

// UAC prompts and the lock screen run on the Winlogon desktop. Only a SYSTEM
// process can open it; such a process must move each capture or input thread
// to the desktop currently receiving input. Elsewhere this is a cheap no-op.
inline void log_input_desktop_failure(const char* operation, DWORD error) {
  static std::mutex mutex;
  static std::string last_key;
  static auto last_log = std::chrono::steady_clock::time_point{};
  const auto now = std::chrono::steady_clock::now();
  const std::string key = std::string(operation) + ":" + std::to_string(error);
  std::lock_guard lock(mutex);
  if (key != last_key || last_log == std::chrono::steady_clock::time_point{} ||
      now - last_log >= std::chrono::seconds(5)) {
    std::cerr << "INPUT_DESKTOP " << operation << " failed err=" << error << '\n';
    last_key = key;
    last_log = now;
  }
}

inline bool follow_input_desktop(bool system_host = true) {
  thread_local HDESK attached=nullptr;
  const DWORD access = system_host ? GENERIC_ALL : (DESKTOP_READOBJECTS | DESKTOP_SWITCHDESKTOP);
  SetLastError(ERROR_SUCCESS);
  HDESK input=OpenInputDesktop(0,FALSE,access);
  if(!input){log_input_desktop_failure("OpenInputDesktop",GetLastError());return false;}
  wchar_t current[64]{},wanted[64]{};DWORD bytes=0;
  SetLastError(ERROR_SUCCESS);
  const bool current_ok=GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()),UOI_NAME,current,sizeof(current)-sizeof(wchar_t),&bytes)!=FALSE;
  const DWORD current_error=GetLastError();
  if(!current_ok){log_input_desktop_failure("GetUserObjectInformationW(current)",current_error);CloseDesktop(input);return false;}
  SetLastError(ERROR_SUCCESS);
  const bool wanted_ok=GetUserObjectInformationW(input,UOI_NAME,wanted,sizeof(wanted)-sizeof(wchar_t),&bytes)!=FALSE;
  const DWORD wanted_error=GetLastError();
  if(!wanted_ok){log_input_desktop_failure("GetUserObjectInformationW(input)",wanted_error);CloseDesktop(input);return false;}
  if(wcscmp(current,wanted)==0){CloseDesktop(input);return true;}
  SetLastError(ERROR_SUCCESS);
  if(!SetThreadDesktop(input)){log_input_desktop_failure("SetThreadDesktop",GetLastError());CloseDesktop(input);return false;}
  if(attached)CloseDesktop(attached);
  attached=input;return true;
}

inline bool running_as_system() {
  HANDLE token=nullptr;if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token))return false;
  alignas(TOKEN_USER) unsigned char buffer[128];DWORD bytes=0;bool system=false;
  if(GetTokenInformation(token,TokenUser,buffer,sizeof(buffer),&bytes))
    system=IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid,WinLocalSystemSid);
  CloseHandle(token);return system;
}

struct WtsConnectStateQuery {
  WTS_CONNECTSTATE_CLASS state = WTSDisconnected;
  DWORD session_id = WTS_CURRENT_SESSION;
  bool succeeded = false;
  DWORD error = ERROR_SUCCESS;
};

inline const char* wts_connect_state_name(WTS_CONNECTSTATE_CLASS state) {
  switch(state) {
    case WTSActive: return "WTSActive";
    case WTSConnected: return "WTSConnected";
    case WTSConnectQuery: return "WTSConnectQuery";
    case WTSShadow: return "WTSShadow";
    case WTSDisconnected: return "WTSDisconnected";
    case WTSIdle: return "WTSIdle";
    case WTSListen: return "WTSListen";
    case WTSReset: return "WTSReset";
    case WTSDown: return "WTSDown";
    case WTSInit: return "WTSInit";
    default: return "WTSUnknown";
  }
}

inline WtsConnectStateQuery query_wts_connect_state() {
  WtsConnectStateQuery result;
  DWORD session_id=0;
  if(ProcessIdToSessionId(GetCurrentProcessId(),&session_id))result.session_id=session_id;
  LPWSTR buffer=nullptr;DWORD bytes=0;
  SetLastError(ERROR_SUCCESS);
  const bool queried=WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE,result.session_id,WTSConnectState,&buffer,&bytes)!=FALSE;
  if(queried&&buffer&&bytes>=sizeof(WTS_CONNECTSTATE_CLASS)) {
    result.state=*reinterpret_cast<const WTS_CONNECTSTATE_CLASS*>(buffer);
    result.succeeded=true;
  } else {
    result.error=GetLastError();
    if(result.error==ERROR_SUCCESS)result.error=ERROR_INVALID_DATA;
  }
  if(buffer)WTSFreeMemory(buffer);

  static std::mutex mutex;
  static bool initialized=false,last_succeeded=false;
  static DWORD last_session=WTS_CURRENT_SESSION,last_error=ERROR_SUCCESS;
  static WTS_CONNECTSTATE_CLASS last_state=WTSDisconnected;
  std::lock_guard lock(mutex);
  const bool changed=!initialized||result.session_id!=last_session||result.succeeded!=last_succeeded||
      (result.succeeded?result.state!=last_state:result.error!=last_error);
  if(changed) {
    std::cerr << "WTS_STATE session_id=" << result.session_id;
    if(result.succeeded)std::cerr << " state=" << wts_connect_state_name(result.state);
    else std::cerr << " query_failed err=" << result.error;
    std::cerr << '\n';
    initialized=true;
    last_session=result.session_id;
    last_succeeded=result.succeeded;
    last_state=result.state;
    last_error=result.error;
  }
  return result;
}

inline bool is_session_disconnected() {
  const auto state=query_wts_connect_state();
  return state.succeeded&&state.state==WTSDisconnected;
}

// When the user closes Windows RDP, Windows leaves the session disconnected with
// no display surface. A SYSTEM host can move its own session back to the physical
// console (equivalent to `tscon <id> /dest:console`).
inline bool reattach_disconnected_session_to_console(bool is_system) {
  // Only the supervisor selects the console of a service-managed host.
  if(!is_system || managed_console_policy() || !is_session_disconnected())return false;
  static std::mutex mutex;
  static std::chrono::steady_clock::time_point last_attempt{};
  std::lock_guard lock(mutex);
  const auto now=std::chrono::steady_clock::now();
  if(last_attempt!=std::chrono::steady_clock::time_point{}&&now-last_attempt<std::chrono::seconds(5))return false;
  last_attempt=now;
  DWORD my_session=0;
  if(!ProcessIdToSessionId(GetCurrentProcessId(),&my_session))return false;
  const DWORD console_session=WTSGetActiveConsoleSessionId();
  if(console_session==0xFFFFFFFFu||console_session==my_session)return false;
  if(WTSConnectSessionW(my_session,console_session,const_cast<LPWSTR>(L""),TRUE)){
    std::cout<<"SESSION_CONSOLE_REATTACH ok from_session="<<my_session<<" target_console="<<console_session<<'\n';
    return true;
  }
  std::cerr<<"SESSION_CONSOLE_REATTACH failed from_session="<<my_session<<" target_console="<<console_session<<" err="<<GetLastError()<<'\n';
  return false;
}
