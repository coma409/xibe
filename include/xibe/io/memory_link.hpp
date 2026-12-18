#pragma once
// xibe::memory_link — the Memory Link module: a portable "agent general
// memory library" linker.
//
// A Memory Link is a small JSON file at ~/.xibe/memory-link.json (override:
// $XIBE_MEMORY_LINK_CONFIG) pointing at a memory library, local (a directory)
// or remote (a git URL cached under ~/.xibe/memory-link/). The library itself
// declares what it is and how to enter it in a manifest at its root:
//
//   memory-link.json
//   { "schema": "memory-link/v1", "name": "...", "entry": "AGENTS.md",
//     "index": "Save_Memory/README.md", "write_policy": "..." }
//
// Resolution is purely local: building the prompt reads the local directory
// (or the cached clone), never the network. Remote links are updated only by
// an explicit `xibe memory-link sync`.
//
// Memory Link is a KNOWLEDGE-BASE LINK, not a prompt injector: it only
// locates/validates/syncs the library and exposes its root (`xibe memory-link
// path`/status). Nothing from the library is put into the system prompt —
// Freehand stays light, and the model reads memory files on demand only when
// a task actually needs them.

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace xibe::memory_link {

inline constexpr std::string_view kSchema = "memory-link/v1";

struct Config {
    std::string schema = std::string{kSchema};
    std::string name;
    std::string source;        // local directory, UNC path, or git URL
    std::string cache;         // remote clone dir; empty = ~/.xibe/memory-link/<slug>
    bool        read_only = false;
};

struct Manifest {
    std::string schema;
    std::string name;
    std::string description;
    std::string entry = "AGENTS.md";
    std::string index;
    std::string write_policy;
};

struct State {
    std::string  config_path;
    bool         configured = false;
    bool         ok = false;
    bool         remote = false;
    Config       config;
    Manifest     manifest;
    std::filesystem::path root;
    std::filesystem::path entry;
    std::filesystem::path index;
    std::string  error;
};

// Path of the active config file (~/.xibe/memory-link.json, unless overridden
// by $XIBE_MEMORY_LINK_CONFIG).
[[nodiscard]] std::filesystem::path config_path();

// Load the config file without touching the library. nullopt when there is no
// config; `error` is set when the file exists but cannot be parsed.
[[nodiscard]] std::optional<Config> load_config(std::string* error = nullptr);

[[nodiscard]] bool save_config(const Config& cfg, std::string* error = nullptr);
[[nodiscard]] bool remove_config(std::string* error = nullptr);

// Load the config, resolve the root, read its manifest and validate the entry.
// A missing config returns configured=false; a broken link returns
// configured=true, ok=false, error="...".
[[nodiscard]] State status();

// CLI: `xibe memory-link [status|path|link <source> [--name N] [--cache D]
//        [--read-only]|unlink|sync]`.
int cli(const std::vector<std::string>& args);

}  // namespace xibe::memory_link
