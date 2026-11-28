#pragma once
// The elevated host (already approved through UAC) asks the RDPPlusHelper
// service to start the same binary as SYSTEM in the caller's session. Only a
// SYSTEM process can capture and inject into UAC prompts and the lock screen.
#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>

inline constexpr wchar_t kHelperService[]=L"RDPPlusHelper";
inline constexpr wchar_t kHelperPipe[]=L"\\\\.\\pipe\\RDPPlus-Helper";

// Request (UTF-16): "<launcher pid>\n<absolute session\\host.conf>".
// Reply (ASCII): "started <pid> <process handle valid in the caller>" or "error <reason>".
inline std::wstring relay_request(unsigned long parent,const std::filesystem::path& config){return std::to_wstring(parent)+L"\n"+config.wstring();}
inline bool parse_relay_request(const std::wstring& request,std::wstring& parent,std::filesystem::path& config){
  auto split=request.find(L'\n');if(split==std::wstring::npos)return false;
  parent=request.substr(0,split);auto path=request.substr(split+1);
  if(parent.empty()||parent.find_first_not_of(L"0123456789")!=std::wstring::npos)return false;
  if(path.empty()||path.find_first_of(L"\"\n\r")!=std::wstring::npos)return false;
  config=path;return true;
}

// Returns the SYSTEM host's exit code, or nothing when this host should keep
// running itself (helper not installed, not running, or refused).
inline std::optional<DWORD> relay_to_system(unsigned long parent,const std::filesystem::path& config,std::string& reason){
  SC_HANDLE scm=OpenSCManagerW(nullptr,nullptr,SC_MANAGER_CONNECT);
  if(!scm){reason="scm_"+std::to_string(GetLastError());return {};}
  SC_HANDLE service=OpenServiceW(scm,kHelperService,SERVICE_START|SERVICE_QUERY_STATUS);
  if(!service){reason=GetLastError()==ERROR_SERVICE_DOES_NOT_EXIST?"not_installed":"open_"+std::to_string(GetLastError());CloseServiceHandle(scm);return {};}
  DWORD servicePid=0;
  if(StartServiceW(service,0,nullptr)||GetLastError()==ERROR_SERVICE_ALREADY_RUNNING){
    for(int i=0;i<50;++i){
      SERVICE_STATUS_PROCESS status{};DWORD bytes=0;
      if(!QueryServiceStatusEx(service,SC_STATUS_PROCESS_INFO,reinterpret_cast<BYTE*>(&status),sizeof(status),&bytes))break;
      if(status.dwCurrentState==SERVICE_RUNNING){servicePid=status.dwProcessId;break;}
      if(status.dwCurrentState==SERVICE_STOPPED&&i>0)break;
      Sleep(100);
    }
    if(!servicePid)reason="not_running";
  }else reason="start_"+std::to_string(GetLastError());
  CloseServiceHandle(service);CloseServiceHandle(scm);
  if(!servicePid)return {};
  // Identification only: a squatting pipe server must not be able to act as this elevated process.
  HANDLE pipe=INVALID_HANDLE_VALUE;
  for(int attempt=0;attempt<2&&pipe==INVALID_HANDLE_VALUE;++attempt){
    pipe=CreateFileW(kHelperPipe,GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_EXISTING,SECURITY_SQOS_PRESENT|SECURITY_IDENTIFICATION,nullptr);
    if(pipe==INVALID_HANDLE_VALUE&&!WaitNamedPipeW(kHelperPipe,3000))break;
  }
  if(pipe==INVALID_HANDLE_VALUE){reason="pipe_"+std::to_string(GetLastError());return {};}
  ULONG owner=0;
  if(!GetNamedPipeServerProcessId(pipe,&owner)||owner!=servicePid){CloseHandle(pipe);reason="pipe_owner";return {};}
  DWORD mode=PIPE_READMODE_MESSAGE;SetNamedPipeHandleState(pipe,&mode,nullptr,nullptr);
  auto request=relay_request(parent,config);DWORD written=0;char reply[128]{};DWORD read=0;
  bool exchanged=WriteFile(pipe,request.data(),DWORD(request.size()*sizeof(wchar_t)),&written,nullptr)&&ReadFile(pipe,reply,sizeof(reply)-1,&read,nullptr);
  CloseHandle(pipe);
  if(!exchanged){reason="exchange";return {};}
  unsigned long child=0;unsigned long long handle=0;
  if(sscanf_s(reply,"started %lu %llu",&child,&handle)!=2||!handle){reason=std::string(reply,read).substr(0,80);return {};}
  HANDLE process=reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle));
  std::cout<<"HOST_SYSTEM relayed pid="<<child<<'\n';
  WaitForSingleObject(process,INFINITE);
  DWORD code=1;GetExitCodeProcess(process,&code);CloseHandle(process);
  return code;
}
