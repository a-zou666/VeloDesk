// RDPPlusHelper. The service thread serializes SCM notifications, pipe
// requests and child transitions. No interactive UI ever runs as SYSTEM.
#include "service_lifecycle.hpp"
#include <tlhelp32.h>
#include <shellapi.h>
#include <array>
#include <winioctl.h>
#include <windows.web.http.h>
#include <windows.web.http.filters.h>
#include <windows.web.http.headers.h>
#include <windows.security.cryptography.certificates.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#pragma comment(lib,"windowsapp.lib")

namespace supervisor {
static SERVICE_STATUS_HANDLE status_handle;
static Handle stop_event,session_event;
static ConsoleChanges session_changes;

static void report(DWORD state,DWORD error=NO_ERROR){
  SERVICE_STATUS status{};
  status.dwServiceType=SERVICE_WIN32_OWN_PROCESS;
  status.dwCurrentState=state;
  status.dwWin32ExitCode=error;
  if(state==SERVICE_RUNNING)
    status.dwControlsAccepted=SERVICE_ACCEPT_STOP|SERVICE_ACCEPT_SHUTDOWN|SERVICE_ACCEPT_SESSIONCHANGE;
  if(state==SERVICE_START_PENDING || state==SERVICE_STOP_PENDING){
    status.dwCheckPoint=1;
    status.dwWaitHint=15000;
  }
  if(!SetServiceStatus(status_handle,&status))log_error("SetServiceStatus failed: "+std::to_string(GetLastError()));
}
static DWORD WINAPI control(DWORD code,DWORD eventType,void* data,void*){
  switch(code){
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
      return SetEvent(stop_event.h)?NO_ERROR:GetLastError();
    case SERVICE_CONTROL_SESSIONCHANGE:{
      const auto change=session_change(eventType);
      if(change==Change::ignore)return NO_ERROR;
      const auto* info=static_cast<const WTSSESSION_NOTIFICATION*>(data);
      const DWORD session=info && info->cbSize>=sizeof(*info)?info->dwSessionId:0;
      session_changes.notify(session,GetTickCount64(),change);
      return SetEvent(session_event.h)?NO_ERROR:GetLastError();
    }
    case SERVICE_CONTROL_INTERROGATE:return NO_ERROR;
    default:return ERROR_CALL_NOT_IMPLEMENTED;
  }
}

// Hold the connecting process through the read, authorization and dispatch.
// A failed PID query or inaccessible process never falls back to SID-only IPC.
static Handle pin_client(HANDLE pipe){
  ULONG pid=0;
  if(!GetNamedPipeClientProcessId(pipe,&pid) || !pid)return {};
  return Handle(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,pid));
}

static CallerImage trusted_client_image(HANDLE process,const Path& dir){
  const Path image=image_path(process);
  const bool wrapper=same_path(image,dir/L"rdpplus-host.exe");
  if(!wrapper && !same_path(image,dir/L"RDPPlus.exe") && !same_path(image,dir/L"rdpplus-signal.exe"))
    fail("unrecognized helper client",ERROR_ACCESS_DENIED);
  // Recheck the install and file ACLs at use time. Match the native image
  // name too, independent of the caller's DOS drive mappings.
  auto directory=verify_path(dir,true,false);
  auto file=verify_path(image,false,false);
  wstring native(32768,0);
  DWORD size=GetFinalPathNameByHandleW(file.h,native.data(),DWORD(native.size()),VOLUME_NAME_NT);
  if(!size)fail("resolve installed image");
  if(size>=native.size())fail("installed image path too long",ERROR_INSUFFICIENT_BUFFER);
  native.resize(size);
  if(!same_path(image_path(process,PROCESS_NAME_NATIVE),native))
    fail("helper client image mismatch",ERROR_ACCESS_DENIED);
  return wrapper?CallerImage::wrapper:CallerImage::management;
}

static bool elevated(HANDLE token){
  TOKEN_ELEVATION elevation{};
  DWORD size=0;
  check(GetTokenInformation(token,TokenElevation,&elevation,sizeof(elevation),&size),"pipe token elevation");
  return elevation.TokenIsElevated!=0;
}

static Caller authenticate(HANDLE pipe,Handle process,const Path& dir){
  Caller caller;
  require(bool(process));
  caller.process=std::move(process);
  check(GetNamedPipeClientProcessId(pipe,&caller.pid),"pipe client PID");
  require(caller.pid && GetProcessId(caller.process.h)==caller.pid);
  check(GetNamedPipeClientSessionId(pipe,&caller.session),"pipe client session");
  // ReadFile precedes impersonation. Always revert before touching machine
  // state or launching a process, including on OpenThreadToken failure.
  Handle token;
  check(ImpersonateNamedPipeClient(pipe),"identify pipe client");
  BOOL opened=OpenThreadToken(GetCurrentThread(),TOKEN_QUERY,TRUE,&token.h);
  DWORD error=GetLastError();
  if(!RevertToSelf())std::terminate();
  if(!opened)fail("pipe token",error);
  caller.sid=user_sid(token.h);
  BYTE admins[SECURITY_MAX_SID_SIZE];
  DWORD size=sizeof(admins);
  check(CreateWellKnownSid(WinBuiltinAdministratorsSid,nullptr,admins,&size),"administrators SID");
  BOOL member=FALSE;
  check(CheckTokenMembership(token.h,admins,&member),"check administrator");
  Handle primary;
  check(OpenProcessToken(caller.process.h,TOKEN_QUERY,&primary.h),"pipe process token");
  require(user_sid(primary.h)==caller.sid && token_session(token.h)==caller.session &&
          token_session(primary.h)==caller.session);
  caller.admin=caller.sid=="S-1-5-18" || (member && elevated(token.h) && elevated(primary.h));
  caller.image=trusted_client_image(caller.process.h,dir);
  require(WaitForSingleObject(caller.process.h,0)==WAIT_TIMEOUT);
  return caller;
}

static Local management_security(const string& owner){
  wstring dacl=L"D:P(A;;GA;;;SY)(A;;GA;;;BA)";
  static_assert(kHelperClientAccess==0x12008b);
  if(!owner.empty()){
    canonical_sid(owner);
    dacl+=L"(A;;0x12008b;;;"+wstring(owner.begin(),owner.end())+L")";
  }else{
    // Before enrollment, allow interactive users (including local RDP logons) to
    // connect with client-only rights (no FILE_CREATE_PIPE_INSTANCE). Image
    // path, exact session, and owner-SID checks run on every request.
    dacl+=L"(A;;0x12008b;;;IU)";
  }
  return descriptor(dacl+L"S:(ML;;NW;;;ME)");
}

class ManagementPipe {
  Supervisor& service;
  Handle pipe,event;
  string owner;
  ULONGLONG nextTick=0;
  enum class Io { connect,read,write };

