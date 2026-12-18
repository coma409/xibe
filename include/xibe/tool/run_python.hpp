#pragma once
// xibe::tools::run_python — the `run_python` tool: hand the model one step
// from "write a bit of Python" to "the output of that Python".
//
// Why it exists: the `shell` tool is a command LINE. Anything with JSON,
// quotes, Chinese literals, regex or more than one step has to survive
// cmd.exe quoting, then PowerShell quoting, then Python's own string parsing —
// three layers that fail in ways the error message does not explain (a quote
// eaten by cmd shows up as a SyntaxError in Python). Writing the script to a
// file first removes all three: the file is UTF-8, Python 3 source is UTF-8,
// and the only quoting left is one argv element.
//
// Deliberately a NATIVE tool next to `question`: mcp-cpp's toolset has no
// Python entry point (and no notion of "which interpreter on this machine"),
// so there is nothing to wrap.
//
// The run reuses util::Subprocess — the same supervise loop, output cap,
// idle/wall deadlines and UTF-8 repair every other tool call goes through, and
// the same PYTHONUTF8/PYTHONIOENCODING environment the shell tool gets.

#include <string_view>

#include "xibe/tool/registry.hpp"

namespace xibe::tools::run_python {

inline constexpr std::string_view kName = "run_python";

// The ToolDef, appended to the native registry.
[[nodiscard]] const ToolDef& def();

}  // namespace xibe::tools::run_python
