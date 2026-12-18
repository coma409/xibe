// xibe::memory_link — see include/xibe/io/memory_link.hpp.

#include "xibe/io/memory_link.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <system_error>

#include <nlohmann/json.hpp>

#include "xibe/util/home_dir.hpp"
#include "xibe/util/user_root.hpp"

namespace xibe::memory_link {

namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

[[nodiscard]] std::string path_utf8(const fs::path& p) {
    const auto u8 = p.u8string();
    return {reinterpret_cast<const char*>(u8.data()), u8.size()};
}

[[nodiscard]] fs::path expand_home(const fs::path& p) {
    const auto s = p.generic_string();
    if (s == "~" || s.starts_with("~/")) {
        const auto h = util::home_dir_or_empty();
        if (!h.empty()) return s == "~" ? h : h / s.substr(2);
    }
    return p;
}

[[nodiscard]] bool looks_remote(std::string_view s) {
    if (s.starts_with("git+")) s.remove_prefix(4);
    return s.starts_with("git@") || s.find("://") != std::string_view::npos;
}

[[nodiscard]] std::string strip_git_plus(std::string s) {
    if (s.starts_with("git+")) s.erase(0, 4);
    return s;
}

[[nodiscard]] std::string fnv_hex(std::string_view s) {
    std::uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) { out[static_cast<std::size_t>(i)] = kHex[h & 0xF]; h >>= 4; }
    return out;
}

[[nodiscard]] std::string slug_for(const Config& cfg, std::string_view source) {
    std::string base = cfg.name;
    if (base.empty()) {
        auto slash = source.find_last_of("/\\");
        base = std::string{slash == std::string_view::npos ? source : source.substr(slash + 1)};
        if (base.ends_with(".git")) base.resize(base.size() - 4);
    }
    std::string safe;
    for (unsigned char c : base) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || c == '-' || c == '_')
            safe.push_back(static_cast<char>(c));
    }
    if (safe.empty()) safe = "memory-" + fnv_hex(source);
    return safe;
}

[[nodiscard]] Manifest load_manifest(const fs::path& root, std::string& error) {
    Manifest m;
    const fs::path path = root / "memory-link.json";
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || ec) {
        m.name = path_utf8(root.filename());
        return m;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        error = "cannot read " + path_utf8(path);
        return m;
    }
    try {
        json j;
        f >> j;
        if (!j.is_object()) {
            error = "manifest is not a JSON object: " + path_utf8(path);
            return m;
        }
        auto str = [&](const char* k, const std::string& def = {}) {
            return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : def;
        };
        m.schema       = str("schema");
        m.name         = str("name");
        m.description  = str("description");
        m.entry        = str("entry", "AGENTS.md");
        m.index        = str("index");
        m.write_policy = str("write_policy");
        if (!m.schema.empty() && !m.schema.starts_with("memory-link/")) {
            error = "manifest schema is not memory-link/*: " + m.schema;
            return m;
        }
        if (m.name.empty()) m.name = path_utf8(root.filename());
        if (m.entry.empty()) m.entry = "AGENTS.md";
    } catch (const std::exception& e) {
        error = "manifest parse failed: " + std::string{e.what()};
    }
    return m;
}

} // namespace

fs::path config_path() {
    if (const char* p = std::getenv("XIBE_MEMORY_LINK_CONFIG"); p && *p)
        return fs::path{p};
    const auto root = util::user_root();
    if (!root.empty()) return root / "memory-link.json";
    const auto h = util::home_dir_or_empty();
    return h.empty() ? fs::path{"memory-link.json"} : h / ".xibe" / "memory-link.json";
}

