// The one TU compiled with -DXIBE_VERSION. See xibe/version.hpp.

#include "xibe/version.hpp"

#ifndef XIBE_VERSION
#define XIBE_VERSION "0.0.0-dev"
#endif
#ifndef XIBE_BUILD_STAMP
#define XIBE_BUILD_STAMP "unknown"
#endif

namespace xibe {

const char* version() noexcept { return XIBE_VERSION; }
const char* build_stamp() noexcept { return XIBE_BUILD_STAMP; }

const std::string& user_agent() {
    static const std::string ua = "xibe/" XIBE_VERSION;
    return ua;
}

}  // namespace xibe
