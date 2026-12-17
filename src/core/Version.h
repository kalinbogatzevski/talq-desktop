#pragma once

// The version, its codename and the time of the build, as functions: only Version.cpp is
// compiled with the values. They change with every release build, so a file that had them as
// macros was compiled anew each time, and two of those were the largest files of the app.
namespace talq {

const char *appVersion();    // "1.7.3"
const char *codename();      // "Koleda"; empty without one
const char *buildStamp();    // "1217-1712" (month, day, time); empty without one

} // namespace talq
