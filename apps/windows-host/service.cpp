// RDPPlusHelper: an on-demand LocalSystem service. It serves one request from
// an elevated rdpplus-host.exe in this directory, starts that host again as
// SYSTEM in the caller's session, hands the caller a wait handle, and stops.
#include <windows.h>
#include <sddl.h>
#include <filesystem>
#include <string>
#include "managed_launch.hpp"
#include "system_relay.hpp"

static SERVICE_STATUS_HANDLE status_handle;
static HANDLE stop_event;

static void report(DWORD state,DWORD exitCode=NO_ERROR){
  SERVICE_STATUS status{SERVICE_WIN32_OWN_PROCESS,state,state==SERVICE_RUNNING?DWORD(SERVICE_ACCEPT_STOP):0,exitCode,0,0,state==SERVICE_START_PENDING?3000u:0u};
  SetServiceStatus(status_handle,&status);
}
static DWORD WINAPI control(DWORD code,DWORD,void*,void*){
  if(code==SERVICE_CONTROL_STOP){SetEvent(stop_event);return NO_ERROR;}
  return code==SERVICE_CONTROL_INTERROGATE?NO_ERROR:ERROR_CALL_NOT_IMPLEMENTED;
}
static std::filesystem::path own_directory(){
  wchar_t buffer[MAX_PATH*2]{};DWORD length=GetModuleFileNameW(nullptr,buffer,MAX_PATH*2);
  return std::filesystem::path(std::wstring(buffer,length)).parent_path();
}
static bool enable_privilege(const wchar_t* name){
  HANDLE token=nullptr;if(!OpenProcessToken(GetCurrentProcess(),TOKEN_ADJUST_PRIVILEGES|TOKEN_QUERY,&token))return false;
  TOKEN_PRIVILEGES privileges{1};privileges.Privileges[0].Attributes=SE_PRIVILEGE_ENABLED;
  bool ok=LookupPrivilegeValueW(nullptr,name,&privileges.Privileges[0].Luid)&&AdjustTokenPrivileges(token,FALSE,&privileges,0,nullptr,nullptr)&&GetLastError()==ERROR_SUCCESS;
  CloseHandle(token);return ok;
}
static bool client_elevated(HANDLE pipe){
  if(!ImpersonateNamedPipeClient(pipe))return false;
  bool elevated=false;HANDLE token=nullptr;
  if(OpenThreadToken(GetCurrentThread(),TOKEN_QUERY,TRUE,&token)){
    TOKEN_ELEVATION elevation{};DWORD bytes=0;
    elevated=GetTokenInformation(token,TokenElevation,&elevation,sizeof(elevation),&bytes)&&elevation.TokenIsElevated;
    CloseHandle(token);
  }
  RevertToSelf();return elevated;
}

// Pipe I/O bounded by a timeout and by a service stop request.
static bool pipe_io(HANDLE pipe,int kind,void* data,DWORD size,DWORD& done,DWORD timeout){
  OVERLAPPED io{};io.hEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);done=0;
  BOOL ok=kind==0?ConnectNamedPipe(pipe,&io):kind==1?ReadFile(pipe,data,size,nullptr,&io):WriteFile(pipe,data,size,nullptr,&io);
  DWORD error=ok?ERROR_SUCCESS:GetLastError();
  if(kind==0&&error==ERROR_PIPE_CONNECTED){CloseHandle(io.hEvent);return true;}
  if(!ok&&error==ERROR_IO_PENDING){
    HANDLE waits[]{io.hEvent,stop_event};
    if(WaitForMultipleObjects(2,waits,FALSE,timeout)!=WAIT_OBJECT_0){CancelIo(pipe);GetOverlappedResult(pipe,&io,&done,TRUE);CloseHandle(io.hEvent);return false;}
    ok=TRUE;
  }
  ok=ok&&GetOverlappedResult(pipe,&io,&done,FALSE);
  CloseHandle(io.hEvent);return ok;
}

