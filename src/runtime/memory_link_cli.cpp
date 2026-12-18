// xibe memory-link — CLI for the Memory Link module.

#include "xibe/io/memory_link.hpp"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "xibe/tool/util/subprocess.hpp"

namespace xibe::memory_link {

namespace {

namespace fs = std::filesystem;

[[nodiscard]] std::string strip_git_plus(std::string s) {
    if (s.starts_with("git+")) s.erase(0, 4);
    return s;
}

void print_state(const State& st) {
    if (!st.configured)
        std::printf("Memory Link: not configured (%s)\n", st.config_path.c_str());
    else if (!st.ok)
        std::printf("Memory Link: configured but unavailable\n  config: %s\n  source: %s\n  error: %s\n",
                    st.config_path.c_str(), st.config.source.c_str(), st.error.c_str());
    else
        std::printf("Memory Link: OK\n  name: %s\n  config: %s\n  source: %s\n  root: %s\n"
                    "  mode: %s\n  entry: %s\n  index: %s\n",
                    st.manifest.name.c_str(), st.config_path.c_str(), st.config.source.c_str(),
                    st.root.string().c_str(), st.config.read_only ? "read-only" : "read-write",
                    st.entry.string().c_str(),
                    st.index.empty() ? "(none)" : st.index.string().c_str());
}

int sync_remote(const State& st) {
    if (!st.configured) {
        std::fprintf(stderr, "memory-link: not configured; run `xibe memory-link link <source>`\n");
        return 1;
    }
    if (!st.remote) {
        std::printf("memory-link: local source — nothing to sync (%s)\n", st.root.string().c_str());
        return 0;
    }
    const std::string src = strip_git_plus(st.config.source);
    std::error_code ec;
    if (st.root.has_parent_path()) fs::create_directories(st.root.parent_path(), ec);
    using namespace xibe::tools::util;
    SubprocessOptions o;
    if (fs::is_directory(st.root, ec)) {
        o.command = SubprocessOptions::Argv{{"git", "-C", st.root.string(), "pull", "--ff-only"}};
    } else {
        o.command = SubprocessOptions::Argv{{"git", "clone", "--depth", "1", src, st.root.string()}};
    }
    o.timeout = std::chrono::seconds{120};
    o.env = {{"GIT_TERMINAL_PROMPT", "0"}, {"GIT_OPTIONAL_LOCKS", "0"}};
    auto r = Subprocess::run(std::move(o));
    if (!r.started) {
        std::fprintf(stderr, "memory-link: cannot start git: %s\n", r.start_error.c_str());
        return 1;
    }
    if (!r.output.empty()) std::fputs(r.output.c_str(), stdout);
    if (r.exit_code != 0) {
        std::fprintf(stderr, "memory-link: git sync failed (exit %d)\n", r.exit_code);
        return 1;
    }
    const State after = status();
    print_state(after);
    return after.ok ? 0 : 1;
}

} // namespace

int cli(const std::vector<std::string>& args) {
    const std::string cmd = args.empty() ? "status" : args[0];
    if (cmd == "status" || cmd == "--help" || cmd == "-h") {
        if (cmd != "status") {
            std::printf("usage: xibe memory-link [status|path|link <source> [--name N]"
                        " [--cache D] [--read-only]|unlink|sync]\n");
            return 0;
        }
        const State st = status();
        print_state(st);
        return st.configured && !st.ok ? 1 : 0;
    }
    if (cmd == "path") {
        const State st = status();
        if (!st.configured || !st.ok) {
            std::fprintf(stderr, "memory-link: %s\n",
                         st.configured ? st.error.c_str() : "not configured");
            return 1;
        }
        std::printf("%s\n", st.root.string().c_str());
        return 0;
    }
    if (cmd == "unlink") {
        std::string err;
        if (!remove_config(&err)) {
            std::fprintf(stderr, "memory-link: %s\n", err.c_str());
            return 1;
        }
        std::printf("memory-link: unlinked (%s removed)\n", config_path().string().c_str());
        return 0;
    }
    if (cmd == "sync") return sync_remote(status());
    if (cmd == "link") {
        if (args.size() < 2) {
            std::fprintf(stderr, "usage: xibe memory-link link <local-dir|git-url>"
                                 " [--name N] [--cache DIR] [--read-only]\n");
            return 2;
        }
        Config cfg;
        cfg.source = args[1];
        for (std::size_t i = 2; i < args.size(); ++i) {
            if (args[i] == "--name" && i + 1 < args.size()) cfg.name = args[++i];
            else if (args[i] == "--cache" && i + 1 < args.size()) cfg.cache = args[++i];
            else if (args[i] == "--read-only") cfg.read_only = true;
            else {
                std::fprintf(stderr, "memory-link: unknown option %s\n", args[i].c_str());
                return 2;
            }
        }
        std::string err;
        if (!save_config(cfg, &err)) {
            std::fprintf(stderr, "memory-link: %s\n", err.c_str());
            return 1;
        }
        State st = status();
        print_state(st);
        if (st.configured && !st.ok
            && st.error.starts_with("remote source not synced")) {
            std::printf("  next: xibe memory-link sync\n");
            return 0;
        }
        if (!st.ok) {
            std::string uerr;
            remove_config(&uerr);
            std::fprintf(stderr, "memory-link: invalid target; config removed\n");
            return 1;
        }
        return 0;
    }
    std::fprintf(stderr, "memory-link: unknown command %s\n", cmd.c_str());
    return 2;
}

}  // namespace xibe::memory_link
