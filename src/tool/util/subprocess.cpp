#include "xibe/tool/util/subprocess.hpp"
#include "xibe/tool/registry.hpp"
#include "xibe/tool/util/utf8.hpp"
#include "xibe/io/fsm.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#include <vector>

#include "xibe/tool/util/exec.hpp"   // run_child: the one supervise loop
#include <maya/runtime.hpp>                // windows command-line helpers

namespace xibe::tools::util {

namespace {

// Terminal line-discipline + UTF-8 repair, applied to EVERY byte that
// leaves the subprocess runners — live progress snapshots and the final
// captured output alike. The live path is the one that used to leak raw
// escapes: bash progress snapshots went straight to the UI card, so a
// child that thought it owned a tty (ls --color, cargo, top -b, anything
// probing with DECSTBM/SGR) painted its CSI parameter bytes as literal
// glyphs ("[1;24r" → stray "r" cells), which then committed to native
// scrollback — the reported per-frame corruption during bash tool use.
std::string clean_capture(std::string s) {
    return to_valid_utf8(strip_terminal_controls(s));
}

// ── Windows 中文 / UTF-8 环境注入 ────────────────────────────────────────
// 所有子进程注入 PYTHONUTF8=1 / PYTHONIOENCODING=utf-8（ChildRun::env 叠加在父
// 环境上；Windows 上重名变量取第一条，所以这两项必须是我们给的唯一来源）。
// XIBE_SHELL_ENCODING=off|gbk 或旧名 AGENTTY_SHELL_ENCODING 可关闭注入。
const char* shell_encoding_setting() {
    if (const char* e = std::getenv("XIBE_SHELL_ENCODING"); e && e[0]) return e;
    if (const char* e = std::getenv("AGENTTY_SHELL_ENCODING"); e && e[0]) return e;
    return nullptr;
}

std::vector<std::pair<std::string, std::string>> shell_encoding_env() {
    if (const char* e = shell_encoding_setting()) {
        const std::string v{e};
        if (v == "off" || v == "gbk") return {};
    }
    return {{"PYTHONUTF8", "1"}, {"PYTHONIOENCODING", "utf-8"}};
}

// cmd.exe 本身按控制台代码页（中文 Windows=936）解释命令里的 CJK 字节 ⇒ 只有
// 命令串含非 ASCII 时才前置 `chcp 65001>nul &`（纯 ASCII 命令保持控制台原样，
// 避免改变 GBK .bat/.cmd 文件的解析方式）。
std::string shell_encoding_prefix(const std::string& cmd) {
    if (const char* e = shell_encoding_setting()) {
        const std::string v{e};
        if (v == "off" || v == "gbk") return {};
    }
    for (unsigned char c : cmd)
        if (c >= 0x80) return "chcp 65001>nul & ";
    return {};
}

} // namespace

namespace {

// One supervise loop for every child xibe runs: run_child (exec.cpp) on
// jaal's native process. This only maps the options across. `win_cmdline`,
// when set, is the verbatim Windows command line.
SubprocessResult run_via_child(std::vector<std::string> argv, const SubprocessOptions& opts,
                               std::string win_cmdline = {}) {
    ChildRun run;
    run.argv = std::move(argv);
    run.cwd = opts.cwd;
    // Encoding overrides for every child, shell or argv form.
    run.env = shell_encoding_env();
    for (const auto& kv : opts.env) run.env.push_back(kv);
    run.windows_command_line = std::move(win_cmdline);
    run.idle = opts.timeout;
    run.wall = [&]() -> std::chrono::seconds {
        // $XIBE_TOOL_HARD_TIMEOUT_SECS overrides for the whole process;
        // 0 switches the ceiling off.
        if (const char* e = std::getenv("XIBE_TOOL_HARD_TIMEOUT_SECS"); e && e[0]) {
            char* end = nullptr;
            const long v = std::strtol(e, &end, 10);
            if (end != e && v >= 0) return std::chrono::seconds{v};
        }
        if (opts.hard_timeout.count() > 0) return opts.hard_timeout;
        if (opts.timeout.count() <= 0)     return std::chrono::seconds::zero();
        return std::max<std::chrono::seconds>(opts.timeout * 20, std::chrono::minutes{10});
    }();
    run.max_output_bytes = opts.max_bytes;
    run.stop_requested   = opts.stop_requested;
    run.stdin_data       = opts.stdin_data;
    run.split_stderr     = opts.split_stderr;
    if (opts.on_progress)
        run.on_progress = [&opts](std::string_view raw) { opts.on_progress(clean_capture(std::string{raw})); };
    if (opts.spawner) {
        run.spawn_adopted = [&opts](int out_fd, int err_fd, int in_fd) {
            auto c = opts.spawner(opts, out_fd, err_fd, in_fd);
            AdoptedChild a;
            a.pid   = c.pid;
            a.pidfd = c.pidfd;
            if (c.pid < 0) a.error = c.error.empty() ? "sandbox spawner failed" : c.error;
            a.supervisor_fd  = c.supervisor_fd;
            a.service_broker = std::move(c.service);
            a.keepalive      = std::move(c.keepalive);
            a.kill_tree      = std::move(c.kill_tree);
            return a;
        };
    }

    auto c = run_child(run);
    SubprocessResult r;
    r.started     = c.started;
    r.start_error = c.start_error;
    r.output      = clean_capture(std::move(c.output));
    if (opts.split_stderr) r.err = clean_capture(std::move(c.err));
    r.truncated   = c.truncated;
    r.timed_out   = c.timed_out_idle || c.timed_out_wall;
    r.hard_capped = c.timed_out_wall;
    r.exit_code   = c.exited ? c.exit_code : 128 + c.signal;
    return r;
}

} // namespace

SubprocessResult Subprocess::run(SubprocessOptions opts) {
    SubprocessResult r;

    // Build a final command line appropriate for this platform.
#ifdef _WIN32
    namespace pf = maya::platform;
    std::string cmdline;
    if (const std::string* sh = opts.shell_if()) {
        cmdline = pf::cmd_command_line(shell_encoding_prefix(*sh) + *sh);
    } else {
        const std::vector<std::string>& av = *opts.argv_if();
        if (av.empty()) {
            r.started = false; r.start_error = "empty command"; return r;
        }
        // CreateProcess cannot start a .cmd/.bat (npx, npm, yarn); those go
        // through cmd.exe.
        cmdline = pf::join_command_line(av);
        if (pf::resolves_to_batch(av[0])) cmdline = pf::cmd_command_line(cmdline);
    }
    // No trailing "no command specified" arm: the variant has exactly two
    // alternatives, so shell_if() being null means argv_if() is not.
    const std::string prog = opts.shell_if() ? std::string{"cmd.exe"} : (*opts.argv_if())[0];
    return run_via_child({prog}, opts, std::move(cmdline));
#else
    // Exactly two alternatives, so the null check on one IS the other:
    // there is no "neither form set" arm to write, because that state no
    // longer exists. The old chain ended in a `"no command specified"`
    // runtime error for a condition the type now rules out.
    if (const std::string* sh = opts.shell_if()) {
        // Shell form: pass the whole command string as the single sh -c
        // argument. The runner sets up sh "-c" "<cmd>" itself; no
        // additional quoting needed (and we don't want any — the user
        // passed shell syntax expecting it to be parsed verbatim).
        return run_via_child({"sh", "-c", *sh}, opts);
    }
    const std::vector<std::string>& av = *opts.argv_if();
    if (av.empty()) {
        r.started = false; r.start_error = "empty command"; return r;
    }
    // argv form: exec directly with no shell in the loop. Preserves
    // every byte of every arg, which is what callers like git_commit
    // (commit messages with $vars / quotes / newlines) actually need.
    return run_via_child(av, opts);
#endif
}

// ── Convenience wrappers ────────────────────────────────────────────────
//
// For xibe's own helpers (git for checkpoints, keyring, hooks). No live
// progress: these are not tool calls, so nobody is watching a card.

SubprocessResult run_command_s(const std::string& cmd,
                               std::size_t max_bytes,
                               std::chrono::seconds timeout) {
    SubprocessOptions opts;
    opts.command     = SubprocessOptions::Shell{cmd};
    opts.max_bytes   = max_bytes;
    opts.timeout     = timeout;
    return Subprocess::run(std::move(opts));
}

SubprocessResult run_argv_s(const std::vector<std::string>& argv,
                            std::size_t max_bytes,
                            std::chrono::seconds timeout) {
    SubprocessOptions opts;
    opts.command     = SubprocessOptions::Argv{argv};
    opts.max_bytes   = max_bytes;
    opts.timeout     = timeout;
    return Subprocess::run(std::move(opts));
}

std::string legacy_format(const SubprocessResult& r, std::chrono::seconds timeout) {
    if (!r.started) return "[" + r.start_error + "]";
    std::string o = r.output;
    if (r.truncated) o += "\n[output truncated]";
    if (r.hard_capped) {
        // It was still producing output when we stopped it, so the useful
        // next step is more time or a background session -- not the hunt for
        // a hang that "timed out" would send the model on.
        o += "\n[stopped at the wall-clock ceiling while still producing "
             "output. It was not stuck. Re-run with a larger `timeout`, or "
             "start it with `process_start` and poll it, which is the right "
             "shape for anything long-running.]";
    } else if (r.timed_out) {
        o += "\n[no output for " + std::to_string(timeout.count())
           + "s, so it was stopped. The clock measures SILENCE, not total "
             "runtime -- a long build that keeps printing is never cut off. "
             "If it is legitimately quiet for a while, raise `timeout`.]";
    } else if (r.exit_code != 0) {
        o += "\n[exit code " + std::to_string(r.exit_code) + "]";
    }
    return o;
}

std::string run_command(const std::string& cmd,
                        std::size_t max_bytes,
                        std::chrono::seconds timeout) {
    return legacy_format(run_command_s(cmd, max_bytes, timeout), timeout);
}

std::string run_argv(const std::vector<std::string>& argv,
                     std::size_t max_bytes,
                     std::chrono::seconds timeout) {
    return legacy_format(run_argv_s(argv, max_bytes, timeout), timeout);
}

} // namespace xibe::tools::util
