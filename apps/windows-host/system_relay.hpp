#pragma once
#include <windows.h>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include "managed_launch.hpp"

inline constexpr wchar_t kHelperService[]=L"RDPPlusHelper";
inline constexpr wchar_t kHelperPipe[]=L"\\\\.\\pipe\\RDPPlus-Helper";
// GENERIC_WRITE also grants FILE_CREATE_PIPE_INSTANCE on a named pipe.
inline constexpr DWORD kHelperClientAccess=FILE_GENERIC_READ|FILE_WRITE_DATA;
static_assert((kHelperClientAccess&FILE_CREATE_PIPE_INSTANCE)==0);

// C8: one UTF-8 JSON message per local connection, one JSON reply, then close.
// Verify GetNamedPipeServerProcessId against SCM before sending credentials.
// Installed RDPPlus.exe / rdpplus-signal.exe: {"action":"status"|"enable"|"disable"|"revoke"}.
// First enable (elevated) also supplies device, revision, hostCredential, deviceBoxKey,
// server and pin. ownerSid defaults to the caller. No paths or PIDs on this wire.
// Use SECURITY_IDENTIFICATION and GENERIC_READ | FILE_WRITE_DATA, send at most
// 16384 bytes in one WriteFile. Successful management replies contain ok=true,
// enabled, enrolled, agentRunning, hostRunning and the desktop host status fields.
// The SYSTEM agent reads Host/enrollment.dat (DPAPI user scope per secret, standard
// base64), publishes session/host.conf and watches session/agent.stop. Revocation
// is signalled by session/revoked or exit code 42. The service owns session/stop.

// Legacy CLI serialization for compatibility tests. Never sent to or parsed by
// the service. In particular, passing a parsed command cannot authorize a launch.
inline std::wstring relay_request(unsigned long parent,const std::filesystem::path& config){
  return std::to_wstring(parent)+L"\n"+config.wstring();
}
inline bool parse_relay_request(const std::wstring& request,std::wstring& parent,std::filesystem::path& config){
  auto split=request.find(L'\n');
  if(split==std::wstring::npos)return false;
  parent=request.substr(0,split);
  if(parent.find_first_not_of(L"0123456789")!=std::wstring::npos)return false;
  config=request.substr(split+1);
  std::string digits;
  for(wchar_t digit:parent)digits.push_back(static_cast<char>(digit));
  return managed_launch(config,digits).has_value();
}

inline bool local_endpoint(std::string_view address,unsigned& port) {
  constexpr std::string_view prefix="http://127.0.0.1:";
  if(!address.starts_with(prefix))return false;
  address.remove_prefix(prefix.size());
  const char* end=address.data()+address.size();
  auto result=std::from_chars(address.data(),end,port);
  return result.ec==std::errc{} && result.ptr==end && port>0 && port<=65535;
}

