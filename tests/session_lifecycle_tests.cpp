#include "../apps/windows-host/service_lifecycle.hpp"
#include <cstdlib>
#include <iostream>

#define CHECK(value) do { \
  if (!(value)) { std::cerr << "Failed line " << __LINE__ << '\n'; return 1; } \
} while (0)

int main() {
  using namespace supervisor;

  Caller caller;
  caller.sid = "S-1-5-21-owner";
  caller.session = 7;
  caller.image = CallerImage::management;
  Enrollment first;
  first.ownerSid = caller.sid;
  CHECK(first_time_enrollment_allowed(caller, first, false, 7));
  CHECK(!first_time_enrollment_allowed(caller, first, false, 8));
  first.ownerSid = "S-1-5-21-other";
  CHECK(!first_time_enrollment_allowed(caller, first, false, 7));
  first.ownerSid = caller.sid;
  caller.admin = true;
  CHECK(!first_time_enrollment_allowed(caller, first, false, 7));

  CHECK(attended_must_suspend_unattended(true, true, true));
  CHECK(attended_must_suspend_unattended(false, true, false));
  CHECK(!attended_must_suspend_unattended(false, false, false));
  CHECK(unattended_restore_ready(true, false, false, false));
  CHECK(!unattended_restore_ready(true, true, false, false));
  CHECK(!unattended_restore_ready(false, false, false, false));

  std::cout << "Session lifecycle policy checks passed\n";
  return 0;
}