static std::string serve(HANDLE pipe){
  wchar_t buffer[2048]{};DWORD read=0;
  if(!pipe_io(pipe,1,buffer,sizeof(buffer)-sizeof(wchar_t),read,5000))return "error read";
  std::wstring parent;std::filesystem::path config;
  if(!parse_relay_request(std::wstring(buffer,read/sizeof(wchar_t)),parent,config))return "error request";
  std::string digits;for(wchar_t c:parent)digits+=char(c);  // ASCII digits, checked by the parser
  auto launch=managed_launch(config,digits);
  if(!launch||!std::filesystem::is_regular_file(config))return "error config";
  if(!client_elevated(pipe))return "error not_elevated";
  ULONG clientPid=0,session=0;
  if(!GetNamedPipeClientProcessId(pipe,&clientPid)||!GetNamedPipeClientSessionId(pipe,&session))return "error client";
  // Only our own host binary, already elevated by the user, may be promoted.
  const auto host=own_directory()/L"rdpplus-host.exe";
  HANDLE client=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|PROCESS_DUP_HANDLE,FALSE,clientPid);
  if(!client)return "error client";
  wchar_t image[MAX_PATH*2]{};DWORD size=MAX_PATH*2;
  if(!QueryFullProcessImageNameW(client,0,image,&size)||_wcsicmp(image,host.c_str())!=0){CloseHandle(client);return "error image";}
  HANDLE self=nullptr,token=nullptr;
  bool ready=OpenProcessToken(GetCurrentProcess(),TOKEN_DUPLICATE,&self)&&
             DuplicateTokenEx(self,TOKEN_ALL_ACCESS,nullptr,SecurityImpersonation,TokenPrimary,&token)&&
             SetTokenInformation(token,TokenSessionId,&session,sizeof(session));
  if(self)CloseHandle(self);
  if(!ready){if(token)CloseHandle(token);CloseHandle(client);return "error token";}
  std::wstring command=L"\""+host.wstring()+L"\" \""+config.wstring()+L"\" --managed-parent "+parent;
  STARTUPINFOW startup{sizeof(startup)};startup.lpDesktop=const_cast<wchar_t*>(L"winsta0\\default");
  PROCESS_INFORMATION process{};
  bool started=CreateProcessAsUserW(token,host.c_str(),command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,host.parent_path().c_str(),&startup,&process);
  DWORD error=GetLastError();CloseHandle(token);
  if(!started){CloseHandle(client);return "error create_"+std::to_string(error);}
  CloseHandle(process.hThread);
  HANDLE remote=nullptr;
  bool handed=DuplicateHandle(GetCurrentProcess(),process.hProcess,client,&remote,SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,0);
  CloseHandle(client);
  if(!handed){TerminateProcess(process.hProcess,1);CloseHandle(process.hProcess);return "error handle";}
  CloseHandle(process.hProcess);
  return "started "+std::to_string(process.dwProcessId)+" "+std::to_string(reinterpret_cast<uintptr_t>(remote));
}

static void WINAPI service_main(DWORD,wchar_t**){
  status_handle=RegisterServiceCtrlHandlerExW(kHelperService,control,nullptr);
  if(!status_handle)return;
  stop_event=CreateEventW(nullptr,TRUE,FALSE,nullptr);
  report(SERVICE_START_PENDING);
  enable_privilege(SE_TCB_NAME);enable_privilege(SE_ASSIGNPRIMARYTOKEN_NAME);enable_privilege(SE_INCREASE_QUOTA_NAME);
  // SYSTEM and elevated administrators only; the label also refuses medium-integrity writers.
  PSECURITY_DESCRIPTOR descriptor=nullptr;
  ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)S:(ML;;NW;;;HI)",SDDL_REVISION_1,&descriptor,nullptr);
  SECURITY_ATTRIBUTES attributes{sizeof(attributes),descriptor,FALSE};
  HANDLE pipe=descriptor?CreateNamedPipeW(kHelperPipe,PIPE_ACCESS_DUPLEX|FILE_FLAG_FIRST_PIPE_INSTANCE|FILE_FLAG_OVERLAPPED,
    PIPE_TYPE_MESSAGE|PIPE_READMODE_MESSAGE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,1,512,4096,0,&attributes):INVALID_HANDLE_VALUE;
  if(descriptor)LocalFree(descriptor);
  if(pipe==INVALID_HANDLE_VALUE){report(SERVICE_STOPPED,GetLastError());return;}
  report(SERVICE_RUNNING);
  // One request per start; an idle helper stops after 30 seconds.
  DWORD done=0;
  if(pipe_io(pipe,0,nullptr,0,done,30000)){
    auto reply=serve(pipe);
    pipe_io(pipe,2,reply.data(),DWORD(reply.size()),done,5000);
    FlushFileBuffers(pipe);DisconnectNamedPipe(pipe);
  }
  CloseHandle(pipe);
  report(SERVICE_STOPPED);
}

