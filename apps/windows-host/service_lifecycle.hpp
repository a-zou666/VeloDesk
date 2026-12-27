#pragma once
#include "service_state.hpp"
#include <atomic>
#include <mutex>
#include <set>
#include <wtsapi32.h>
#include "system_relay.hpp"

namespace supervisor {
inline void log_error(const string& message){
  HANDLE source=RegisterEventSourceW(nullptr,kHelperService);
  if(source){
    const char* lines[]={message.c_str()};
    ReportEventA(source,EVENTLOG_ERROR_TYPE,0,1,nullptr,1,0,lines,nullptr);
    DeregisterEventSource(source);
  }else OutputDebugStringA(message.c_str());
}

inline void enable_privilege(const wchar_t* name){
  Handle token;
  check(OpenProcessToken(GetCurrentProcess(),TOKEN_ADJUST_PRIVILEGES|TOKEN_QUERY,&token.h),"open service token");
  TOKEN_PRIVILEGES privileges{1};
  privileges.Privileges[0].Attributes=SE_PRIVILEGE_ENABLED;
  check(LookupPrivilegeValueW(nullptr,name,&privileges.Privileges[0].Luid),"lookup service privilege");
  check(AdjustTokenPrivileges(token.h,FALSE,&privileges,0,nullptr,nullptr),"enable service privilege");
  if(GetLastError()==ERROR_NOT_ALL_ASSIGNED)fail("missing service privilege",ERROR_PRIVILEGE_NOT_HELD);
}

inline DWORD token_session(HANDLE token){
  DWORD session=0,size=0;
  check(GetTokenInformation(token,TokenSessionId,&session,sizeof(session),&size),"query token session");
  return session;
}

enum class Station { unknown,console,rdp };
struct Session {
  DWORD id=0;
  WTS_CONNECTSTATE_CLASS state=WTSDown;
  Station station=Station::unknown;
  string sid;
  bool empty=false;
  constexpr bool owned_by(const string& owner) const{
    return valid_console_id(id) && !owner.empty() && sid==owner;
  }
  constexpr bool connected_console() const{
    return valid_console_id(id) && station==Station::console && (state==WTSActive || state==WTSConnected);
  }
};

inline bool console_station(DWORD id){
  LPWSTR name=nullptr;
  DWORD bytes=0;
  if(!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE,id,WTSWinStationName,&name,&bytes))return false;
  std::unique_ptr<void,decltype(&WTSFreeMemory)> release(name,WTSFreeMemory);
  return name && bytes>=sizeof(L"console") && _wcsnicmp(name,L"console",8)==0;
}

inline Session inspect_session(DWORD id){
  Session result;
  if(!valid_console_id(id))return result;
  result.id=id;
  const auto state=session_field<WTS_CONNECTSTATE_CLASS>(id,WTSConnectState);
  if(!state)return result;
  result.state=*state;
  if(console_station(id))result.station=Station::console;
  else if(rdp_session(id))result.station=Station::rdp;
  Handle user;
  if(WTSQueryUserToken(id,&user.h)){
    if(token_session(user.h)==id)result.sid=user_sid(user.h);
  }else if(GetLastError()==ERROR_NO_TOKEN && result.connected_console()){
    // A failed query or a user switch must never look like empty Winlogon.
    result.empty=session_field<wchar_t>(id,WTSUserName)==L'\0';
  }
  return result;
}

// Attended launches and enrollment are tied to the pipe client's exact
// session. Only an already running host may wait in disconnected RDP.
inline constexpr DWORD interactive_session(const Session& session,const string& owner,DWORD physical,bool keep=false){
  if(!session.owned_by(owner))return 0;
  if(session.station==Station::rdp)
    return session.state==WTSActive || (keep && session.state==WTSDisconnected)?session.id:0;
  return session.station==Station::console && session.id==physical && session.state==WTSActive?session.id:0;
}
inline DWORD authorized_session(DWORD id,const string& owner,bool keep=false){
  const auto session=inspect_session(id);
  const auto physical=session.station==Station::console?stable_console_session():0;
  return interactive_session(session,owner,physical,keep);
}

