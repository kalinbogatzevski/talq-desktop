#include "core/Version.h"

#ifndef TALQ_VERSION
#define TALQ_VERSION "0.0.0"
#endif
#ifndef TALQ_VERSION_NAME
#define TALQ_VERSION_NAME ""
#endif
#ifndef TALQ_BUILD_TS
#define TALQ_BUILD_TS ""
#endif

namespace talq {

const char *appVersion() { return TALQ_VERSION; }
const char *codename()   { return TALQ_VERSION_NAME; }
const char *buildStamp() { return TALQ_BUILD_TS; }

} // namespace talq