// Installer entry points. Demand start: the helper runs only while a host asks.
static int install(){
  SC_HANDLE scm=OpenSCManagerW(nullptr,nullptr,SC_MANAGER_CREATE_SERVICE);if(!scm)return 1;
  const std::wstring binary=L"\""+(own_directory()/L"rdpplus-service.exe").wstring()+L"\"";
  SC_HANDLE service=CreateServiceW(scm,kHelperService,L"RDPPlus 管理员控制助手",SERVICE_ALL_ACCESS,SERVICE_WIN32_OWN_PROCESS,SERVICE_DEMAND_START,
    SERVICE_ERROR_NORMAL,binary.c_str(),nullptr,nullptr,nullptr,nullptr,nullptr);
  if(!service&&GetLastError()==ERROR_SERVICE_EXISTS){
    service=OpenServiceW(scm,kHelperService,SERVICE_CHANGE_CONFIG);
    if(service&&!ChangeServiceConfigW(service,SERVICE_WIN32_OWN_PROCESS,SERVICE_DEMAND_START,SERVICE_ERROR_NORMAL,binary.c_str(),nullptr,nullptr,nullptr,L"LocalSystem",nullptr,L"RDPPlus 管理员控制助手")){CloseServiceHandle(service);service=nullptr;}
  }
  if(service){
    SERVICE_DESCRIPTIONW description{const_cast<wchar_t*>(L"开启“控制管理员窗口”时按需启动，让远程控制可以操作 UAC 提示和锁屏。")};
    ChangeServiceConfig2W(service,SERVICE_CONFIG_DESCRIPTION,&description);
    CloseServiceHandle(service);
  }
  CloseServiceHandle(scm);return service?0:1;
}
static int uninstall(){
  SC_HANDLE scm=OpenSCManagerW(nullptr,nullptr,SC_MANAGER_CONNECT);if(!scm)return 1;
  SC_HANDLE service=OpenServiceW(scm,kHelperService,SERVICE_STOP|SERVICE_QUERY_STATUS|DELETE);
  bool ok=!service&&GetLastError()==ERROR_SERVICE_DOES_NOT_EXIST;
  if(service){
    SERVICE_STATUS status{};ControlService(service,SERVICE_CONTROL_STOP,&status);
    for(int i=0;i<50&&QueryServiceStatus(service,&status)&&status.dwCurrentState!=SERVICE_STOPPED;++i)Sleep(100);
    ok=DeleteService(service)||GetLastError()==ERROR_SERVICE_MARKED_FOR_DELETE;
    CloseServiceHandle(service);
  }
  CloseServiceHandle(scm);return ok?0:1;
}

int wmain(int argc,wchar_t** argv){
  if(argc==2&&std::wstring(argv[1])==L"--install")return install();
  if(argc==2&&std::wstring(argv[1])==L"--uninstall")return uninstall();
  SERVICE_TABLE_ENTRYW table[]{{const_cast<wchar_t*>(kHelperService),service_main},{nullptr,nullptr}};
  return StartServiceCtrlDispatcherW(table)?0:1;
}