inline constexpr DWORD select_unattended_target(const string& owner,const Session& physical,
                                     const std::vector<Session>& remotes,bool allowPreLogin){
  if(physical.station==Station::console && physical.state==WTSActive && physical.owned_by(owner))
    return physical.id;
  // Prefer active RDP, breaking ties deterministically across WTS enumerations.
  for(auto state:{WTSActive,WTSDisconnected}){
    DWORD best=0;
    for(const auto& session:remotes){
      if(session.station==Station::rdp && session.state==state && session.id!=physical.id &&
         session.owned_by(owner) && (!best || session.id<best))best=session.id;
    }
    if(best)return best;
  }
  return allowPreLogin && physical.connected_console() && physical.empty && physical.sid.empty()?physical.id:0;
}
inline DWORD unattended_target(const string& owner,bool allowPreLogin){
  const DWORD id=stable_console_session();
  const auto physical=inspect_session(id);
  std::vector<Session> remotes;
  if(!select_unattended_target(owner,physical,remotes,false)){
    WTS_SESSION_INFOW* sessions=nullptr;
    DWORD count=0;
    if(!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE,0,1,&sessions,&count))return 0;
    std::unique_ptr<void,decltype(&WTSFreeMemory)> release(sessions,WTSFreeMemory);
    for(DWORD i=0;i<count;++i){
      const auto& session=sessions[i];
      if(session.SessionId==id || !valid_console_id(session.SessionId) ||
         (session.State!=WTSActive && session.State!=WTSDisconnected))continue;
      remotes.push_back(inspect_session(session.SessionId));
    }
  }
  const auto target=select_unattended_target(owner,physical,remotes,allowPreLogin);
  return id==stable_console_session()?target:0;
}

enum class Change { ignore,refresh,pending_disconnect,retire };
inline constexpr Change session_change(DWORD event){
  switch(event){
    case WTS_REMOTE_DISCONNECT:return Change::pending_disconnect;
    case WTS_CONSOLE_DISCONNECT:
    case WTS_SESSION_LOGOFF:
    case WTS_SESSION_LOGON:return Change::retire;
    case WTS_REMOTE_CONNECT:
    case WTS_CONSOLE_CONNECT:
    case WTS_SESSION_LOCK:
    case WTS_SESSION_UNLOCK:return Change::refresh;
    default:return Change::ignore;
  }
}

// Serialize publication and retirement with ResumeThread. SCM can revoke
// media even while the supervisor is waiting for the agent or doing disk I/O.
struct ConsoleChanges {
  std::mutex guard;
  HANDLE mediaJob=nullptr;
  DWORD mediaSession=0;
  std::atomic<ULONGLONG> settleUntil{0};
  std::set<DWORD> retired;
  DWORD disconnectSession=0;
  ULONGLONG disconnectUntil=0;
  void notify(DWORD session,ULONGLONG now,Change change=Change::retire){
    std::lock_guard lock(guard);
    settleUntil.store(now+750);
    if(!valid_console_id(session))return;
    if(change==Change::pending_disconnect && session==mediaSession){
      disconnectSession=session;
      disconnectUntil=now+3000;
    }
    if(change!=Change::retire)return;
    retired.insert(session);
    if(mediaJob && session==mediaSession){
      if(!TerminateJobObject(mediaJob,ERROR_ACCESS_DENIED))
        log_error("Immediate media retirement failed: "+std::to_string(GetLastError()));
    }
  }
  bool pending_disconnect(DWORD session,ULONGLONG now){
    std::lock_guard lock(guard);
    return session && disconnectSession==session && now<disconnectUntil && !retired.count(session);
  }
  void unpublish(HANDLE job){
    std::lock_guard lock(guard);
    if(mediaJob==job){mediaJob=nullptr;mediaSession=disconnectSession=0;}
  }
  std::set<DWORD> take_retirements(){
    std::lock_guard lock(guard);
    return std::exchange(retired,{});
  }
  bool settled(ULONGLONG now) const{return now>=settleUntil.load();}
};