  // The single instance stays open between requests. This prevents another
  // server from taking its name during a change of enrollment or client.
  void refresh_acl(){
    const string next=service.state.record?service.state.record->ownerSid:"";
    if(next==owner)return;
    auto sd=management_security(next);
    BOOL present=FALSE,defaulted=FALSE;
    PACL acl=nullptr;
    check(GetSecurityDescriptorDacl(sd.get(),&present,&acl,&defaulted),"read pipe ACL");
    if(!present || !acl)fail("empty pipe ACL",ERROR_INVALID_ACL);
    DWORD error=SetSecurityInfo(pipe.h,SE_KERNEL_OBJECT,DACL_SECURITY_INFORMATION|PROTECTED_DACL_SECURITY_INFORMATION,
                                nullptr,nullptr,acl,nullptr);
    if(error!=ERROR_SUCCESS)fail("update pipe ACL",error);
    owner=next;
  }
  void poll(){
    service.tick();
    refresh_acl();
    nextTick=GetTickCount64()+500;
  }
  bool io(Io op,void* data,DWORD length,DWORD& done,DWORD timeout){
    OVERLAPPED pending{};
    pending.hEvent=event.h;
    check(ResetEvent(event.h),"reset pipe event");
    done=0;
    BOOL immediate=op==Io::connect?ConnectNamedPipe(pipe.h,&pending):
      op==Io::read?ReadFile(pipe.h,data,length,&done,&pending):WriteFile(pipe.h,data,length,&done,&pending);
    if(immediate)return true;
    DWORD error=GetLastError();
    if(op==Io::connect && error==ERROR_PIPE_CONNECTED)return true;
    if(error!=ERROR_IO_PENDING){
      if(op==Io::connect && error!=ERROR_NO_DATA && error!=ERROR_BROKEN_PIPE)fail("accept management pipe",error);
      return false;
    }
    // Drain cancellation before freeing the OVERLAPPED, including on a
    // supervisor exception. A client that never reads cannot block SCM stop.
    struct Drain {
      HANDLE pipe;
      OVERLAPPED* pending;
      ~Drain(){
        if(!pending)return;
        CancelIoEx(pipe,pending);
        DWORD bytes=0;
        GetOverlappedResult(pipe,pending,&bytes,TRUE);
      }
    } drain{pipe.h,&pending};
    const auto deadline=GetTickCount64()+timeout;
    HANDLE events[]={stop_event.h,session_event.h,event.h};
    for(;;){
      auto now=GetTickCount64();
      if(now>=deadline)return false;
      if(now>=nextTick){poll();continue;}
      DWORD wait=WaitForMultipleObjects(3,events,FALSE,DWORD(std::min(deadline,nextTick)-now));
      if(wait==WAIT_OBJECT_0)return false;
      if(wait==WAIT_OBJECT_0+1 || wait==WAIT_TIMEOUT){poll();continue;}
      if(wait!=WAIT_OBJECT_0+2)fail("wait for supervisor event");
      drain.pending=nullptr;
      return GetOverlappedResult(pipe.h,&pending,&done,FALSE)!=FALSE;
    }
  }
  string dispatch(Handle process,const string& body){
    Caller caller;
    try{
      caller=authenticate(pipe.h,std::move(process),service.dir);
    }catch(const std::exception&){
      return "{\"error\":\"denied\"}";
    }
    try{
      return service.manage(caller,rpv_json::parse(body));
    }catch(const std::system_error&){
      // Storage or process failures must shut down the affected children.
      throw;
    }catch(const std::invalid_argument&){
      return "{\"error\":\"invalid_request\"}";
    }catch(const std::runtime_error&){
      return "{\"error\":\"invalid_json\"}";
    }
  }
 public:
  explicit ManagementPipe(Supervisor& instance):service(instance){
    if(service.state.record)owner=service.state.record->ownerSid;
    auto sd=management_security(owner);
    SECURITY_ATTRIBUTES attributes{sizeof(attributes),sd.get(),FALSE};
    pipe=Handle(CreateNamedPipeW(kHelperPipe,PIPE_ACCESS_DUPLEX|FILE_FLAG_FIRST_PIPE_INSTANCE|FILE_FLAG_OVERLAPPED|WRITE_DAC,
       PIPE_TYPE_MESSAGE|PIPE_READMODE_MESSAGE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,1,4096,max_message,0,&attributes));
    if(!pipe)fail("create management pipe");
    event=Handle(CreateEventW(nullptr,TRUE,FALSE,nullptr));
    if(!event)fail("create management pipe event");
  }
  void run(){
    while(WaitForSingleObject(stop_event.h,0)==WAIT_TIMEOUT){
      if(GetTickCount64()>=nextTick || WaitForSingleObject(session_event.h,0)==WAIT_OBJECT_0)poll();
      DWORD done=0;
      if(io(Io::connect,nullptr,0,done,INFINITE)){
        auto process=pin_client(pipe.h);
        string body(max_message,0);
        if(io(Io::read,body.data(),DWORD(body.size()),done,2000) && done){
          body.resize(done);
          auto reply=dispatch(std::move(process),body);
          SecureZeroMemory(body.data(),body.size());
          refresh_acl();
          if(io(Io::write,reply.data(),DWORD(reply.size()),done,2000)){
            // DisconnectNamedPipe discards unread output. Wait for the peer
            // to close instead of using an unbounded FlushFileBuffers.
            char byte;
            io(Io::read,&byte,1,done,1500);
          }
        }
      }
      if(!DisconnectNamedPipe(pipe.h) && GetLastError()!=ERROR_PIPE_NOT_CONNECTED)fail("disconnect pipe");
    }
  }
};

static void WINAPI service_main(DWORD,wchar_t**){
  stop_event=Handle(CreateEventW(nullptr,TRUE,FALSE,nullptr));
  session_event=Handle(CreateEventW(nullptr,FALSE,FALSE,nullptr));
  status_handle=RegisterServiceCtrlHandlerExW(kHelperService,control,nullptr);
  if(!status_handle)return;
  report(SERVICE_START_PENDING);
  DWORD result=NO_ERROR;
  try{
    if(!stop_event || !session_event)fail("create supervisor events",ERROR_NOT_ENOUGH_MEMORY);
    Handle self;
    check(OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&self.h),"service token");
    if(user_sid(self.h)!="S-1-5-18")fail("LocalSystem required",ERROR_ACCESS_DENIED);
    enable_privilege(SE_TCB_NAME);
    enable_privilege(SE_ASSIGNPRIMARYTOKEN_NAME);
    enable_privilege(SE_INCREASE_QUOTA_NAME);
    Supervisor service(session_changes);
    ManagementPipe management(service);
    report(SERVICE_RUNNING);
    management.run();
    report(SERVICE_STOP_PENDING);
    service.stop_all();
  }catch(const std::system_error& e){
    log_error(e.what());
    result=DWORD(e.code().value());
  }catch(const std::exception& e){
    log_error(e.what());
    result=ERROR_INVALID_DATA;
  }
  report(SERVICE_STOPPED,result);
}

struct ServiceHandle {
  SC_HANDLE h;
  explicit ServiceHandle(SC_HANDLE handle):h(handle){}
  ~ServiceHandle(){if(h)CloseServiceHandle(h);}
  ServiceHandle(const ServiceHandle&)=delete;
};