inline DWORD helper_service_pid(){
  SC_HANDLE scm=OpenSCManagerW(nullptr,nullptr,SC_MANAGER_CONNECT);
  if(!scm)return 0;
  SC_HANDLE service=OpenServiceW(scm,kHelperService,SERVICE_QUERY_STATUS);
  CloseServiceHandle(scm);
  if(!service)return 0;
  SERVICE_STATUS_PROCESS status{};
  DWORD bytes=0;
  bool ready=QueryServiceStatusEx(service,SC_STATUS_PROCESS_INFO,reinterpret_cast<BYTE*>(&status),
                                 sizeof(status),&bytes) && status.dwCurrentState==SERVICE_RUNNING;
  CloseServiceHandle(service);
  return ready?status.dwProcessId:0;
}
inline std::string helper_exchange(const std::string& request) {
  const DWORD expected=helper_service_pid();
  if(!expected)return {};
  HANDLE pipe=INVALID_HANDLE_VALUE;
  for(int i=0;i<3;++i) {
    pipe=CreateFileW(kHelperPipe,kHelperClientAccess,0,nullptr,OPEN_EXISTING,
                     SECURITY_SQOS_PRESENT|SECURITY_IDENTIFICATION,nullptr);
    if(pipe!=INVALID_HANDLE_VALUE)break;
    if(GetLastError()!=ERROR_PIPE_BUSY || !WaitNamedPipeW(kHelperPipe,1500))return {};
  }
  if(pipe==INVALID_HANDLE_VALUE)return {};
  std::unique_ptr<void,decltype(&CloseHandle)> connection(pipe,CloseHandle);
  ULONG owner=0;
  char reply[1024];
  DWORD written=0,read=0;
  // WaitNamedPipe can span an SCM restart. Check the connected instance
  // against the current service before writing the capability.
  bool sent=GetNamedPipeServerProcessId(pipe,&owner) && owner==expected && helper_service_pid()==owner &&
    WriteFile(pipe,request.data(),DWORD(request.size()),&written,nullptr) && written==request.size();
  bool exchanged=sent && ReadFile(pipe,reply,sizeof(reply),&read,nullptr) && read;
  // If the server accepted a request and the reply was lost, never start a
  // second host locally. Exiting the wrapper also releases the server's host.
  if(!exchanged)return sent?"{\"error\":\"indeterminate\"}":"";
  return std::string(reply,read);
}

// Attended sharing still requires UAC and the installed host. The wrapper
// alone touches the user's session directory and watches the desktop parent.
// Only a validated loopback capability crosses into the SYSTEM supervisor.
inline std::optional<DWORD> relay_to_system(unsigned long parent,const std::filesystem::path& config,std::string& reason){
  std::ifstream file(config);
  std::string address,token,mode;
  unsigned port=0;
  if(!std::getline(file,address)||!std::getline(file,token)||!std::getline(file,mode)||
     mode!="public" || !local_endpoint(address,port) || !local_secret(token)){
    reason="invalid_config";return {};
  }
  std::unique_ptr<void,decltype(&CloseHandle)> launcher(OpenProcess(SYNCHRONIZE,FALSE,parent),CloseHandle);
  if(!launcher){reason="parent_exited";return 1;}
  auto reply=helper_exchange("{\"action\":\"attend\",\"port\":"+std::to_string(port)+",\"token\":\""+token+"\"}");
  if(reply!="{\"ok\":true}") {
    std::cout<<"HOST_SYSTEM attend_reply="<<(reply.empty()?"empty":reply)<<'\n';
    // Only refuse fallback if the request was sent and its outcome is unknown.
    if(reply=="{\"error\":\"indeterminate\"}")return 1;
    reason=reply.empty()?"helper_unavailable":reply;
    return {};
  }
  const auto dir=config.parent_path();
  DWORD code=1;
  std::string last;
  for(;;) {
    if(WaitForSingleObject(launcher.get(),250)!=WAIT_TIMEOUT ||
       GetFileAttributesW((dir/L"stop").c_str())!=INVALID_FILE_ATTRIBUTES || GetLastError()!=ERROR_FILE_NOT_FOUND){
      if(helper_exchange("{\"action\":\"attended-stop\"}")=="{\"ok\":true}")code=0;
      break;
    }
    reply=helper_exchange("{\"action\":\"attended-status\"}");
    if(reply=="\"starting\"")continue;
    if(reply!="\"waiting\"" && reply!="\"connecting\"" && reply!="\"connected\"" && reply!="\"stopped\"")break;
    if(last!=reply){
      try{
        managed_io::write_status(dir/L"host-status.txt",reply.substr(1,reply.size()-2));
      }catch(const std::system_error& e){
        std::cerr<<"Host status rejected: "<<e.what()<<'\n';
        helper_exchange("{\"action\":\"attended-stop\"}");
        break;
      }
      last=reply;
    }
    if(reply=="\"stopped\""){code=0;break;}
  }
  return code;
}