struct ConsoleTarget {
  DWORD id;
  const string& owner;
  bool allowPreLogin;
  ConsoleChanges& changes;
  bool current() const{
    if(!valid_console_id(id) || !changes.settled(GetTickCount64()))return false;
    return (allowPreLogin?unattended_target(owner,true):authorized_session(id,owner))==id;
  }
};

struct Backoff {
  ULONGLONG due=0;
  DWORD delay=1000;
  void failed(ULONGLONG now){
    due=now+delay;
    delay=std::min<DWORD>(delay*2,30000);
  }
};

// Assign atomically at creation. Even a service crash between creation and
// ResumeThread cannot strand a suspended SYSTEM process.
struct JobStartup {
  static constexpr DWORD flags=CREATE_NO_WINDOW|CREATE_SUSPENDED|EXTENDED_STARTUPINFO_PRESENT;
  Handle group{CreateJobObjectW(nullptr,nullptr)};
  STARTUPINFOEXW startup{};
  std::vector<BYTE> storage;
  std::unique_ptr<_PROC_THREAD_ATTRIBUTE_LIST,decltype(&DeleteProcThreadAttributeList)>
    attributes{nullptr,DeleteProcThreadAttributeList};
  JobStartup(const JobStartup&)=delete;
  JobStartup(){
    if(!group)fail("create child job");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    check(SetInformationJobObject(group.h,JobObjectExtendedLimitInformation,&limits,sizeof(limits)),"set child job policy");
    startup.StartupInfo.cb=sizeof(startup);
    startup.StartupInfo.dwFlags=STARTF_USESHOWWINDOW;
    startup.StartupInfo.wShowWindow=SW_HIDE;
    SIZE_T bytes=0;
    if(InitializeProcThreadAttributeList(nullptr,1,0,&bytes) || GetLastError()!=ERROR_INSUFFICIENT_BUFFER)
      fail("size child attributes");
    storage.resize(bytes);
    startup.lpAttributeList=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    check(InitializeProcThreadAttributeList(startup.lpAttributeList,1,0,&bytes),"create child attributes");
    attributes.reset(startup.lpAttributeList);
    check(UpdateProcThreadAttribute(startup.lpAttributeList,0,PROC_THREAD_ATTRIBUTE_JOB_LIST,
          &group.h,sizeof(group.h),nullptr,nullptr),"bind child job");
  }
};

