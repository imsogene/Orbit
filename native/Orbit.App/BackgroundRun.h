#pragma once
// Orbit.exe --scheduled-check / --autopilot: what the Task Scheduler tasks run, with no window
// (native/RELEASE_PLAN.md §1). If an Orbit window is open, nothing is done (you're here, not away).
#include <string>

#include "orbit/json.h"

namespace orbit::app {

// UI thread, from App::OnLaunched. Works on a thread; exits the app when done (after showing the
// check's notice for a few seconds).
void run_background_job(const std::wstring& arg);

// The scheduled check itself (Dashboard.check_all + scheduled_finished): the Drivers, Updates,
// Startup and Cleanup scans, run the way their pages run them, their results recorded (dash), and
// the notice's words. Worker thread.
struct CheckOutcome {
    std::wstring title, text;
    int attention = 0;
};
CheckOutcome scheduled_check(Json& settings);

}  // namespace orbit::app