// RDPPlus.exe owns the message loop and may respawn its desktop bridge.
// Closing its main window just hides it. Ask the GUI thread to quit first.
// Keep handles pinned through the grace interval so PID reuse cannot turn
// the last-resort termination into a kill of a different process.
static bool desktop_bridge(HANDLE process){
  // ProcessCommandLineInformation, available since Windows 8.1. Never
  // terminate another mode of the same executable (agent, public server).
  constexpr auto commandLine=static_cast<PROCESSINFOCLASS>(60);
  std::vector<BYTE> data(65536+sizeof(UNICODE_STRING));
  ULONG used=0;
  auto result=NtQueryInformationProcess(process,commandLine,data.data(),ULONG(data.size()),&used);
  if(result<0){
    if(WaitForSingleObject(process,0)==WAIT_OBJECT_0)return false;
    fail("query desktop bridge command",RtlNtStatusToDosError(result));
  }
  auto command=reinterpret_cast<const UNICODE_STRING*>(data.data());
  const wstring text(command->Buffer,command->Length/sizeof(wchar_t));
  int argc=0;
  auto argv=CommandLineToArgvW(text.c_str(),&argc);
  if(!argv)fail("parse desktop bridge command");
  Local cleanup(argv,LocalFree);
  return argc>1 && (wstring(argv[1])==L"--desktop" || wstring(argv[1])==L"-desktop");
}
static void desktop_processes(const Path& dir,bool signalOnly){
  if(!dir.is_absolute())fail("invalid desktop directory",ERROR_INVALID_PARAMETER);
  if(!present(dir))return; // The per-user legacy installation is optional.
  Handle self;
  check(OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&self.h),"installer identity");
  const auto owner=user_sid(self.h);
  const bool machine=same_path(dir,known_folder(FOLDERID_ProgramFiles)/L"RDPPlus");
  Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0));
  if(!snapshot)fail("snapshot desktop processes");
  PROCESSENTRY32W entry{sizeof(entry)};
  std::vector<Handle> children;
  check(Process32FirstW(snapshot.h,&entry),"list desktop processes");
  do{
    const bool tray=_wcsicmp(entry.szExeFile,L"RDPPlus.exe")==0;
    const bool bridge=_wcsicmp(entry.szExeFile,L"rdpplus-signal.exe")==0;
    const bool host=_wcsicmp(entry.szExeFile,L"rdpplus-host.exe")==0;
    if(!tray && (signalOnly || (!bridge && !host)))continue;
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,entry.th32ProcessID));
    if(!process){
      if(GetLastError()==ERROR_INVALID_PARAMETER)continue;
      fail("open desktop process");
    }
    if(WaitForSingleObject(process.h,0)==WAIT_OBJECT_0 ||
       !same_path(image_path(process.h),dir/entry.szExeFile))continue;
    // Match the install and the user across sessions. Never take over a
    // service child, another user's desktop, or a non-desktop signal process.
    Handle identity;
    if(!OpenProcessToken(process.h,TOKEN_QUERY,&identity.h)){
      const DWORD error=GetLastError();
      if(WaitForSingleObject(process.h,0)==WAIT_OBJECT_0)continue;
      fail("query desktop identity",error);
    }
    if(!valid_console_id(token_session(identity.h)) || user_sid(identity.h)!=owner)continue;
    if(machine)trusted_client_image(process.h,dir);
    if(bridge && !desktop_bridge(process.h))continue;
    children.push_back(std::move(process));
  }while(Process32NextW(snapshot.h,&entry));
  if(GetLastError()!=ERROR_NO_MORE_FILES)fail("enumerate desktop processes");
  if(children.empty())return;
  if(signalOnly){
    Handle threads(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0));
    THREADENTRY32 thread{sizeof(thread)};
    if(!threads || !Thread32First(threads.h,&thread))fail("list tray threads");
    do{
      for(const auto& owner:children){
        if(thread.th32OwnerProcessID!=GetProcessId(owner.h) || WaitForSingleObject(owner.h,0)!=WAIT_TIMEOUT)continue;
        // Non-GUI threads have no message queue. Hidden tray-only windows
        // still have a queue even when there is no visible workbench.
        GUITHREADINFO gui{sizeof(gui)};
        if(GetGUIThreadInfo(thread.th32ThreadID,&gui) && !PostThreadMessageW(thread.th32ThreadID,WM_QUIT,0,0))
          log_error("Tray quit notification failed: "+std::to_string(GetLastError()));
      }
    }while(Thread32Next(threads.h,&thread));
    if(GetLastError()!=ERROR_NO_MORE_FILES)fail("enumerate tray threads");
  }
  const auto deadline=GetTickCount64()+(signalOnly?2000:6000);
  for(const auto& child:children){
    const auto now=GetTickCount64();
    if(WaitForSingleObject(child.h,now>=deadline?0:DWORD(deadline-now))==WAIT_FAILED)fail("wait for desktop");
  }
  if(signalOnly)return;
  // Keep the validated handle pinned until the last-resort kill. Request
  // termination rights only for a surviving, validated desktop process.
  for(const auto& child:children){
    if(WaitForSingleObject(child.h,0)==WAIT_OBJECT_0)continue;
    const auto pid=GetProcessId(child.h);
    Handle target(OpenProcess(PROCESS_TERMINATE,FALSE,pid));
    const DWORD error=GetLastError();
    if(WaitForSingleObject(child.h,0)==WAIT_OBJECT_0)continue;
    if(!target)fail("open stuck desktop",error);
    log_error("Desktop shutdown timed out, terminating PID "+std::to_string(pid));
    if(!TerminateProcess(target.h,ERROR_PROCESS_ABORTED) && WaitForSingleObject(child.h,0)!=WAIT_OBJECT_0)
      fail("terminate stuck desktop");
    if(WaitForSingleObject(child.h,2000)!=WAIT_OBJECT_0)fail("desktop did not exit",ERROR_TIMEOUT);
  }
}
static void wait_service(SC_HANDLE service,DWORD desired){
  const auto deadline=GetTickCount64()+30000;
  SERVICE_STATUS status{};
  do{
    check(QueryServiceStatus(service,&status),"query helper");
    if(status.dwCurrentState==desired)return;
    if(desired==SERVICE_RUNNING && status.dwCurrentState==SERVICE_STOPPED)
      fail("helper stopped during startup",status.dwWin32ExitCode?status.dwWin32ExitCode:ERROR_SERVICE_NOT_ACTIVE);
    Sleep(150);
  }while(GetTickCount64()<deadline);
  fail("helper transition timed out",ERROR_TIMEOUT);
}
static void set_start(SC_HANDLE service,DWORD start){
  check(ChangeServiceConfigW(service,SERVICE_NO_CHANGE,start,SERVICE_NO_CHANGE,nullptr,nullptr,nullptr,
        nullptr,nullptr,nullptr,nullptr),"set helper startup");
}
static DWORD startup_type(SC_HANDLE service){
  alignas(QUERY_SERVICE_CONFIGW) BYTE data[8192];
  auto cfg=reinterpret_cast<QUERY_SERVICE_CONFIGW*>(data);
  DWORD bytes=0;
  check(QueryServiceConfigW(service,cfg,sizeof(data),&bytes),"query helper startup");
  return cfg->dwStartType;
}
static void stop_service(SC_HANDLE service){
  // A previously queued SCM restart survives changes to failure actions.
  // Keep startup disabled until all files and the recovery policy are ready.
  set_start(service,SERVICE_DISABLED);
  SERVICE_STATUS status{};
  check(QueryServiceStatus(service,&status),"query helper");
  if(status.dwCurrentState==SERVICE_START_PENDING){
    const auto deadline=GetTickCount64()+15000;
    do{
      Sleep(100);
      check(QueryServiceStatus(service,&status),"wait for starting helper");
    }while(status.dwCurrentState==SERVICE_START_PENDING && GetTickCount64()<deadline);
  }
  if(status.dwCurrentState==SERVICE_STOPPED)return;
  if(status.dwCurrentState!=SERVICE_STOP_PENDING && !ControlService(service,SERVICE_CONTROL_STOP,&status)){
    const auto error=GetLastError();
    if(error!=ERROR_SERVICE_NOT_ACTIVE)fail("stop helper",error);
  }
  wait_service(service,SERVICE_STOPPED);
}
static void start_service(SC_HANDLE service){
  if(!StartServiceW(service,0,nullptr) && GetLastError()!=ERROR_SERVICE_ALREADY_RUNNING)fail("start helper");
  wait_service(service,SERVICE_RUNNING);
}
// Setup runs --stop and --install/--rollback in separate processes. Preserve
// both SCM properties before temporarily disabling startup for file replacement.
struct ServiceSnapshot {
  DWORD startup;
  bool running;
  static ServiceSnapshot capture(SC_HANDLE service){
    SERVICE_STATUS status{};
    check(QueryServiceStatus(service,&status),"query helper before upgrade");
    return {startup_type(service),status.dwCurrentState==SERVICE_RUNNING ||
                                  status.dwCurrentState==SERVICE_START_PENDING};
  }
  void save() const{
    State state;
    state.prepare();
    atomic_write(state.upgrade,std::to_string(startup)+(running?"1":"0"));
  }
  static ServiceSnapshot previous(SC_HANDLE service,DWORD startup){
    State state;
    if(!present(state.upgrade)){
      // Direct installs (without Setup's --stop) still have live SCM state.
      auto current=capture(service);
      if(startup)current.startup=startup;
      return current;
    }
    state.prepare();
    const auto data=read_state(state.upgrade);
    require(data.size()==2 && string("234").find(data[0])!=string::npos && (data[1]=='0' || data[1]=='1'));
    const DWORD saved=data[0]-'0';
    require(!startup || startup==saved);
    return {saved,data[1]=='1'};
  }
  void restore(SC_HANDLE service) const{
    if(!running){
      stop_service(service);
      set_start(service,startup);
      return;
    }
    // A running service can have had startup disabled after it started.
    set_start(service,startup==SERVICE_DISABLED?SERVICE_DEMAND_START:startup);
    try{
      start_service(service);
    }catch(...){
      if(startup==SERVICE_DISABLED)set_start(service,startup);
      throw;
    }
    if(startup==SERVICE_DISABLED)set_start(service,startup);
  }
};
static void rollback_install(DWORD previous){
  ServiceHandle scm(OpenSCManagerW(nullptr,nullptr,SC_MANAGER_CONNECT));
  if(!scm.h)fail("open rollback SCM");
  ServiceHandle service(OpenServiceW(scm.h,kHelperService,SERVICE_ALL_ACCESS));
  if(!service.h){
    if(!previous && (GetLastError()==ERROR_SERVICE_DOES_NOT_EXIST || GetLastError()==ERROR_SERVICE_MARKED_FOR_DELETE))return;
    fail("open helper for rollback");
  }
  if(!previous){
    stop_service(service.h);
    check(DeleteService(service.h),"roll back new helper");
    return;
  }
  ServiceSnapshot::previous(service.h,previous).restore(service.h);
  State{}.clear_upgrade();
}
static void install(DWORD previous=0){
  const auto binary=L"\""+(installed_directory()/L"rdpplus-service.exe").wstring()+L"\"";
  ServiceHandle scm(OpenSCManagerW(nullptr,nullptr,SC_MANAGER_CONNECT|SC_MANAGER_CREATE_SERVICE));
  if(!scm.h)fail("open SCM");
  constexpr auto title=L"VeloDesk 无人值守服务";
  ServiceSnapshot desired{SERVICE_AUTO_START,true};
  ServiceHandle service(CreateServiceW(scm.h,kHelperService,title,SERVICE_ALL_ACCESS,SERVICE_WIN32_OWN_PROCESS,
    SERVICE_DISABLED,SERVICE_ERROR_NORMAL,binary.c_str(),nullptr,nullptr,nullptr,L"LocalSystem",nullptr));
  if(!service.h && GetLastError()==ERROR_SERVICE_EXISTS){
    service.h=OpenServiceW(scm.h,kHelperService,SERVICE_ALL_ACCESS);
    if(!service.h)fail("open installed helper");
    desired=ServiceSnapshot::previous(service.h,previous);
    stop_service(service.h);
    check(ChangeServiceConfigW(service.h,SERVICE_WIN32_OWN_PROCESS,SERVICE_DISABLED,SERVICE_ERROR_NORMAL,
          binary.c_str(),nullptr,nullptr,nullptr,L"LocalSystem",nullptr,title),"upgrade helper");
  }
  if(!service.h)fail("create helper");
  SERVICE_DESCRIPTIONW description{const_cast<wchar_t*>(L"仅在本机授权后运行无人值守服务，管理锁屏和登录前的远程会话。")};
  check(ChangeServiceConfig2W(service.h,SERVICE_CONFIG_DESCRIPTION,&description),"set helper description");
  SC_ACTION actions[]={{SC_ACTION_RESTART,5000},{SC_ACTION_RESTART,10000},{SC_ACTION_RESTART,30000},{SC_ACTION_NONE,0}};
  SERVICE_FAILURE_ACTIONSW recovery{86400,nullptr,nullptr,DWORD(std::size(actions)),actions};
  check(ChangeServiceConfig2W(service.h,SERVICE_CONFIG_FAILURE_ACTIONS,&recovery),"set helper recovery");
  SERVICE_FAILURE_ACTIONS_FLAG failures{TRUE};
  check(ChangeServiceConfig2W(service.h,SERVICE_CONFIG_FAILURE_ACTIONS_FLAG,&failures),"enable failure recovery");
  desired.restore(service.h);
  State{}.clear_upgrade();
}
// Only run in the uninstalling user's process, after SCM has acknowledged
// agent.stop (including the agent's bounded /v1/unregister cleanup). The Go
// registry accepts host-disable only with an owner bearer, never a room or
// host credential. Do not send an account token to SYSTEM or over the pipe.
static string read_owner_file(const Path& path){
  auto file=managed_io::open(path,GENERIC_READ,FILE_OPEN,FILE_SHARE_READ);
  string bytes(1024*1024+1,0);
  DWORD size=0;
  check(ReadFile(file.get(),bytes.data(),DWORD(bytes.size()),&size,nullptr),"read owner file");
  require(size && size<bytes.size());
  bytes.resize(size);
  return bytes;
}
static wstring owner_authorization(const EnrollmentTarget& target){
  Handle self;
  check(OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&self.h),"uninstall owner token");
  if(target.ownerSid=="S-1-5-18" || user_sid(self.h)!=target.ownerSid)
    fail("uninstaller is not the enrolled owner",ERROR_ACCESS_DENIED);
  const auto client=known_folder(FOLDERID_LocalAppData)/L"RDPPlus"/L"client";
  const auto config=rpv_json::parse(read_owner_file(client/L"server.json"));
  require(config.at("server").str()==target.server && config.at("pin").str()==target.pin);
  auto bytes=read_owner_file(client/L"profile.dat");
  DATA_BLOB input{DWORD(bytes.size()),reinterpret_cast<BYTE*>(bytes.data())},clear{};
  check(CryptUnprotectData(&input,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&clear),
        "open signed-in owner profile");
  struct Profile {
    DATA_BLOB blob;
    string json;
    Value fields;
    ~Profile(){
      SecureZeroMemory(blob.pbData,blob.cbData);
      LocalFree(blob.pbData);
      SecureZeroMemory(json.data(),json.size());
      for(auto& [key,field]:fields.members)SecureZeroMemory(field.text.data(),field.text.size());
    }
  } profile{clear};
  profile.json.assign(reinterpret_cast<char*>(clear.pbData),clear.cbData);
  profile.fields=rpv_json::parse(profile.json);
  require(profile.fields.at("device").str()==target.device);
  const auto& token=profile.fields.at("token");
  require(token.kind==Value::string && local_secret(token.text));
  return L"Bearer "+wstring(token.text.begin(),token.text.end());
}
static string disable_request(const EnrollmentTarget& target){
  return "{\"action\":\"host-disable\",\"device\":"+quote(target.device)+
         ",\"revision\":"+std::to_string(target.revision)+"}";
}
static bool disable_confirmed(const EnrollmentTarget& target,const Value& reply){
  return reply.at("ok").boolean_value() && !reply.at("enabled").boolean_value() &&
         integer(reply.at("revision"),0x80000000U)==target.revision+1;
}
namespace registry {
namespace http=ABI::Windows::Web::Http;
namespace filters=http::Filters;
namespace certs=ABI::Windows::Security::Cryptography::Certificates;
namespace foundation=ABI::Windows::Foundation;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;
using Microsoft::WRL::Wrappers::HString;
inline void checked(HRESULT hr){
  if(FAILED(hr))fail("owner registry request",DWORD(hr));
}
template<class T> static void await_result(const ComPtr<T>& operation,ULONGLONG deadline){
  ComPtr<IAsyncInfo> info;
  checked(operation.As(&info));
  for(;;){
    AsyncStatus status{};
    checked(info->get_Status(&status));
    if(status!=AsyncStatus::Started)return; // GetResults reports the actual error.
    if(GetTickCount64()>=deadline){
      checked(info->Cancel());
      fail("registry revocation timed out",ERROR_TIMEOUT);
    }
    Sleep(25);
  }
}

static ComPtr<http::IHttpClient> pinned_client(const string& pin){
  using namespace Microsoft::WRL;
  ComPtr<filters::IHttpBaseProtocolFilter> filter;
  ComPtr<IInspectable> instance;
  checked(RoActivateInstance(HStringReference(RuntimeClass_Windows_Web_Http_Filters_HttpBaseProtocolFilter).Get(),&instance));
  checked(instance.As(&filter));
  checked(filter->put_UseProxy(false));
  checked(filter->put_AllowAutoRedirect(false));
  checked(filter->put_AllowUI(false));
  ComPtr<filters::IHttpBaseProtocolFilter3> cookies;
  checked(filter.As(&cookies));
  checked(cookies->put_CookieUsageBehavior(filters::HttpCookieUsageBehavior_NoCookies));
  // Same leaf DER SHA-256 and validity policy as newPinnedRemote. Check
  // during TLS validation, before the owner bearer can leave the machine.
  std::array<BYTE,32> expected{};
  DWORD bytes=DWORD(expected.size());
  check(CryptStringToBinaryA(pin.data(),DWORD(pin.size()),CRYPT_STRING_HEX,expected.data(),&bytes,nullptr,nullptr),
        "parse registry certificate pin");
  require(bytes==expected.size());
  ComPtr<filters::IHttpBaseProtocolFilter4> validation;
  checked(filter.As(&validation));
  using Validator=foundation::ITypedEventHandler<filters::HttpBaseProtocolFilter*,filters::HttpServerCustomValidationRequestedEventArgs*>;
  auto validator=Callback<Validator>([expected](filters::IHttpBaseProtocolFilter*,
                                     filters::IHttpServerCustomValidationRequestedEventArgs* args)->HRESULT{
    ComPtr<certs::ICertificate> cert;
    if(FAILED(args->get_ServerCertificate(&cert)) || !cert)return args->Reject();
    BYTE* hash=nullptr;
    UINT32 size=0;
    HRESULT hr=cert->GetHashValueWithAlgorithm(HStringReference(L"SHA256").Get(),&size,&hash);
    std::unique_ptr<BYTE,decltype(&CoTaskMemFree)> release(hash,CoTaskMemFree);
    if(FAILED(hr) || !hash || size!=expected.size() || memcmp(expected.data(),hash,size)!=0)return args->Reject();
    return S_OK;
  });
  if(!validator)fail("create registry certificate validator",ERROR_OUTOFMEMORY);
  EventRegistrationToken event{};
  checked(validation->add_ServerCustomValidationRequested(validator.Get(),&event));
  ComPtr<foundation::Collections::IVector<certs::ChainValidationResult>> ignored;
  checked(filter->get_IgnorableServerCertificateErrors(&ignored));
  for(auto error:{certs::ChainValidationResult_Untrusted,certs::ChainValidationResult_InvalidName,
                  certs::ChainValidationResult_IncompleteChain})checked(ignored->Append(error));
  ComPtr<filters::IHttpFilter> transport;
  checked(filter.As(&transport));
  ComPtr<http::IHttpClientFactory> factory;
  checked(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Web_Http_HttpClient).Get(),IID_PPV_ARGS(&factory)));
  ComPtr<http::IHttpClient> client;
  checked(factory->Create(transport.Get(),&client));
  return client;
}