struct Child {
  Handle job,process;
  ConsoleChanges* notifications=nullptr;
  ~Child(){unpublish();}
  void unpublish(){
    if(notifications)std::exchange(notifications,nullptr)->unpublish(job.h);
  }
  DWORD session=0;
  ULONGLONG started=0;
  Backoff retry;
  bool alive() const{
    if(!process)return false;
    DWORD wait=WaitForSingleObject(process.h,0);
    if(wait==WAIT_FAILED)fail("poll child");
    return wait==WAIT_TIMEOUT;
  }
  // Only the signal agent can use CreateProcessW in the service session.
  // A stale or invalid media target never falls through to that branch.
  bool start(const Path& dir,const wstring& args,const ConsoleTarget* console=nullptr){
    if(process || job)fail("child still running",ERROR_BUSY);
    if(console && !console->current())return false;
    const auto binary=dir/(console?L"rdpplus-host.exe":L"rdpplus-signal.exe");
    verify_path(dir,true,false);
    verify_path(binary,false,false);
    JobStartup launch;
    auto& startup=launch.startup.StartupInfo;
    PROCESS_INFORMATION pi{};
    wstring command=L"\""+binary.wstring()+L"\" "+args;
    if(console){
      Handle self,token;
      check(OpenProcessToken(GetCurrentProcess(),TOKEN_DUPLICATE,&self.h),"open SYSTEM token");
      constexpr DWORD rights=TOKEN_QUERY|TOKEN_DUPLICATE|TOKEN_ASSIGN_PRIMARY|TOKEN_ADJUST_SESSIONID|TOKEN_ADJUST_DEFAULT;
      check(DuplicateTokenEx(self.h,rights,nullptr,SecurityImpersonation,TokenPrimary,&token.h),"copy SYSTEM token");
      DWORD target=console->id;
      check(SetTokenInformation(token.h,TokenSessionId,&target,sizeof(target)),"select console session");
      if(user_sid(token.h)!="S-1-5-18" || token_session(token.h)!=target)
        fail("invalid console SYSTEM token",ERROR_ACCESS_DENIED);
      // Only the media process enters the console. Its capture/input threads
      // already follow OpenInputDesktop through lock, unlock and UAC changes.
      startup.lpDesktop=const_cast<wchar_t*>(L"winsta0\\default");
      check(CreateProcessAsUserW(token.h,binary.c_str(),command.data(),nullptr,nullptr,FALSE,JobStartup::flags,
                                nullptr,dir.c_str(),&startup,&pi),"start media host");
    }else{
      check(CreateProcessW(binary.c_str(),command.data(),nullptr,nullptr,FALSE,JobStartup::flags,nullptr,
                           dir.c_str(),&startup,&pi),"start unattended agent");
    }
    Handle child(pi.hProcess),thread(pi.hThread);
    if(console){
      DWORD actual=0;
      check(ProcessIdToSessionId(pi.dwProcessId,&actual),"verify suspended host session");
      if(!valid_console_id(actual) || actual!=console->id)fail("host in wrong session",ERROR_ACCESS_DENIED);
    }
    std::unique_lock<std::mutex> lock;
    if(console){
      lock=std::unique_lock(console->changes.guard);
      if(console->changes.mediaJob)fail("another media job is active",ERROR_BUSY);
      if(!console->current())return false;
    }
    const DWORD suspended=ResumeThread(thread.h);
    if(suspended==DWORD(-1))fail("resume child");
    if(suspended!=1)fail("unexpected child suspend count",ERROR_INVALID_STATE);
    job=std::move(launch.group);process=std::move(child);session=console?console->id:0;started=GetTickCount64();
    if(console){
      notifications=&console->changes;
      notifications->retired.erase(session); // Earlier notifications predate this validated launch.
      notifications->mediaJob=job.h;
      notifications->mediaSession=session;
    }
    return true;
  }
  DWORD exited(const char* name){
    DWORD code=0;
    check(GetExitCodeProcess(process.h,&code),"child exit code");
    unpublish();
    process.reset();job.reset();session=0;
    auto now=GetTickCount64();
    if(now-started>=60000)retry={};
    retry.failed(now);
    log_error(string(name)+" exited "+std::to_string(code)+", restart delay "+std::to_string(retry.due-now)+"ms");
    return code;
  }
  void terminate_media(){
    if(!job)return;
    check(TerminateJobObject(job.h,ERROR_ACCESS_DENIED),"retire media job");
    finish(GetTickCount64()+2000);
  }
  void finish(ULONGLONG deadline){
    if(!process)return;
    auto now=GetTickCount64();
    DWORD wait=WaitForSingleObject(process.h,now>=deadline?0:DWORD(deadline-now));
    if(wait==WAIT_TIMEOUT){
      log_error("Child did not acknowledge stop, closing its job");
      check(TerminateJobObject(job.h,ERROR_PROCESS_ABORTED),"terminate child job");
      wait=WaitForSingleObject(process.h,2000);
    }
    if(wait!=WAIT_OBJECT_0)fail("wait for child shutdown",wait==WAIT_TIMEOUT?ERROR_TIMEOUT:GetLastError());
    unpublish();
    process.reset();job.reset();session=0;
  }
};

