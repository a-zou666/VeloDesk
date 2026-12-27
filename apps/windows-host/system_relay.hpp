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
#include <utility>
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
namespace helper_io {
// Cancellation is asynchronous. On timeout the callback owns the event,
// buffer and OVERLAPPED until the kernel has finished with all three.
struct Operation {
  OVERLAPPED io{};
  std::string buffer;
  PTP_WAIT drain=nullptr;
  explicit Operation(std::string bytes):buffer(std::move(bytes)){
    io.hEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if(io.hEvent)drain=CreateThreadpoolWait(release,this,nullptr);
  }
  ~Operation(){
    if(drain)CloseThreadpoolWait(drain);
    if(io.hEvent)CloseHandle(io.hEvent);
  }
  static void CALLBACK release(PTP_CALLBACK_INSTANCE,void* context,PTP_WAIT,TP_WAIT_RESULT){
    delete static_cast<Operation*>(context);
  }
};
inline DWORD remaining(ULONGLONG deadline){
  const auto now=GetTickCount64();
  return deadline>now?DWORD(deadline-now):0;
}
inline bool transfer(HANDLE pipe,bool write,std::string& bytes,ULONGLONG deadline){
  auto op=std::make_unique<Operation>(std::move(bytes));
  if(!op->drain || !remaining(deadline))return false;
  auto data=op->buffer.data();
  const DWORD size=DWORD(op->buffer.size());
  DWORD done=0;
  const BOOL completed=write?WriteFile(pipe,data,size,&done,&op->io):ReadFile(pipe,data,size,&done,&op->io);
  if(!completed){
    if(GetLastError()!=ERROR_IO_PENDING)return false;
    if(WaitForSingleObject(op->io.hEvent,remaining(deadline))!=WAIT_OBJECT_0){
      auto pending=op.release();
      CancelIoEx(pipe,&pending->io);
      SetThreadpoolWait(pending->drain,pending->io.hEvent,nullptr);
      return false;
    }
    if(!GetOverlappedResult(pipe,&op->io,&done,FALSE))return false;
  }
  if(write)return done==size;
  op->buffer.resize(done);
  bytes=std::move(op->buffer);
  return done!=0;
}
} // namespace helper_io

inline std::string helper_exchange(std::string request) {
  const auto deadline=GetTickCount64()+8000;
  const DWORD expected=helper_service_pid();
  if(!expected)return {};
  HANDLE pipe=INVALID_HANDLE_VALUE;
  for(;;) {
    pipe=CreateFileW(kHelperPipe,kHelperClientAccess,0,nullptr,OPEN_EXISTING,
                     FILE_FLAG_OVERLAPPED|SECURITY_SQOS_PRESENT|SECURITY_IDENTIFICATION,nullptr);
    if(pipe!=INVALID_HANDLE_VALUE)break;
    const DWORD error=GetLastError();
    if(error==ERROR_ACCESS_DENIED)return R"({"error":"denied"})";
    if(error!=ERROR_PIPE_BUSY)return {};
    const auto timeout=helper_io::remaining(deadline);
    if(!timeout || !WaitNamedPipeW(kHelperPipe,timeout))return R"({"error":"busy"})";
  }
  std::unique_ptr<void,decltype(&CloseHandle)> connection(pipe,CloseHandle);
  ULONG owner=0;
  // WaitNamedPipe can span an SCM restart. Check the connected instance
  // against the current service before writing the capability.
  if(!GetNamedPipeServerProcessId(pipe,&owner) || owner!=expected || helper_service_pid()!=owner)
    return R"({"error":"denied"})";
  std::string reply(16384,'\0');
  if(!helper_io::transfer(pipe,true,request,deadline) || !helper_io::transfer(pipe,false,reply,deadline))
    return R"({"error":"indeterminate"})";
  return reply;
}

inline bool reattach_console(){
  const auto reply=helper_exchange(R"({"action":"reattach-console"})");
  if(reply==R"({"ok":true})")return true;
  std::cerr<<"SESSION_CONSOLE_REATTACH "<<(reply.empty()?"helper_unavailable":reply)<<'\n';
  return false;
}

inline constexpr bool relay_must_stop(std::string_view reply){
  return reply==R"({"error":"busy"})" || reply==R"({"error":"recovery_required"})" ||
         reply==R"({"error":"denied"})" || reply==R"({"error":"indeterminate"})";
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
    reason=reply.empty()?"helper_unavailable":reply;
    if(relay_must_stop(reply))return 1;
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
