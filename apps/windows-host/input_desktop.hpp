#pragma once
#include <windows.h>
#include <wtsapi32.h>
#include <chrono>
#include <cwchar>
#include <iostream>
#include <mutex>
#include "managed_launch.hpp"

// UAC prompts and the lock screen run on the Winlogon desktop. Only a SYSTEM
// process can open it; such a process must move each capture or input thread
// to the desktop currently receiving input. Elsewhere this is a cheap no-op.
inline bool follow_input_desktop() {
  thread_local HDESK attached=nullptr;
  HDESK input=OpenInputDesktop(0,FALSE,GENERIC_ALL);
  if(!input)return false;
  wchar_t current[64]{},wanted[64]{};DWORD bytes=0;
  GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()),UOI_NAME,current,sizeof(current)-sizeof(wchar_t),&bytes);
  GetUserObjectInformationW(input,UOI_NAME,wanted,sizeof(wanted)-sizeof(wchar_t),&bytes);
  if(wcscmp(current,wanted)==0){CloseDesktop(input);return true;}
  if(!SetThreadDesktop(input)){CloseDesktop(input);return false;}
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

inline bool is_session_disconnected() {
  LPWSTR buffer=nullptr;DWORD bytes=0;
  if(!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE,WTS_CURRENT_SESSION,WTSConnectState,&buffer,&bytes)||!buffer)
    return false;
  bool disconnected=bytes>=sizeof(WTS_CONNECTSTATE_CLASS)&&*reinterpret_cast<const WTS_CONNECTSTATE_CLASS*>(buffer)==WTSDisconnected;
  WTSFreeMemory(buffer);
  return disconnected;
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