enum class CallerImage { unknown,management,wrapper };
struct CallerIdentity {
  string sid;
  bool admin=false;
  CallerImage image=CallerImage::unknown;
  DWORD session=0;
};
struct Caller : CallerIdentity {
  DWORD pid=0;
  Handle process;
};

inline constexpr bool can_enroll(const CallerIdentity& caller,const Enrollment* current,bool recovery,DWORD interactive){
  return caller.image==CallerImage::management && (caller.admin ||
    (!recovery && valid_console_id(caller.session) && interactive==caller.session &&
     (!current || current->ownerSid==caller.sid)));
}
inline constexpr bool first_time_enrollment_allowed(const CallerIdentity& caller,const Enrollment& next,bool recovery,DWORD interactive){
  return !caller.admin && next.ownerSid==caller.sid && can_enroll(caller,nullptr,recovery,interactive);
}
inline constexpr bool enrollment_successor(const Enrollment& current,const Enrollment& next){
  return current.ownerSid==next.ownerSid && current.device==next.device && current.server==next.server &&
         current.pin==next.pin && next.revision>current.revision;
}

inline constexpr bool reattach_authorized(const CallerIdentity& caller,const Session& source,const Enrollment* enrolled,
                                const string& attendedOwner,DWORD attendedSession){
  if(caller.image!=CallerImage::wrapper || caller.session!=source.id ||
     !valid_console_id(source.id) || source.sid.empty())return false;
  const bool owner=enrolled && source.owned_by(enrolled->ownerSid);
  if(caller.sid=="S-1-5-18")
    return owner || (source.id==attendedSession && source.owned_by(attendedOwner));
  return source.owned_by(caller.sid) && (!enrolled || owner);
}

inline string connect_console(const Caller& caller,const Enrollment* enrolled,
                              const string& attendedOwner,DWORD attendedSession){
  const DWORD source=caller.session; // Authenticated GetNamedPipeClientSessionId, never request data.
  const auto before=inspect_session(source);
  if(before.state==WTSActive)return R"({"error":"rdp_active"})";
  if(before.state!=WTSDisconnected)return R"({"error":"reattach_failed"})";
  if(!reattach_authorized(caller,before,enrolled,attendedOwner,attendedSession))
    return R"({"error":"owner_mismatch"})";

  const DWORD target=stable_console_session();
  if(!valid_console_id(target) || source==target)return R"({"error":"reattach_failed"})";
  const auto physical=inspect_session(target);
  if(!physical.sid.empty() && physical.sid!=before.sid)return R"({"error":"console_busy"})";
  if(!physical.connected_console() || (!physical.empty && !physical.owned_by(before.sid)))
    return R"({"error":"reattach_failed"})";
  const auto confirmed=inspect_session(source);
  if(confirmed.state==WTSActive)return R"({"error":"rdp_active"})";
  if(confirmed.sid!=before.sid)return R"({"error":"owner_mismatch"})";
  if(confirmed.state!=WTSDisconnected || WTSGetActiveConsoleSessionId()!=target)
    return R"({"error":"reattach_failed"})";

  wchar_t emptyBuf[]=L"";
  if(!WTSConnectSessionW(source,target,emptyBuf,FALSE))return R"({"error":"reattach_failed"})";
  const auto deadline=GetTickCount64()+2500;
  for(;;){
    const auto after=inspect_session(source);
    if(!after.sid.empty() && after.sid!=before.sid)return R"({"error":"owner_mismatch"})";
    if(after.state==WTSActive && after.station==Station::console && after.sid==before.sid &&
       WTSGetActiveConsoleSessionId()==source)return R"({"ok":true})";
    const auto now=GetTickCount64();
    if(now>=deadline)return R"({"error":"reattach_failed"})";
    Sleep(DWORD(std::min<ULONGLONG>(50,deadline-now)));
  }
}
inline constexpr bool attended_must_suspend_unattended(bool enabled,bool agentRunning,bool hostRunning){
  return enabled||agentRunning||hostRunning;
}
inline constexpr bool unattended_restore_ready(bool enabled,bool wrapperRunning,bool agentRunning,bool hostRunning){
  return enabled&&!wrapperRunning&&!agentRunning&&!hostRunning;
}