static void revoke_at_registry(const EnrollmentTarget& target,wstring authorization){
  using namespace Microsoft::WRL;
  Wrappers::RoInitializeWrapper apartment(RO_INIT_MULTITHREADED);
  checked(apartment);
  auto client=pinned_client(target.pin);
  ComPtr<http::Headers::IHttpRequestHeaderCollection> headers;
  checked(client->get_DefaultRequestHeaders(&headers));
  HRESULT added=headers->Append(HStringReference(L"Authorization").Get(),HStringReference(authorization.c_str()).Get());
  SecureZeroMemory(authorization.data(),authorization.size()*sizeof(wchar_t));
  checked(added);
  wstring url(target.server.begin(),target.server.end());
  if(url.back()=='/')url.pop_back();
  url+=L"/v2/action";
  ComPtr<foundation::IUriRuntimeClassFactory> uris;
  checked(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Foundation_Uri).Get(),IID_PPV_ARGS(&uris)));
  ComPtr<foundation::IUriRuntimeClass> uri;
  checked(uris->CreateUri(HStringReference(url.c_str()).Get(),&uri));
  const auto json=disable_request(target);
  const wstring body(json.begin(),json.end());
  ComPtr<http::IHttpStringContentFactory> content;
  checked(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Web_Http_HttpStringContent).Get(),IID_PPV_ARGS(&content)));
  ComPtr<http::IHttpContent> request;
  checked(content->CreateFromStringWithEncodingAndMediaType(HStringReference(body.c_str()).Get(),
          ABI::Windows::Storage::Streams::UnicodeEncoding_Utf8,HStringReference(L"application/json").Get(),&request));
  const auto deadline=GetTickCount64()+8000;
  ComPtr<foundation::IAsyncOperationWithProgress<http::HttpResponseMessage*,http::HttpProgress>> send;
  checked(client->PostAsync(uri.Get(),request.Get(),&send));
  await_result(send,deadline);
  ComPtr<http::IHttpResponseMessage> response;
  checked(send->GetResults(&response));
  http::HttpStatusCode code{};
  checked(response->get_StatusCode(&code));
  if(code!=http::HttpStatusCode_Ok)
    throw std::runtime_error("Registry refused enrollment revision (HTTP "+std::to_string(unsigned(code))+")");
  ComPtr<http::IHttpContent> reply;
  checked(response->get_Content(&reply));
  ComPtr<foundation::IAsyncOperationWithProgress<HSTRING,UINT64>> read;
  checked(reply->ReadAsStringAsync(&read));
  await_result(read,deadline);
  HString text;
  checked(read->GetResults(text.GetAddressOf()));
  UINT32 size=0;
  const auto data=text.GetRawBuffer(&size);
  require(data && size && size<=4096 && std::all_of(data,data+size,[](wchar_t c){return c<128;}));
  string jsonReply(size,0);
  std::transform(data,data+size,jsonReply.begin(),[](wchar_t c){return static_cast<char>(c);});
  require(disable_confirmed(target,rpv_json::parse(jsonReply)));
}
} // namespace registry