std::optional<Config> load_config(std::string* error) {
    const fs::path p = config_path();
    std::error_code ec;
    if (!fs::exists(p, ec) || ec) return std::nullopt;
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        if (error) *error = "cannot open " + path_utf8(p);
        return std::nullopt;
    }
    try {
        json j;
        f >> j;
        if (!j.is_object()) {
            if (error) *error = "config is not a JSON object";
            return std::nullopt;
        }
        Config cfg;
        cfg.schema = j.value("schema", cfg.schema);
        cfg.name   = j.value("name", "");
        cfg.source = j.value("source", "");
        cfg.cache  = j.value("cache", "");
        cfg.read_only = j.value("read_only", false);
        if (cfg.source.empty()) {
            if (error) *error = "config has no source";
            return std::nullopt;
        }
        return cfg;
    } catch (const std::exception& e) {
        if (error) *error = std::string{"config parse failed: "} + e.what();
        return std::nullopt;
    }
}

bool save_config(const Config& cfg, std::string* error) {
    const fs::path p = config_path();
    json j = {
        {"schema", cfg.schema.empty() ? std::string{kSchema} : cfg.schema},
        {"name", cfg.name},
        {"source", cfg.source},
        {"read_only", cfg.read_only},
    };
    if (!cfg.cache.empty()) j["cache"] = cfg.cache;
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) {
            if (error) *error = "cannot write " + path_utf8(tmp);
            return false;
        }
        f << j.dump(2) << '\n';
        if (!f) {
            if (error) *error = "cannot write " + path_utf8(tmp);
            return false;
        }
    }
    fs::rename(tmp, p, ec);
    if (ec) {
        std::error_code rec;
        fs::remove(p, rec);
        fs::rename(tmp, p, ec);
    }
    if (ec) {
        fs::remove(tmp, ec);
        if (error) *error = "cannot replace " + path_utf8(p);
        return false;
    }
    return true;
}

bool remove_config(std::string* error) {
    std::error_code ec;
    const fs::path p = config_path();
    if (!fs::exists(p, ec)) {
        if (error) *error = "no memory link configured";
        return false;
    }
    fs::remove(p, ec);
    if (ec) {
        if (error) *error = "cannot remove " + path_utf8(p);
        return false;
    }
    return true;
}

State status() {
    State st;
    st.config_path = path_utf8(config_path());
    std::string cfg_err;
    auto cfg = load_config(&cfg_err);
    if (!cfg) {
        if (!cfg_err.empty()) {
            st.configured = true;
            st.error = cfg_err;
        }
        return st;
    }
    st.configured = true;
    st.config = *cfg;
    st.remote = looks_remote(cfg->source);
    std::string src = strip_git_plus(cfg->source);
    if (st.remote) {
        fs::path cache = cfg->cache.empty()
                             ? util::user_root() / "memory-link" / slug_for(*cfg, src)
                             : fs::path{cfg->cache};
        st.root = expand_home(cache).lexically_normal();
        std::error_code ec;
        if (!fs::is_directory(st.root, ec) || ec) {
            st.error = "remote source not synced (" + path_utf8(st.root)
                       + "); run `xibe memory-link sync`";
            return st;
        }
    } else {
        fs::path root = expand_home(fs::path{src});
        std::error_code ec;
        if (root.is_relative()) root = fs::absolute(root, ec);
        std::error_code cec;
        auto canon = fs::weakly_canonical(root, cec);
        if (!cec) root = canon;
        st.root = root;
        if (!fs::is_directory(st.root, ec) || ec) {
            st.error = "memory library directory not found: " + path_utf8(st.root);
            return st;
        }
    }
    st.manifest = load_manifest(st.root, st.error);
    if (!st.error.empty()) return st;
    st.entry = st.root / fs::path{st.manifest.entry};
    std::error_code ec;
    if (!fs::is_regular_file(st.entry, ec) || ec) {
        st.error = "entry file not found: " + path_utf8(st.entry);
        return st;
    }
    if (!st.manifest.index.empty()) {
        st.index = st.root / fs::path{st.manifest.index};
        std::error_code iec;
        if (!fs::exists(st.index, iec)) st.index.clear();
    }
    st.ok = true;
    return st;
}

}  // namespace xibe::memory_link