struct Supervisor {
  ConsoleChanges& changes;
  const Path dir=installed_directory();
  State state;
  Child agent,host;
  Handle wrapper;
  string attendedOwner;
  DWORD attendedSession=0;
  ULONGLONG agentDeadline=0;

  explicit Supervisor(ConsoleChanges& notifications):changes(notifications){
    state.load();
    if(state.recovery)log_error("Damaged enrollment quarantined. Management only until administrator re-enrollment.");
    check(SetEnvironmentVariableW(L"RDPPLUS_SIGNAL_PARENT",std::to_wstring(GetCurrentProcessId()).c_str()),"set parent");
    check(SetEnvironmentVariableW(L"RDPPLUS_HOST_DIR",state.root.c_str()),"set state directory");
    check(SetEnvironmentVariableW(L"RDPPLUS_MANAGED_CONSOLE",L"1"),"set console policy");
    // No inherited interactive launcher controls or proxy route in service children.
    for(auto var:{L"RDPPLUS_STOP_EVENT",L"RDPPLUS_DESKTOP_PARENT",L"HTTP_PROXY",L"HTTPS_PROXY",L"ALL_PROXY"})
      if(!SetEnvironmentVariableW(var,nullptr) && GetLastError()!=ERROR_ENVVAR_NOT_FOUND)fail("clear child environment");
  }
  bool start_host(const ConsoleTarget& target){
    erase_file(state.stop);
    erase_file(state.status);
    const auto args=L"\""+state.config.wstring()+L"\" --managed-parent "+std::to_wstring(GetCurrentProcessId());
    return host.start(dir,args,&target);
  }
  void stop_all(){
    const auto deadline=GetTickCount64()+4000;
    if(host.alive())atomic_write(state.stop,"stop\n");
    if(agent.alive())atomic_write(state.agentStop,"stop\n");
    host.finish(deadline);
    agent.finish(deadline);
    wrapper.reset();attendedOwner.clear();attendedSession=0;
    state.clear_session();
  }
  void revoke(){
    host.terminate_media();
    atomic_write(state.revoked,"revoked\n");
    stop_all();
    state.clear_authorization();
  }
  bool is_wrapper(const Caller& caller) const{
    return wrapper && GetProcessId(wrapper.h)==caller.pid && WaitForSingleObject(wrapper.h,0)==WAIT_TIMEOUT;
  }
  string attended(Caller& caller,const Value& request,const string& action){
    if(state.recovery){log_error("attended rejected: recovery_required");return "{\"error\":\"recovery_required\"}";}
    if(!caller.admin || caller.image!=CallerImage::wrapper)return "{\"error\":\"denied\"}";
    if(action=="attend"){
      require(request.members.size()==3);
      unsigned port=integer(request.at("port"),65535);
      const string token=request.at("token").str();
      require(port && local_secret(token));
      if(wrapper){log_error("attended rejected: busy");return "{\"error\":\"busy\"}";}
      const ConsoleTarget target{caller.session,caller.sid,false,changes};
      if(!target.current()){log_error("attended rejected: console target invalid");return "{\"error\":\"console\"}";}
      // Attended sharing temporarily takes the console. Stop an active
      // unattended agent/host cleanly, while retaining the enrollment so the
      // normal tick path can restore it after attended-stop.
      if(attended_must_suspend_unattended(state.enabled(),bool(agent.process),bool(host.process)))stop_all();
      state.clear_session();
      atomic_write(state.config,"http://127.0.0.1:"+std::to_string(port)+"\n"+token+"\npublic\n");
      bool started=false;
      try{
        started=start_host(target);
      }catch(const std::system_error& e){
        // A disappearing desktop can fail CreateProcessAsUserW. The job has
        // already been closed. Do not restart the entire service for this.
        log_error(e.what());
        state.clear_session();
        return "{\"error\":\"launch\"}";
      }
      if(!started){
        log_error("attended rejected: start_host returned false");
        state.clear_session();
        return "{\"error\":\"console\"}";
      }
      wrapper=std::move(caller.process);
      attendedOwner=caller.sid;attendedSession=caller.session;
      return "{\"ok\":true}";
    }
    require(request.members.size()==1);
    if(!is_wrapper(caller))return "{\"error\":\"denied\"}";
    if(action=="attended-stop"){host.terminate_media();stop_all();return "{\"ok\":true}";}
    require(action=="attended-status");
    if(!present(state.status))return "\"starting\"";
    std::ifstream file(state.status);
    string status;
    std::getline(file,status);
    if(status=="waiting" || status=="connecting" || status=="connected" || status=="stopped")return quote(status);
    return "\"starting\""; // Host truncates and rewrites the status file.
  }
  string status(const Caller* caller=nullptr) const{
    string result="{\"ok\":true,\"version\":2,\"serviceInstalled\":true,\"serviceRunning\":true,";
    if(state.record)result+="\"enrolled\":true,"+state.record->metadata();
    else result+="\"enrolled\":false,\"enabled\":false";
    if(state.recovery)result+=",\"recoveryRequired\":true";
    const bool agentUp=agent.alive(),hostUp=host.alive();
    result+=agentUp?",\"agentRunning\":true":",\"agentRunning\":false";
    result+=hostUp?",\"hostRunning\":true":",\"hostRunning\":false";
    result+=state.enabled()?",\"unattendedEnabled\":true":",\"unattendedEnabled\":false";
    string phase=state.enabled()?"starting":"disabled";
    bool ready=false;
    if(state.enabled() && agentUp && hostUp){
      std::ifstream file(state.status);
      string value;
      if(std::getline(file,value) && (value=="waiting" || value=="connecting" || value=="connected")){
        phase=value;
        ready=true;
      }
    }
    result+=ready?",\"unattendedReady\":true":",\"unattendedReady\":false";
    const bool canEnroll=caller && can_enroll(*caller,state.record?&*state.record:nullptr,state.recovery,
      caller->admin || state.recovery?0:authorized_session(caller->session,caller->sid));
    return result+",\"hostPhase\":"+quote(phase)+",\"canEnroll\":"+(canEnroll?"true":"false")+"}";
  }
  string manage(Caller& caller,const Value& request){
    const string action=request.at("action").str();
    if(action=="reattach-console"){
      require(request.members.size()==1);
      if(caller.image!=CallerImage::wrapper)return R"({"error":"denied"})";
      if(state.recovery)return R"({"error":"recovery_required"})";
      return connect_console(caller,state.record?&*state.record:nullptr,attendedOwner,attendedSession);
    }
    if(caller.image==CallerImage::wrapper)return attended(caller,request,action);
    if(caller.image!=CallerImage::management)return "{\"error\":\"denied\"}";
    if(action=="status")return status(&caller);
    if(action=="enable" && request.members.size()!=1){
      Enrollment next=Enrollment::decode(request,false,caller.sid);
      const DWORD interactive=authorized_session(caller.session,caller.sid);
      const bool allowed=state.record?can_enroll(caller,&*state.record,state.recovery,interactive):
        first_time_enrollment_allowed(caller,next,state.recovery,interactive);
      if(!caller.admin && !allowed)return "{\"error\":\"elevation_required\"}";
      if(next.ownerSid!=caller.sid && !authorized_session(caller.session,next.ownerSid))return "{\"error\":\"owner\"}";
      if(state.record && !enrollment_successor(*state.record,next))
        return "{\"error\":\"enrollment_conflict\"}";
      if(wrapper)return "{\"error\":\"busy\"}";
      host.terminate_media();
      stop_all();
      state.save(std::move(next));
      host.retry={};agent.retry={};
      return status(&caller);
    }
    require(request.members.size()==1);
    if(!caller.admin && (!state.record || caller.sid!=state.record->ownerSid))return "{\"error\":\"denied\"}";
    if(action=="revoke"){revoke();return status(&caller);}
    require(action=="enable" || action=="disable");
    if(!state.record)return "{\"error\":\"not_enrolled\"}";
    if(action=="enable" && wrapper)return "{\"error\":\"busy\"}";
    if(state.enabled()!=(action=="enable")){
      auto next=*state.record;next.enabled=action=="enable";
      if(!next.enabled)host.terminate_media();
      state.save(std::move(next));
      if(!state.enabled())stop_all();
      host.retry={};agent.retry={};
    }
    return status(&caller);
  }