// Distinct from an SCM or file error. Setup must warn that local removal
// succeeded without evidence of remote revocation (offline, signed out, etc.).
constexpr DWORD remote_unconfirmed=0x20000001;
static DWORD uninstall_enrollment(State& state){
  DWORD result=ERROR_SUCCESS;
  if(present(state.enrollment) || present(state.quarantine)){
    const auto path=present(state.enrollment)?state.enrollment:state.quarantine;
    verify_path(path,false,true);
    try{
      const auto data=rpv_json::parse(read_state(path));
      require(integer(data.at("version"))==2);
      EnrollmentTarget target;
      target.read_target(data);
      registry::revoke_at_registry(target,owner_authorization(target));
    }catch(const std::exception& e){
      log_error(string("Uninstall: registry revocation unconfirmed: ")+e.what());
      result=remote_unconfirmed;
    }
  }
  state.clear_authorization();
  state.remove_quarantines();
  state.clear_upgrade();
  return result;
}
static DWORD stop_or_uninstall(bool remove){
  if(remove){
    installed_directory(false);
  }else{
    // The installer runs this check from its extracted helper before it
    // writes or executes anything under an existing installation directory.
    const auto dir=known_folder(FOLDERID_ProgramFiles)/L"RDPPlus";
    if(present(dir)){
      verify_path(dir,true,false);
      for(auto name:{L"rdpplus-service.exe",L"rdpplus-signal.exe",L"rdpplus-host.exe",L"RDPPlus.exe"})
        if(present(dir/name))verify_path(dir/name,false,false);
    }
  }
  ServiceHandle scm(OpenSCManagerW(nullptr,nullptr,SC_MANAGER_CONNECT));
  if(!scm.h)fail("open SCM");
  ServiceHandle service(OpenServiceW(scm.h,kHelperService,SERVICE_STOP|SERVICE_START|SERVICE_QUERY_STATUS|
                                     SERVICE_QUERY_CONFIG|SERVICE_CHANGE_CONFIG|(remove?DELETE:0)));
  if(!service.h && GetLastError()!=ERROR_SERVICE_DOES_NOT_EXIST)fail("open helper");
  const auto previous=service.h?ServiceSnapshot::capture(service.h):ServiceSnapshot{0,false};
  if(service.h && !remove)previous.save();
  try{
    if(service.h)stop_service(service.h);
    if(!remove)return ERROR_SUCCESS;
    State state;
    DWORD result=ERROR_SUCCESS;
    if(present(state.root)){
      state.prepare();
      result=uninstall_enrollment(state);
    }
    if(service.h && !DeleteService(service.h) && GetLastError()!=ERROR_SERVICE_MARKED_FOR_DELETE)
      fail("remove helper");
    return result;
  }catch(...){
    if(service.h){
      previous.restore(service.h);
      if(!remove)State{}.clear_upgrade();
    }
    throw;
  }
}
} // namespace supervisor

