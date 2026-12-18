// xibe::tools::run_python — see the header.

#include "xibe/tool/run_python.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "xibe/tool/util/subprocess.hpp"

namespace xibe::tools::run_python {

namespace {

namespace fs = std::filesystem;

constexpr int kMaxTimeoutSec = 600;
constexpr int kDefaultTimeoutSec = 120;

// Which Python runs the script.
//
// Order matters and is the only interesting decision in this file:
//   1. XIBE_PYTHON (legacy AGENTTY_PYTHON) — an absolute path, wins over
//      everything. The escape hatch for a venv or a second interpreter.
//   2. `python.exe` / `python3.exe` on PATH.
//   3. A bare `python` as a last resort.
std::vector<std::string> python_candidates() {
    std::vector<std::string> out;
    for (const char* env_name : {"XIBE_PYTHON", "AGENTTY_PYTHON"}) {
        if (const char* e = std::getenv(env_name); e && e[0]) out.emplace_back(e);
    }

    // PATH scan: no shell involved, so no `where` quoting to get wrong.
    if (const char* p = std::getenv("PATH")) {
        std::string path{p};
        std::size_t i = 0;
        while (i <= path.size()) {
            const std::size_t j = path.find(';', i);
            const std::string dir = path.substr(i, j == std::string::npos ? std::string::npos : j - i);
            if (!dir.empty()) {
                for (const char* exe : {"python.exe", "python3.exe"}) {
                    const fs::path cand = fs::path{dir} / exe;
                    std::error_code ec;
                    if (fs::is_regular_file(cand, ec)) out.emplace_back(cand.string());
                }
            }
            if (j == std::string::npos) break;
            i = j + 1;
        }
    }
    out.emplace_back("python");
    return out;
}

// Scripts are kept for `path` re-runs, but not forever: drop files older
// than a week and cap the directory at 400 scripts.
void prune_scripts(const fs::path& dir) {
    std::error_code ec;
    const auto keep = std::chrono::hours{24 * 7};
    const auto now = fs::file_time_type::clock::now();
    struct Entry { fs::path p; fs::file_time_type mt; };
    std::vector<Entry> files;
    for (fs::directory_iterator it{dir, ec}, end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec) || fec) continue;
        if (it->path().extension() != ".py") continue;
        const auto mt = fs::last_write_time(it->path(), fec);
        if (fec) continue;
        if (now - mt > keep) {
            fs::remove(it->path(), fec);
            continue;
        }
        files.push_back({it->path(), mt});
    }
    constexpr std::size_t kKeepMax = 400;
    if (files.size() > kKeepMax) {
        std::sort(files.begin(), files.end(),
                  [](const Entry& a, const Entry& b) { return a.mt < b.mt; });
        for (std::size_t i = 0; i + kKeepMax < files.size(); ++i)
            fs::remove(files[i].p, ec);
    }
}

// Scripts live outside the project so a Python call leaves no trace in the
// user's diff review. The system temp dir is the first choice, but xibe's
// sandbox only lets a tool WRITE where the workspace is, so the fallback is
// `<cwd>/.xibe/tmp/run_python` (inside the workspace). Both are tried in order.
// The filename may come from the model, so it is reduced to a safe stem.
fs::path script_path(const std::string& name, const std::string& cwd, bool& ok) {
    ok = false;
    std::error_code ec;
    std::vector<fs::path> roots;
    if (fs::path t = fs::temp_directory_path(ec); !ec) roots.push_back(t / "xibe-run_python");
    if (!cwd.empty()) roots.push_back(fs::path{cwd} / ".xibe" / "tmp" / "run_python");

    fs::path dir;
    for (const auto& candidate : roots) {
        fs::create_directories(candidate, ec);
        if (!ec) { dir = candidate; break; }
    }
    if (dir.empty()) return {};
    prune_scripts(dir);

    std::string stem;
    for (const char c : name) {
        if (stem.size() >= 48) break;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_')
            stem.push_back(c);
    }
    if (stem.empty()) {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        stem = "script-" +
               std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
    }
    ok = true;
    return dir / (stem + ".py");
}

// UTF-8, no BOM, LF — Python 3 reads source as UTF-8 by default.
bool write_script(const fs::path& p, const std::string& code) {
    std::ofstream f{p, std::ios::binary | std::ios::trunc};
    if (!f) return false;
    f.write(code.data(), static_cast<std::streamsize>(code.size()));
    return static_cast<bool>(f);
}

}  // namespace