  bool awaiting_disconnect(const string& owner){
    // WTS can drop the station name before publishing WTSDisconnected.
    // Only bridge that window while the same user still owns the session.
    return changes.pending_disconnect(host.session,GetTickCount64()) &&
      inspect_session(host.session).owned_by(owner);
  }
  void tick(){
    const bool retired=changes.take_retirements().contains(host.session);
    if(retired)host.terminate_media();
    if(present(state.revoked) || (state.record && !present(state.enrollment))){revoke();return;}
    if(wrapper){
      if(retired || WaitForSingleObject(wrapper.h,0)!=WAIT_TIMEOUT || !host.alive() ||
         (!authorized_session(attendedSession,attendedOwner,true) && !awaiting_disconnect(attendedOwner))){
        host.terminate_media();
        stop_all();
      }
      return;
    }
    if(!state.enabled())return;
    const auto now=GetTickCount64();
    if(agent.process && !agent.alive()){
      host.terminate_media();
      if(agent.exited("unattended agent")==42){revoke();return;}
      state.clear_session();
    }
    if(!agent.process){
      if(now<agent.retry.due)return;
      state.clear_session(); // Never attach a new host to the previous local token.
      try{
        agent.start(dir,L"--unattended-agent");
        agentDeadline=now+60000;
      }catch(const std::system_error& e){
        agent.retry.failed(now);
        log_error(e.what());
      }
      return;
    }
    DWORD id=unattended_target(state.record->ownerSid,true);
    if(host.process && host.session!=id && !awaiting_disconnect(state.record->ownerSid))host.terminate_media();
    if(host.process && !host.alive())host.exited("media host");
    if(!present(state.config)){
      if(host.process)host.terminate_media();
      if(now>=agentDeadline){
        log_error("Unattended agent did not publish host.conf within 60s");
        stop_all();agent.retry.failed(now);
      }
      return;
    }
    if(!id || host.process || now<host.retry.due || !changes.settled(now))return;
    try{
      const string data=read_state(state.config);
      const auto line=data.find('\n');
      unsigned port=0;
      // A partially published or malformed config is never a launch request.
      if(line==string::npos || !local_endpoint(data.substr(0,line),port) ||
         !local_secret(data.substr(line+1,43)) ||
         (data.substr(line+44)!="\npublic\n" && data.substr(line+44)!="\npublic"))
        fail("invalid agent host.conf",ERROR_INVALID_DATA);
      if(agent.alive())start_host({id,state.record->ownerSid,true,changes});
    }catch(const std::system_error& e){
      host.retry.failed(now);
      log_error(e.what());
    }
  }
};
} // namespace supervisor