#ifndef RDPPLUS_HELPER_TESTS
int wmain(int argc,wchar_t** argv){
  using namespace supervisor;
  if(argc==2 || argc==3){
    try{
      const wstring command=argv[1];
      if(argc==3){
        if(command==L"--shutdown-tray" || command==L"--wait-desktop")
          desktop_processes(argv[2],command==L"--shutdown-tray");
        else if((command==L"--rollback" || command==L"--install") &&
                wcslen(argv[2])==1 && wcschr(L"0234",argv[2][0])){
          const DWORD previous=argv[2][0]-L'0';
          if(command==L"--rollback")rollback_install(previous);
          else install(previous);
        }
        else return ERROR_INVALID_PARAMETER;
      }else if(command==L"--install")install();
      else if(command==L"--stop")return stop_or_uninstall(false);
      else if(command==L"--uninstall")return stop_or_uninstall(true);
      else return ERROR_INVALID_PARAMETER;
      return 0;
    }catch(const std::system_error& e){
      log_error(e.what());
      return e.code().value();
    }catch(const std::exception& e){
      log_error(e.what());return ERROR_INVALID_DATA;
    }
  }
  if(argc!=1)return ERROR_INVALID_PARAMETER;
  SERVICE_TABLE_ENTRYW table[]{{const_cast<wchar_t*>(kHelperService),service_main},{nullptr,nullptr}};
  return StartServiceCtrlDispatcherW(table)?0:int(GetLastError());
}
#else
// A private pipe with a genuine same-SID client. No SCM registration, user
// switch, production pipe, enrollment, or privileged directory writes.
#include <iostream>
namespace supervisor {
static void test_client(const Path& dir){
  Handle self;
  check(OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&self.h),"test token");
  const string sid=user_sid(self.h);
  auto unenrolled=management_security("");
  BOOL uPresent=FALSE,uDefaulted=FALSE;
  PACL uAcl=nullptr;
  check(GetSecurityDescriptorDacl(unenrolled.get(),&uPresent,&uAcl,&uDefaulted),"test unenrolled pipe ACL");
  require(uPresent && uAcl && uAcl->AceCount==3);
  void* uRaw=nullptr;
  check(GetAce(uAcl,2,&uRaw),"test unenrolled interactive ACE");
  const auto uGrant=static_cast<ACCESS_ALLOWED_ACE*>(uRaw);
  require(uGrant->Header.AceType==ACCESS_ALLOWED_ACE_TYPE && sid_text(&uGrant->SidStart)=="S-1-5-4" &&
          uGrant->Mask==kHelperClientAccess);
  auto sd=management_security(sid);
  SECURITY_ATTRIBUTES sa{sizeof(sa),sd.get(),FALSE};
  const auto name=L"\\\\.\\pipe\\RDPPlus-Test-"+std::to_wstring(GetCurrentProcessId());
  require(!pin_client(nullptr));
  BOOL present=FALSE,defaulted=FALSE;
  PACL acl=nullptr;
  check(GetSecurityDescriptorDacl(sd.get(),&present,&acl,&defaulted),"test pipe ACL");
  require(present && acl && acl->AceCount==3);
  void* raw=nullptr;
  check(GetAce(acl,2,&raw),"test pipe owner");
  const auto grant=static_cast<ACCESS_ALLOWED_ACE*>(raw);
  require(grant->Header.AceType==ACCESS_ALLOWED_ACE_TYPE && sid_text(&grant->SidStart)==sid &&
          grant->Mask==kHelperClientAccess);
  for(auto action:{"enable","disable","revoke"}){
    Handle pipe(CreateNamedPipeW(name.c_str(),PIPE_ACCESS_DUPLEX|FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE|PIPE_READMODE_MESSAGE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,1,4096,4096,0,&sa));
    if(!pipe)fail("create test pipe");
    Handle client(CreateFileW(name.c_str(),kHelperClientAccess,0,nullptr,OPEN_EXISTING,
                             SECURITY_SQOS_PRESENT|SECURITY_IDENTIFICATION,nullptr));
    if(!client)fail("connect test pipe");
    auto process=pin_client(pipe.h);
    require(process && GetProcessId(process.h)==GetCurrentProcessId());
    const auto image=image_path(process.h);
    require(same_path(image.filename(),L"RDPPlus.exe") && !same_path(image.parent_path(),dir));
    string body="{\"action\":"+quote(action)+"}";
    char message[128]{};
    DWORD bytes=0;
    check(WriteFile(client.h,body.data(),DWORD(body.size()),&bytes,nullptr),"write test message");
    check(ReadFile(pipe.h,message,sizeof(message),&bytes,nullptr),"read test message");
    require(body==string(message,bytes));
    try{
      authenticate(pipe.h,std::move(process),dir);
      throw std::runtime_error("uninstalled caller was accepted");
    }catch(const std::system_error& e){
      // A failure earlier in impersonation or token verification is not a pass.
      if(e.code().value()!=ERROR_ACCESS_DENIED || !string(e.what()).starts_with("unrecognized helper client"))throw;
    }
    std::cout<<action<<": same-SID RDPPlus.exe denied by image path\n";
  }
}
static void test_job(){
  Handle child;
  {
    JobStartup launch;
    PROCESS_INFORMATION pi{};
    const auto exe=image_path(GetCurrentProcess());
    check(CreateProcessW(exe.c_str(),nullptr,nullptr,nullptr,FALSE,JobStartup::flags,nullptr,
                         nullptr,&launch.startup.StartupInfo,&pi),"create suspended test child");
    child=Handle(pi.hProcess);
    Handle thread(pi.hThread);
    BOOL member=FALSE;
    check(IsProcessInJob(child.h,launch.group.h,&member),"inspect test job");
    require(member && WaitForSingleObject(child.h,0)==WAIT_TIMEOUT);
    // Simulate rejecting the suspended child after a console switch.
  }
  require(WaitForSingleObject(child.h,3000)==WAIT_OBJECT_0);
  std::cout<<"Suspended child was in the job at creation and exited on job close\n";
}
static void test_retirement(){
  ConsoleChanges changes;
  JobStartup launch;
  PROCESS_INFORMATION pi{};
  const auto exe=image_path(GetCurrentProcess());
  check(CreateProcessW(exe.c_str(),nullptr,nullptr,nullptr,FALSE,JobStartup::flags,nullptr,
                       nullptr,&launch.startup.StartupInfo,&pi),"create retirement fixture");
  Handle child(pi.hProcess),thread(pi.hThread);
  changes.mediaJob=launch.group.h;
  changes.mediaSession=7;
  changes.notify(8,1000);
  require(WaitForSingleObject(child.h,0)==WAIT_TIMEOUT);
  require(!changes.take_retirements().contains(7));
  changes.notify(7,1100);
  // No management poll, no agent stop file, and the job is still open.
  require(WaitForSingleObject(child.h,1000)==WAIT_OBJECT_0 && changes.take_retirements().contains(7));
  changes.unpublish(launch.group.h);
  std::cout<<"Media job retired directly from console notification\n";
}
static void test_credentials(){
  const string good=string(41,'a')+"-_";
  verify_protected(protect(good));
  for(const auto& bad:{string(42,'a'),string(44,'a'),string(42,'a')+"+",string(42,'a')+"/",
                       string(42,'a')+"=",string(42,'a')+".",string(42,'a')+'\0'}){
    try{protect(bad);throw std::runtime_error("invalid plaintext accepted");}
    catch(const std::invalid_argument&){}
    DATA_BLOB input{DWORD(bad.size()),reinterpret_cast<BYTE*>(const_cast<char*>(bad.data()))},blob{};
    check(CryptProtectData(&input,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&blob),"test DPAPI");
    Local release(blob.pbData,LocalFree);
    try{verify_protected(base64(blob));throw std::runtime_error("invalid decrypted secret accepted");}
    catch(const std::invalid_argument&){}
  }
  EnrollmentTarget target{"123456789","S-1-5-18","https://127.0.0.1",string(64,'a'),7};
  const auto request=rpv_json::parse(disable_request(target));
  require(request.members.size()==3 && request.at("action").str()=="host-disable" &&
          request.at("device").str()==target.device && integer(request.at("revision"))==7);
  require(disable_confirmed(target,rpv_json::parse(R"({"ok":true,"revision":8,"enabled":false})")));
  require(!disable_confirmed(target,rpv_json::parse(R"({"ok":true,"revision":7,"enabled":false})")));
  require(!disable_confirmed(target,rpv_json::parse(R"({"ok":true,"revision":8,"enabled":true})")));
  Microsoft::WRL::Wrappers::RoInitializeWrapper apartment(RO_INIT_MULTITHREADED);
  registry::checked(apartment);
  require(registry::pinned_client(target.pin).Get()!=nullptr);
  std::cout<<"Credential alphabet, DPAPI round trip, pinned client and revision checks passed\n";
}
static void test_files(){
  const auto dir=fs::temp_directory_path()/(L"VeloDesk-fixture-"+std::to_wstring(GetCurrentProcessId())+
                                           L"-"+std::to_wstring(GetTickCount64()));
  require(fs::create_directory(dir));
  State fixture{dir};
  require(fs::create_directories(fixture.session));
  auto read=[](const Path& file){
    std::ifstream input(file,std::ios::binary);
    return string(std::istreambuf_iterator<char>(input),{});
  };
  auto reject_status=[](const Path& path){
    try{managed_io::write_status(path,"connected");}
    catch(const std::system_error&){return;}
    throw std::runtime_error("unsafe status path accepted");
  };
  managed_io::write_status(fixture.status,"connecting");
  managed_io::write_status(fixture.status,"waiting");
  require(read(fixture.status)=="waiting\n");
  for(int i=0;i<2;++i){
    FILE* log=managed_io::open_log(fixture.session);
    require(log && fputs("entry",log)>=0 && fclose(log)==0);
  }
  const auto logPath=fixture.session/L"rdpplus-host.exe.log";
  require(read(logPath)=="entryentry");
  erase_file(logPath);
  const auto alias=dir/L"other";
  fs::create_hard_link(fixture.status,alias);
  reject_status(fixture.status);
  require(read(alias)=="waiting\n");
  erase_file(alias);
  if(CreateSymbolicLinkW(alias.c_str(),fixture.session.c_str(),
       SYMBOLIC_LINK_FLAG_DIRECTORY|SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)){
    reject_status(alias/L"host-status.txt");
    require(read(fixture.status)=="waiting\n");
    check(RemoveDirectoryW(alias.c_str()),"remove test link");
  }else if(GetLastError()==ERROR_PRIVILEGE_NOT_HELD){
    std::cout<<"Symlink fixture unavailable without developer mode or symlink privilege\n";
  }else fail("create test link");
  // Unlike creation of a symbolic link, a junction inside this temporary
  // directory does not require developer mode or SeCreateSymbolicLinkPrivilege.
  require(fs::create_directory(alias));
  {
    Handle link(CreateFileW(alias.c_str(),GENERIC_WRITE,0,nullptr,OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr));
    if(!link)fail("open test junction");
    const wstring target=L"\\??\\"+fixture.session.wstring();
    struct MountPoint {
      DWORD tag=IO_REPARSE_TAG_MOUNT_POINT;
      WORD size=0,reserved=0,offset=0,length=0,printOffset=0,printLength=0;
      wchar_t names[4096]{};
    } mount;
    require(target.size()+2<std::size(mount.names));
    std::copy(target.begin(),target.end(),mount.names);
    mount.length=WORD(target.size()*sizeof(wchar_t));
    mount.printOffset=mount.length+sizeof(wchar_t);
    mount.size=8+mount.printOffset+sizeof(wchar_t);
    DWORD done=0;
    check(DeviceIoControl(link.h,FSCTL_SET_REPARSE_POINT,&mount,8+mount.size,nullptr,0,&done,nullptr),
          "create test junction");
  }
  require(read(alias/L"host-status.txt")=="waiting\n");
  reject_status(alias/L"host-status.txt");
  require(read(fixture.status)=="waiting\n");
  check(RemoveDirectoryW(alias.c_str()),"remove test junction");
  atomic_write(fixture.enrollment,"broken");
  fixture.quarantine_enrollment();
  require(fixture.recovery && !fixture.enabled() && !present(fixture.enrollment) &&
          !present(fixture.status) && read(fixture.quarantine)=="broken");
  fixture.archive_quarantine();
  atomic_write(fixture.quarantine,"broken");
  fixture.remove_quarantines();
  require(fs::remove(fixture.session) && fs::remove(fixture.root) && fs::remove(dir));
  std::cout<<"Status and log handles, hard link and junction rejection, enrollment quarantine passed\n";
}
static void test_sessions(){
  session_event=Handle(CreateEventW(nullptr,FALSE,FALSE,nullptr));
  if(!session_event)fail("test session event");
  WTSSESSION_NOTIFICATION note{sizeof(note),7};
  auto send=[&](DWORD event){
    require(control(SERVICE_CONTROL_SESSIONCHANGE,event,&note,nullptr)==NO_ERROR);
    require(WaitForSingleObject(session_event.h,0)==WAIT_OBJECT_0);
  };
  for(auto event:{WTS_SESSION_LOCK,WTS_SESSION_UNLOCK,WTS_CONSOLE_CONNECT,WTS_REMOTE_CONNECT,WTS_REMOTE_DISCONNECT}){
    send(event);
    require(!session_changes.take_retirements().contains(7));
  }
  for(auto event:{WTS_CONSOLE_DISCONNECT,WTS_SESSION_LOGOFF,WTS_SESSION_LOGON}){
    send(event);send(WTS_CONSOLE_CONNECT);
    require(session_changes.take_retirements().contains(7) && session_changes.take_retirements().empty());
    send(event);
    require(!session_changes.take_retirements().contains(8));
  }
  ConsoleChanges changes;
  changes.notify(0,1000);changes.notify(0,1600);
  require(!changes.settled(2349) && changes.settled(2350));
  Child child;
  const string owner="S-1-5-18";
  for(DWORD id:{DWORD(0),DWORD(MAXDWORD)}){
    const ConsoleTarget target{id,owner,true,changes};
    require(!child.start({},L"",&target) && !child.process && !child.job);
  }
  Backoff retry;
  for(int i=0;i<20;++i)retry.failed(1000);
  require(retry.due==31000);
  std::cout<<"Session events, debounce, invalid consoles and capped restart delay passed\n";
}
} // namespace supervisor

int wmain(int argc,wchar_t** argv){
  using namespace supervisor;
  try{
    if(argc==4 && wstring(argv[1])==L"--test-registry"){
      const wstring pin(argv[3]);
      EnrollmentTarget fixture{"123456789","S-1-5-18","https://127.0.0.1:"+std::to_string(std::stoul(argv[2])),"",7};
      for(auto c:pin)fixture.pin.push_back(static_cast<char>(c));
      check_server(fixture.server,fixture.pin);
      registry::revoke_at_registry(fixture,L"Bearer "+wstring(43,L'x'));
      return 0;
    }
    const auto dir=known_folder(FOLDERID_ProgramFiles)/L"RDPPlus";
    test_client(dir);
    test_sessions();
    test_job();
    test_retirement();
    test_credentials();
    test_files();
    // Optional read-only positive control on a machine with the installed app running.
    for(int i=1;i<argc;++i){
      Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,std::stoul(argv[i])));
      if(!process)fail("open installed test client");
      require(trusted_client_image(process.h,dir)==CallerImage::management);
      std::wcout<<image_path(process.h).wstring()<<L" accepted\n";
    }
    return 0;
  }catch(const std::exception& e){
    std::cerr<<e.what()<<'\n';return 1;
  }
}
#endif
