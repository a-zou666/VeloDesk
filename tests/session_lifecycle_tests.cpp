#include "../apps/windows-host/service_lifecycle.hpp"
#include <cstdlib>
#include <iostream>

#define CHECK(value) do { \
  if (!(value)) { std::cerr << "Failed line " << __LINE__ << '\n'; return 1; } \
} while (0)

constexpr int policy_checks() {
  using namespace supervisor;

  CallerIdentity caller;
  caller.sid = "S-1-5-21-owner";
  caller.session = 7;
  caller.image = CallerImage::management;
  Enrollment first;
  first.ownerSid = caller.sid;
  const Session console{3,WTSActive,Station::console,caller.sid};
  const Session winlogon{3,WTSConnected,Station::console,{},true};
  const Session busy{3,WTSActive,Station::console,"other"};
  const Session remote{7,WTSActive,Station::rdp,caller.sid};
  const Session disconnected{1,WTSDisconnected,Station::rdp,caller.sid};
  const Session stranger{8,WTSActive,Station::rdp,"other"};
  CHECK(select_unattended_target(caller.sid,console,{remote,disconnected},true)==3);
  CHECK(select_unattended_target(caller.sid,winlogon,{disconnected,remote},true)==7);
  CHECK(select_unattended_target(caller.sid,winlogon,{disconnected},true)==1);
  CHECK(select_unattended_target(caller.sid,winlogon,{remote},false)==7);
  CHECK(select_unattended_target(caller.sid,winlogon,{stranger},true)==3);
  CHECK(!select_unattended_target(caller.sid,winlogon,{},false));
  CHECK(!select_unattended_target(caller.sid,busy,{stranger},true));
  CHECK(!select_unattended_target(caller.sid,{3,WTSConnected,Station::console,{}},{},true));
  CHECK(!select_unattended_target(caller.sid,{},{{1,WTSDisconnected,Station::unknown,caller.sid}},true));

  const DWORD interactive=interactive_session(remote,caller.sid,console.id);
  CHECK(interactive==caller.session);
  CHECK(!interactive_session(stranger,caller.sid,console.id));
  CHECK(!interactive_session(disconnected,caller.sid,console.id));
  CHECK(interactive_session(disconnected,caller.sid,console.id,true)==1);
  CHECK(!interactive_session(console,caller.sid,MAXDWORD));
  CHECK(first_time_enrollment_allowed(caller,first,false,interactive));
  CHECK(!first_time_enrollment_allowed(caller,first,true,interactive));
  CHECK(can_enroll(caller,nullptr,false,interactive));
  CHECK(!can_enroll(caller,nullptr,true,interactive));
  CHECK(can_enroll(caller,&first,false,interactive));
  CHECK(!can_enroll(caller,&first,true,interactive));
  CHECK(!can_enroll(caller,&first,false,console.id));
  Enrollment next=first;
  CHECK(!enrollment_successor(first,next));
  ++next.revision;
  CHECK(enrollment_successor(first,next));
  next.device="different";
  CHECK(!enrollment_successor(first,next));
  next.ownerSid="other";
  CHECK(!can_enroll(caller,&next,false,interactive));
  CHECK(first_time_enrollment_allowed(caller, first, false, 7));
  CHECK(!first_time_enrollment_allowed(caller, first, false, 8));
  first.ownerSid = "S-1-5-21-other";
  CHECK(!first_time_enrollment_allowed(caller, first, false, 7));
  first.ownerSid = caller.sid;
  caller.admin = true;
  CHECK(!first_time_enrollment_allowed(caller, first, false, 7));
  CHECK(can_enroll(caller,nullptr,true,0));

  caller.image=CallerImage::wrapper;
  caller.session=disconnected.id;
  caller.admin=false;
  CHECK(!can_enroll(caller,&first,false,caller.session));
  CHECK(reattach_authorized(caller,disconnected,nullptr,{},0));
  CHECK(reattach_authorized(caller,disconnected,&first,{},0));
  CHECK(!reattach_authorized(caller,disconnected,&next,{},0));
  CHECK(!reattach_authorized(caller,remote,&first,{},0));
  caller.sid="S-1-5-18";
  CHECK(!reattach_authorized(caller,disconnected,nullptr,{},0));
  CHECK(reattach_authorized(caller,disconnected,&first,{},0));
  CHECK(reattach_authorized(caller,disconnected,nullptr,first.ownerSid,1));
  CHECK(!reattach_authorized(caller,disconnected,nullptr,first.ownerSid,3));

  CHECK(session_change(WTS_REMOTE_DISCONNECT)==Change::pending_disconnect);
  CHECK(session_change(WTS_CONSOLE_DISCONNECT)==Change::retire);
  CHECK(session_change(WTS_SESSION_LOGOFF)==Change::retire);
  CHECK(session_change(WTS_CONSOLE_CONNECT)==Change::refresh);
  CHECK(relay_must_stop(R"({"error":"denied"})"));
  CHECK(relay_must_stop(R"({"error":"busy"})"));
  CHECK(relay_must_stop(R"({"error":"recovery_required"})"));
  CHECK(!relay_must_stop(""));
  CHECK(attended_must_suspend_unattended(true, true, true));
  CHECK(attended_must_suspend_unattended(false, true, false));
  CHECK(!attended_must_suspend_unattended(false, false, false));
  CHECK(unattended_restore_ready(true, false, false, false));
  CHECK(!unattended_restore_ready(true, true, false, false));
  CHECK(!unattended_restore_ready(false, false, false, false));
  return 0;
}

static_assert(policy_checks()==0);

int main() {
  using namespace supervisor;
  CHECK(policy_checks()==0);
  ConsoleChanges changes;
  changes.mediaSession=1;
  changes.notify(1,1000,session_change(WTS_REMOTE_DISCONNECT));
  CHECK(changes.pending_disconnect(1,1001));
  CHECK(!changes.pending_disconnect(1,4000));
  CHECK(changes.take_retirements().empty());
  changes.notify(3,1100,session_change(WTS_CONSOLE_DISCONNECT));
  changes.notify(8,1110,session_change(WTS_SESSION_LOGOFF));
  changes.notify(MAXDWORD,1120,session_change(WTS_SESSION_LOGOFF));
  const auto retired=changes.take_retirements();
  CHECK(!retired.contains(1));
  CHECK(retired.contains(3));
  CHECK(retired.contains(8));
  CHECK(changes.take_retirements().empty());
  changes.notify(1,1200,session_change(WTS_SESSION_LOGOFF));
  CHECK(!changes.pending_disconnect(1,1201));
  CHECK(changes.take_retirements().contains(1));

  std::cout << "Session lifecycle policy checks passed\n";
  return 0;
}
