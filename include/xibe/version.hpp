#pragma once
// xibe's version, from CMakeLists.txt's project(VERSION).
//
// Only src/version.cpp sees the XIBE_VERSION define. Read it through
// these functions so a version bump recompiles one file, not every TU.

#include <string>

namespace xibe {

// "0.9.38". "0.0.0-dev" on a build that bypasses our CMake.
[[nodiscard]] const char* version() noexcept;

// Local build fingerprint captured by CMake at configure time: git commit
// (short) with "-dirty" when the working tree had changes; "unknown" when
// git was unavailable. Lets a locally built binary be told apart from a
// release download and traced back to the exact source state.
[[nodiscard]] const char* build_stamp() noexcept;

// "xibe/0.9.38", the User-Agent xibe sends.
[[nodiscard]] const std::string& user_agent();

}  // namespace xibe