const ToolDef& def() {
    static const ToolDef d = [] {
        ToolDef t;
        t.name.value = std::string{kName};
        t.description =
            "Run a Python script and return its output. Use this INSTEAD of `shell` whenever the "
            "job has JSON, quotes, Chinese text, regex, or more than one step: put the whole script "
            "in `code` and the quoting problems of a shell command line disappear (the script is "
            "written to a file as UTF-8 and run with `-X utf8`, so Chinese literals and file paths "
            "work). Re-run an earlier script with `path` instead of resending `code`. "
            "Only the standard library is guaranteed; a third-party import may not be installed. "
            "Bash/CI-style one-liners (`git status`, `dir`) still belong in `shell` — this tool is "
            "for logic, not for wrapping commands. Output is stdout+stderr, capped; the exit code is "
            "reported when non-zero. Interpreter: $XIBE_PYTHON, else python.exe/python3.exe on "
            "PATH, else bare python. Scripts are kept for 7 days for `path` reuse. "
            "PowerShell 5.1 writes redirected stdout in the OEM code page (GBK on zh-CN): read "
            "bytes and decode 'gbk' (or set [Console]::OutputEncoding=[Text.Encoding]::UTF8 "
            "first) instead of text=True.";
        t.input_schema = {
            {"type", "object"},
            {"properties",
             {{"code",
               {{"type", "string"},
                {"description", "The whole Python script. Mutually exclusive with `path`."}}},
              {"path",
               {{"type", "string"},
                {"description",
                 "Re-run an already-written script: the path a previous call reported. "
                 "Mutually exclusive with `code`."}}},
              {"name",
               {{"type", "string"},
                {"description",
                 "Optional file stem for the script, letters/digits/-_ only (e.g. `check_json`). "
                 "Defaults to a timestamp."}}},
              {"timeout_sec",
               {{"type", "integer"},
                {"description",
                 "Idle timeout in seconds (the clock measures SILENCE, so a chatty long job is "
                 "never cut off). Default 120, max 600."}}},
              {"cwd",
               {{"type", "string"},
                {"description",
                 "Working directory for the script. Defaults to the session workspace."}}}}},
            // json::array(), not {}: an empty braced list is null in nlohmann,
            // and a provider that validates the schema rejects "required": null.
            {"required", nlohmann::json::array()},
        };
        t.origin = ToolOrigin::Native;
        // Exec: the model chooses what the subprocess does, so this tool is
        // serialised against every other effect, same as `shell`.
        t.effects = EffectSet{Effect::Exec};
        t.scheduling_effects = t.effects;
        t.max_output_chars = 30'000;
        t.output_truncation = OutputTruncation::HeadTail;
        t.timeout = std::chrono::milliseconds{120'000};

        t.execute = [](const maya::unlocked&, const nlohmann::json& args,
                       const CallContext& ctx) -> ExecResult {
            if (!args.is_object())
                return std::unexpected(ToolError::invalid_args("arguments must be an object"));

            std::string code;
            std::string path_in;
            std::string name;
            int timeout_sec = kDefaultTimeoutSec;
            std::string cwd;
            if (args.contains("code") && args["code"].is_string()) code = args["code"].get<std::string>();
            if (args.contains("path") && args["path"].is_string()) path_in = args["path"].get<std::string>();
            if (args.contains("name") && args["name"].is_string()) name = args["name"].get<std::string>();
            if (args.contains("cwd") && args["cwd"].is_string()) cwd = args["cwd"].get<std::string>();
            if (args.contains("timeout_sec")) {
                if (!args["timeout_sec"].is_number_integer())
                    return std::unexpected(ToolError::invalid_args("timeout_sec must be an integer"));
                timeout_sec = args["timeout_sec"].get<int>();
            }
            if (timeout_sec <= 0) timeout_sec = kDefaultTimeoutSec;
            if (timeout_sec > kMaxTimeoutSec) timeout_sec = kMaxTimeoutSec;

            if (code.empty() && path_in.empty())
                return std::unexpected(ToolError::invalid_args(
                    "give `code` (the script) or `path` (an existing script to re-run)"));
            if (!code.empty() && !path_in.empty())
                return std::unexpected(ToolError::invalid_args(
                    "`code` and `path` are mutually exclusive"));

            // ── the script on disk ───────────────────────────────────────
            fs::path script;
            if (!path_in.empty()) {
                std::error_code ec;
                script = fs::path{path_in};
                if (!fs::is_regular_file(script, ec))
                    return std::unexpected(ToolError::not_found(path_in));
            } else {
                bool ok = false;
                const std::string base = cwd.empty() ? fs::current_path().string() : cwd;
                script = script_path(name, base, ok);
                if (!ok)
                    return std::unexpected(ToolError::io(
                        "cannot create a script directory: neither the system temp dir nor " +
                        base + "\\.xibe\\tmp\\run_python is writable"));
                if (!write_script(script, code))
                    return std::unexpected(ToolError::io("cannot write " + script.string()));
            }

            // ── the interpreter ──────────────────────────────────────────
            const auto candidates = python_candidates();
            if (candidates.empty())
                return std::unexpected(ToolError::spawn(
                    "no Python interpreter found: set XIBE_PYTHON to an absolute python.exe, "
                    "or put python.exe on PATH"));
            const std::string py = candidates.front();

            // `-X utf8`: the source is UTF-8 and so is stdout, regardless of
            // the console code page. `-u`: unbuffered, so a crash still shows
            // the prints that led to it.
            std::vector<std::string> argv{py, "-X", "utf8", "-u", script.string()};

            util::SubprocessOptions opts;
            opts.command = util::SubprocessOptions::Argv{argv};
            opts.timeout = std::chrono::seconds{timeout_sec};
            opts.max_bytes = 30'000;
            if (!cwd.empty()) {
                std::error_code ec;
                if (!fs::is_directory(cwd, ec))
                    return std::unexpected(ToolError::not_a_directory(cwd));
                opts.cwd = cwd;
            }
            if (ctx.progress) opts.on_progress = ctx.progress;

            auto r = util::Subprocess::run(std::move(opts));
            if (!r.started)
                return std::unexpected(ToolError::spawn(
                    "cannot start " + py + ": " + r.start_error));

            std::string text = r.output;
            if (text.empty() && r.exit_code == 0) text = "(no output)";
            if (r.timed_out)
                text += "\n[no output for " + std::to_string(timeout_sec) +
                        "s, so it was stopped. Raise `timeout_sec` if the script is legitimately quiet.]";
            if (r.truncated) text += "\n[output truncated]";
            if (r.exit_code != 0)
                text += "\n[exit code " + std::to_string(r.exit_code) + "]";
            text += "\n[script: " + script.string() + "]";

            ToolOutput o;
            o.text = std::move(text);
            return o;
        };
        return t;
    }();
    return d;
}

}  // namespace xibe::tools::run_python
