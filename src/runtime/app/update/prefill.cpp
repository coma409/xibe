// prefill.cpp - Settings -> Prefill: what the TUI turn sends before the prompt.
//
// One form pane. The rows are a projection of m.d.persisted.prefill (or the
// XIBE_PREFILL_PROFILE pin), rebuilt after every commit, like Paste.
//
// Picking a profile writes every row (apply_profile); editing any row stores
// the edited config, and the profile row then reports `custom` because it is
// derived (detect_profile), never stored. The same contract as the Sandbox
// posture.
//
// Token costs need files and the tool catalog, so they are measured on a
// worker when the pane opens (PrefillMeasured) and re-totalled here, purely,
// on every toggle. Until the answer lands the gauge says "measuring".
//
// IDENTITY.md approval is two steps (D6): the first Enter shows the file's
// text in the footer, the second approves exactly those bytes on a worker.

#include "xibe/runtime/app/update/internal.hpp"
#include "xibe/runtime/app/update.hpp"

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>

#include <maya/core/overload.hpp>

#include "xibe/domain/prefill_config.hpp"
#include "xibe/prefill/identity_file.hpp"
#include "xibe/prefill/budget.hpp"
#include "xibe/prefill/gather.hpp"
#include "xibe/prefill/policy.hpp"
#include "xibe/prefill/sections.hpp"   // section_note
#include "xibe/runtime/view/helpers.hpp"   // context_window_label
#include "xibe/tool/tool_loading.hpp"    // apply_profile, env_pins
#include "xibe/tool/tool_plan.hpp"       // always_on, with_placement
#include "xibe/util/capped_read.hpp"
#include "xibe/scope/scope.hpp"         // content_hash

namespace pn = xibe::ui::panel;
namespace pf = xibe::prefill;
namespace tp = xibe::tools::plan;
namespace tl = xibe::tools::tool_loading;

namespace xibe::app::detail {

using maya::overload;

namespace {

constexpr std::string_view kProfileRow   = "prefill.profile";
constexpr std::string_view kIdentityRow  = "prefill.identity";
constexpr std::string_view kIdentityFile = "prefill.identity_file";
constexpr std::string_view kSectionPre   = "prefill.section.";
constexpr std::string_view kFormatRow    = "prefill.formatting";
constexpr std::string_view kToolsRow     = "prefill.tools";
constexpr std::string_view kMcpRow       = "prefill.mcp";
constexpr std::string_view kToolPre      = "prefill.tool.";
constexpr std::string_view kOtherRow     = "prefill.tool_other";
constexpr std::string_view kApproveRow   = "prefill.identity_approve";
constexpr std::string_view kLinePre      = "prefill.identity_line.";
constexpr std::string_view kToolProfileRow = "prefill.tool_profile";
// A built-in tool's three places, as stored in a row's choice ids.
constexpr std::string_view kUpFront  = "up";
constexpr std::string_view kOnDemand = "demand";
constexpr std::string_view kOff      = "off";
// Review lines are wrapped here, in code points: the panel would otherwise
// cut a long line at its edge and hide the rest of it.
constexpr std::size_t kReviewWidth = 64;

// One line per row, so the help column can carry the cost after it.
[[nodiscard]] std::string_view section_label(pf::Section s) noexcept {
    switch (s) {
        case pf::Section::FileEditing:        return "file-editing";
        case pf::Section::Shell:              return "shell";
        case pf::Section::OutputFormatting:   return "output-formatting";
        case pf::Section::ToolBatching:       return "tool-batching";
        case pf::Section::SearchStrategy:     return "search-strategy";
        case pf::Section::ContextEconomy:     return "context-economy";
        case pf::Section::BigCodebases:       return "big-codebases";
        case pf::Section::InHouseLanguages:   return "in-house-languages";
        case pf::Section::ConversationMemory: return "conversation-memory";
        case pf::Section::ToolRules:          return "tool-rules";
        case pf::Section::DoingWork:          return "doing-work";
        case pf::Section::OutputRules:        return "output-rules";
        case pf::Section::Environment:        return "environment";
        case pf::Section::SandboxStanza:      return "sandbox";
        case pf::Section::ShellNotes:         return "shell-notes";
        case pf::Section::MemoryTools:        return "memory-tools";
        case pf::Section::AgentsMd:           return "AGENTS.md";
        case pf::Section::ClaudeMd:           return "CLAUDE.md";
        case pf::Section::LearnedMemory:      return "learned memory";
        case pf::Section::Skills:             return "skills";
    }
    std::terminate();
}

[[nodiscard]] std::string_view section_blurb(pf::Section s) noexcept {
    switch (s) {
        case pf::Section::FileEditing:        return "edit over write; never shell file IO";
        case pf::Section::Shell:              return "write for the host shell; native tools";
        case pf::Section::OutputFormatting:   return "GFM tables, LaTeX math";
        case pf::Section::ToolBatching:       return "independent calls in one message";
        case pf::Section::SearchStrategy:     return "grep > structural > semantic";
        case pf::Section::ContextEconomy:     return "bounded reads, spill files";
        case pf::Section::BigCodebases:       return "repo_map first, then go direct";
        case pf::Section::InHouseLanguages:   return "search_docs, imitate real files";
        case pf::Section::ConversationMemory: return "use earlier messages";
        case pf::Section::ToolRules:          return "when and how to call tools";
        case pf::Section::DoingWork:          return "act with tools, never paste";
        case pf::Section::OutputRules:        return "markdown and math";
        case pf::Section::Environment:        return "OS, shell, working folder";
        case pf::Section::SandboxStanza:      return "the walls, inside environment";
        case pf::Section::ShellNotes:         return "per-OS tool hint";
        case pf::Section::MemoryTools:        return "the remember/forget protocol";
        case pf::Section::AgentsMd:           return "global, root and package files";
        case pf::Section::ClaudeMd:           return "user, project and local files";
        case pf::Section::LearnedMemory:      return "facts saved with `remember`";
        case pf::Section::Skills:             return "catalog of skill names";
    }
    std::terminate();
}

// "~4.5k tok" or "~430 tok".
[[nodiscard]] std::string tok(std::size_t n) {
    if (n < 1000) return "~" + std::to_string(n) + " tok";
    const auto tenths = (n + 50) / 100;
    return "~" + std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "k tok";
}
[[nodiscard]] std::string ktok(std::size_t n) {
    if (n < 1000) return std::to_string(n);
    const auto tenths = (n + 50) / 100;
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "k";
}

struct Groups {
    std::string_view title;
    std::span<const pf::Section> rows;
};
// Named arrays, not initializer_list members: a list's backing array is a
// temporary, and clang 22 refuses a constexpr table that points at one.
constexpr std::array kInstructionRows{
    pf::Section::FileEditing, pf::Section::Shell, pf::Section::ToolBatching,
    pf::Section::SearchStrategy, pf::Section::ContextEconomy,
    pf::Section::BigCodebases, pf::Section::InHouseLanguages};
constexpr std::array kCompactRows{
    pf::Section::ConversationMemory, pf::Section::ToolRules, pf::Section::DoingWork};
constexpr std::array kEnvironmentRows{
    pf::Section::Environment, pf::Section::SandboxStanza, pf::Section::ShellNotes};
constexpr std::array kContextRows{
    pf::Section::AgentsMd, pf::Section::ClaudeMd, pf::Section::LearnedMemory,
    pf::Section::Skills, pf::Section::MemoryTools};

// OutputFormatting and OutputRules are one row, the formatting choice, drawn
// first under xibe's instructions.
constexpr std::array kGroups{
    Groups{"xibe's instructions", kInstructionRows},
    Groups{"Compact for local models", kCompactRows},
    Groups{"Environment", kEnvironmentRows},
    Groups{"Your context", kContextRows},
};

[[nodiscard]] std::string section_id(pf::Section s) {
    return std::string{kSectionPre} + std::string{pf::tag_name(s)};
}

// The formatting text as one choice: the full block, the compact one, or
// neither. Both bits on (a hand-edited file) reads as full.
[[nodiscard]] std::string_view format_id(const pf::Config& c) noexcept {
    if (c.sections.has(pf::Section::OutputFormatting)) return "full";
    if (c.sections.has(pf::Section::OutputRules)) return "compact";
    return "off";
}

[[nodiscard]] bool set_format(pf::Config& c, std::string_view id) noexcept {
    if (id != "full" && id != "compact" && id != "off") return false;
    c.sections.set(pf::Section::OutputFormatting, id == "full");
    c.sections.set(pf::Section::OutputRules, id == "compact");
    return true;
}

void format_row(form::Builder& f, const pf::Config& cfg, const pf::PrefillBudget* b) {
    const auto cost = [&](pf::Section s) {
        return b ? tok(pf::section_tokens(*b, s)) + " \xc2\xb7 " : std::string{};
    };
    std::string help = std::string{section_blurb(pf::Section::OutputFormatting)} + " \xc2\xb7 compact: "
                     + std::string{section_blurb(pf::Section::OutputRules)};
    if (!pf::advertises_tools(cfg) && format_id(cfg) != "off")
        help += " \xc2\xb7 says no tools are available";
    f.choice(std::string{kFormatRow}, "output-formatting", {"full", "compact", "off"},
             {"full", "compact", "off"}, format_id(cfg), std::move(help),
             {cost(pf::Section::OutputFormatting) + "the full rules",
              cost(pf::Section::OutputRules) + "the short rules for small models",
              "no formatting rules"});
}

} // namespace

// Where each built-in tool rides, as this session resolves it: the saved
// tool profile and pins (or their env pins) for the active provider and
// model. Up front = sent on every request; on demand = tool_search loads it;
// off = not in the prefill config at all.
struct ToolPlacement {
    tp::Profile profile = tp::Profile::Auto;   // as chosen
    tp::Limits  lim;                           // resolved, with the user's pins
    std::string profile_lock;                  // XIBE_TOOL_PROFILE
    std::string eager_lock;                    // XIBE_TOOL_EAGER
};

ToolPlacement tool_placement(const Model& m) {
    ToolPlacement p;
    const auto& env = tl::env_pins();
    p.profile = tp::profile_from(env.profile.empty() ? m.d.persisted.tool_profile : env.profile);
    if (!env.profile.empty()) p.profile_lock = "pinned by XIBE_TOOL_PROFILE=" + env.profile;
    tl::apply_profile(p.lim, p.profile, m.d.selection,
                      static_cast<std::size_t>(std::max(0, resolved_context_max(m, active_provider_id(m)))),
                      m.d.model_id.value);
    if (!env.eager.empty()) {
        p.lim.eager = tl::parse_eager(env.eager);
        p.eager_lock = "pinned by XIBE_TOOL_EAGER=" + env.eager;
    } else {
        p.lim.eager = m.d.persisted.tool_eager;
    }
    return p;
}

namespace {

[[nodiscard]] std::string_view resolved(const tp::Limits& l) noexcept {
    return l.lean ? "lean" : l.core ? "core" : "full";
}

[[nodiscard]] std::string_view place_of(const pf::Config& cfg, std::size_t i, const tp::Limits& l) {
    if (!cfg.tools.on[i]) return kOff;
    return tp::always_on(pf::kToolTable[i].name, l) ? kUpFront : kOnDemand;
}

// Built-in tools by place, and what the up-front ones cost. On-demand tools
// cost no prompt tokens until loaded, so the gauge leaves them out.
struct PlaceCount { std::size_t up = 0, demand = 0, off = 0, up_tokens = 0, demand_tokens = 0; };
[[nodiscard]] PlaceCount count_places(const pf::Config& cfg, const tp::Limits& l,
                                      const pf::PrefillBudget* b) {
    PlaceCount c;
    for (std::size_t i = 0; i < pf::kToolTable.size(); ++i) {
        const auto at = place_of(cfg, i, l);
        const std::size_t tok = b ? b->tool_tokens[i] : 0;
        if (at == kOff) ++c.off;
        else if (at == kUpFront) { ++c.up; c.up_tokens += tok; }
        else { ++c.demand; c.demand_tokens += tok; }
    }
    return c;
}

[[nodiscard]] std::string places_text(const PlaceCount& c) {
    std::string s = std::to_string(c.up) + " up front \xc2\xb7 " + std::to_string(c.demand)
                  + " on demand";
    if (c.off) s += " \xc2\xb7 " + std::to_string(c.off) + " off";
    return s;
}

} // namespace

// The pane's form, from the config, the measured budget (if any) and the
// identity status. Pure: the search index uses it with no budget.
form::Form prefill_form(const pf::Config& cfg, const pn::Prefill* pane, int window,
                        const pf::PrefillPin& pin, const ToolPlacement& pl) {
    const auto* b = pane && pane->budget ? &*pane->budget : nullptr;
    form::Builder f{" Prefill "};

    if (b) {
        const auto t = pf::tally(*b, cfg);
        const auto deferred = count_places(cfg, pl.lim, b).demand_tokens;
        const auto total = t.total_tokens() - std::min(deferred, t.total_tokens());
        std::string sub = tok(total);
        if (window > 0) {
            const auto pct = total * 100 / static_cast<std::size_t>(window);
            sub += " \xc2\xb7 " + (pct == 0 && total > 0 ? std::string{"<1"}
                                                         : std::to_string(pct))
                 + "% of " + ui::context_window_label(window);
        }
        sub += " \xc2\xb7 text " + ktok(t.text_tokens()) + " \xc2\xb7 yours " + ktok(t.yours_tokens())
             + " \xc2\xb7 tools " + ktok(t.tool_tokens - std::min(deferred, t.tool_tokens));
        f.subtitle(std::move(sub));
    } else {
        f.subtitle("measuring this session's prefill\xe2\x80\xa6");
    }
    if (!pin.invalid.empty())
        f.error("XIBE_PREFILL_PROFILE=" + pin.invalid
                + " names no profile (none, chat, draft, refine, build, local, xibe); ignored");

    const std::string lock = pin.pinned
        ? "pinned by XIBE_PREFILL_PROFILE=" + std::string{pf::to_string(*pin.pinned)}
        : std::string{};
    const auto locked = [&] { if (!lock.empty()) f.lock(lock); };

    // Profile: every preset, with its cost in this session when measured.
    // "custom" is listed only while the config is custom: as a choice it
    // does nothing, so offering it on a preset made one arrow key dead.
    constexpr std::array<std::string_view, pf::kProfiles.size()> kHints{
        "no text, no tools", "talk only, no tools", "hands: read, write, edit, run",
        "+ code intelligence, refactor, verify", "+ git, processes, project docs",
        "compact prompt for small models", "everything",
        "your own mix: pick a preset to overwrite every row below"};
    const auto current = pf::detect_profile(cfg);
    f.header("Posture \xe2\x80\x94 a preset for every row below");
    std::vector<std::string> labels, ids, hints;
    for (pf::Profile p : pf::kProfiles) {
        if (p == pf::Profile::Custom && current != pf::Profile::Custom) continue;
        ids.emplace_back(pf::to_string(p));
        std::string l{pf::to_string(p)};
        if (b && p != pf::Profile::Custom) {
            const auto preset = pf::apply_profile({}, p);
            const auto all = pf::tally(*b, preset).total_tokens();
            l += "  " + ktok(all - std::min(all, count_places(preset, pl.lim, b).demand_tokens));
        }
        labels.push_back(std::move(l));
        hints.emplace_back(kHints[std::to_underlying(p)]);
    }
    f.choice(std::string{kProfileRow}, "Profile", std::move(labels), std::move(ids),
             pf::to_string(current),
             "sets every row below \xc2\xb7 \"custom\" once you edit one", std::move(hints));
    locked();
    // Blank and unselectable: sets the profile apart from the rows it writes.
    f.spacer();

    f.header("Identity");
    f.choice(std::string{kIdentityRow}, "Identity", {"xibe", "compact", "none", "custom"}, {},
             pf::to_string(cfg.identity),
             "custom reads ~/.xibe/IDENTITY.md once approved");
    locked();
    if (cfg.identity == pf::Identity::Custom) {
        const std::string st = pane && !pane->identity_status.empty() ? pane->identity_status
                                                                      : std::string{"checking\xe2\x80\xa6"};
        const bool ok = st == "verified";
        f.action(std::string{kIdentityFile}, "IDENTITY.md",
                 ok ? std::string{"in use"}
                    : "not in use: " + st + " \xc2\xb7 the xibe line is sent instead",
                 ok ? "verified" : (st == "not approved" ? "press Enter to review" : st));
    }

    for (const auto& g : kGroups) {
        f.header(std::string{g.title});
        if (g.title == kGroups.front().title) {
            format_row(f, cfg, b);
            locked();
        }
        for (pf::Section s : g.rows) {
            std::string help;
            if (b) {
                help = tok(pf::section_tokens(*b, s));
            }
            if (!help.empty()) help += " \xc2\xb7 ";
            help += section_blurb(s);
            // Off tools shorten a block or keep it from being sent (tool_mentions.hpp).
            if (cfg.sections.has(s))
                if (const auto note = pf::section_note(s, pf::assumed_reach(cfg)); !note.empty())
                    help += " \xc2\xb7 " + note;
            f.toggle(section_id(s), std::string{section_label(s)}, cfg.sections.has(s), std::move(help));
            locked();
        }
    }

    f.header("Tools");
    {
        // Which built-in tools ride every request. The per-tool rows in Wire
        // tools start from this and record only where you differ from it.
        const std::string now{resolved(pl.lim)};
        const std::string core_n = std::to_string(std::size(tp::kCore));
        const std::string lean_n = std::to_string(std::size(tp::kLeanCore));
        std::string help = pl.profile == tp::Profile::Auto
            ? "auto picks " + now + " for this model \xc2\xb7 "
            : std::string{};
        help += "the rest load through tool_search when needed";
        f.choice(std::string{kToolProfileRow}, "Tool profile", {"auto", "core", "lean", "full"}, {},
                 tp::to_string(pl.profile), std::move(help),
                 {"core for capable models, lean for small and local (" + now + " now)",
                  core_n + " everyday tools up front",
                  lean_n + " basics up front, for small models",
                  "every built-in tool up front"});
        if (!pl.profile_lock.empty()) f.lock(pl.profile_lock);
    }
    f.toggle(std::string{kMcpRow}, "MCP tools", cfg.mcp,
             (b ? tok(b->mcp_tokens) + " at most \xc2\xb7 " : std::string{})
                 + "which ones: Settings \xe2\x86\x92 Plugins");
    locked();
    const auto places = count_places(cfg, pl.lim, b);
    std::string tools_help = places_text(places);
    if (b) tools_help += " \xc2\xb7 " + tok(places.up_tokens) + " up front";
    f.action(std::string{kToolsRow}, "Wire tools", std::move(tools_help));
    locked();

    return f.build();
}

// The Wire tools view: a heading per group, then one row per tool with its
// place: up front, on demand, or off.
form::Form prefill_tools_form(const pf::Config& cfg, const pn::Prefill* pane,
                              const pf::PrefillPin& pin, const ToolPlacement& pl) {
    const auto* b = pane && pane->budget ? &*pane->budget : nullptr;
    form::Builder f{" Prefill \xc2\xb7 Wire tools "};
    const auto places = count_places(cfg, pl.lim, b);
    std::string sub = places_text(places);
    if (b) sub += " \xc2\xb7 " + tok(places.up_tokens) + " up front";
    sub += " \xc2\xb7 profile " + std::string{resolved(pl.lim)}
         + " \xc2\xb7 \xe2\x86\x90\xe2\x86\x92 moves a tool \xc2\xb7 Esc: back";
    f.subtitle(std::move(sub));
    const std::string lock = pin.pinned
        ? "pinned by XIBE_PREFILL_PROFILE=" + std::string{pf::to_string(*pin.pinned)}
        : std::string{};
    const auto locked = [&] { if (!lock.empty()) f.lock(lock); };

    for (pf::ToolGroup g : pf::kToolGroups) {
        f.header(g == pf::ToolGroup::Core ? std::string{"Core tools"}
                                          : std::string{pf::to_string(g)});
        if (g == pf::ToolGroup::Other) {
            f.toggle(std::string{kOtherRow}, "unlisted tools", cfg.tools.other,
                     (b ? tok(b->other_tool_tokens) + " \xc2\xb7 " : std::string{})
                         + "built-in tools added after this table; none today");
            locked();
            continue;
        }
        for (std::size_t i = 0; i < pf::kToolTable.size(); ++i) {
            const auto& e = pf::kToolTable[i];
            if (e.group != g) continue;
            const auto at = place_of(cfg, i, pl.lim);
            // Say when a row is your choice rather than the profile's, and
            // what the profile would do: that is what a reset goes back to.
            const bool def = tp::profile_sends(e.name, pl.lim);
            std::string help = b ? tok(b->tool_tokens[i]) : std::string{};
            if (at != kOff && (at == kUpFront) != def) {
                if (!help.empty()) help += " \xc2\xb7 ";
                help += std::string{"yours; "} + std::string{resolved(pl.lim)} + " has it "
                      + (def ? "up front" : "on demand");
            }
            f.choice(std::string{kToolPre} + std::string{e.name}, std::string{e.name},
                     {"up front", "on demand", "off"},
                     {std::string{kUpFront}, std::string{kOnDemand}, std::string{kOff}}, at,
                     std::move(help),
                     {"sent on every request", "costs nothing until tool_search loads it",
                      "never offered to the model"});
            if (!lock.empty()) f.lock(lock);
            else if (!pl.eager_lock.empty() && at != kOff) f.lock(pl.eager_lock);
        }
    }
    return f.build();
}

namespace {

// Split `text` into display lines no wider than kReviewWidth code points.
// Control characters become U+FFFD so the file cannot drive the terminal;
// a tab becomes four spaces. Empty lines stay, as an empty row.
[[nodiscard]] std::vector<std::string> review_lines(std::string_view text) {
    std::vector<std::string> out;
    std::string cur;
    std::size_t width = 0;
    const auto flush = [&] { out.push_back(std::move(cur)); cur.clear(); width = 0; };
    for (std::size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c == '\n') { flush(); ++i; continue; }
        if (c == '\r') { ++i; continue; }
        std::size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        if (i + len > text.size()) len = text.size() - i;
        std::string glyph = c == '\t' ? std::string(4, ' ')
                          : (c < 0x20 || c == 0x7F) ? std::string{"\xef\xbf\xbd"}
                          : std::string{text.substr(i, len)};
        const std::size_t w = c == '\t' ? 4 : 1;
        if (width + w > kReviewWidth) flush();
        cur += glyph;
        width += w;
        i += len;
    }
    if (!cur.empty() || out.empty()) flush();
    return out;
}

} // namespace

// The IDENTITY.md review: every line of the file, then the approval. What is
// shown and what is approved are the same bytes: approval passes the hash of
// this text, and a file changed since is refused.
form::Form prefill_identity_form(const pn::Prefill& pane) {
    form::Builder f{" Prefill \xc2\xb7 IDENTITY.md "};
    const auto lines = review_lines(pane.identity_text);
    f.subtitle(std::to_string(pane.identity_text.size()) + " bytes \xc2\xb7 "
               + std::to_string(lines.size()) + " lines \xc2\xb7 sha256 "
               + pane.identity_sha.substr(0, 12) + " \xc2\xb7 Esc: back without approving");
    f.header("File");
    for (std::size_t i = 0; i < lines.size(); ++i) {
        f.action(std::string{kLinePre} + std::to_string(i), lines[i], {}, {});
        f.lock({});
    }
    f.header("Approve");
    f.action(std::string{kApproveRow}, "Approve these exact bytes",
             "any later edit needs approving again");
    return f.build();
}

form::Form prefill_form_for_search(const Model& m) {
    return prefill_form(pf::effective_prefill(m.d.persisted.prefill), nullptr, 0, pf::prefill_pin(),
                        tool_placement(m));
}

namespace {

[[nodiscard]] int window_of(const Model& m) {
    return resolved_context_max(m, active_provider_id(m));
}

void rebuild(const Model& m, pn::Prefill& o, std::string_view prefer = {}) {
    const auto cfg = pf::effective_prefill(m.d.persisted.prefill);
    const auto pl = tool_placement(m);
    form::rebuild(o.form, o.identity_view ? prefill_identity_form(o)
                        : o.tools_view    ? prefill_tools_form(cfg, &o, pf::prefill_pin(), pl)
                                          : prefill_form(cfg, &o, window_of(m), pf::prefill_pin(), pl),
                  prefer);
}

// Measure off the UI thread: file reads, and wire_tools() may connect MCP.
[[nodiscard]] Cmd measure(const Model& m, pn::Prefill& o) {
    return cmd::io_task_isolated(
        [](Io io, const maya::unlocked&, maya::Sink<Msg> out, std::stop_token,
           std::uint64_t gen, bool orchestrating, bool retrieval_notice) {
            PrefillMeasured r;
            r.gen = gen;
            const auto id = pf::load_identity(io);
            if (id) {
                r.identity_status = "verified";
            } else {
                r.identity_status = std::string{pf::to_string(id.error())};
                // The text to review before approving, when only approval is missing.
                if (id.error() == pf::IdentityError::NotApproved) {
                    const auto raw = util::capped_read(pf::identity_path(), pf::kIdentityMaxBytes);
                    if (const auto* c = std::get_if<util::Content>(&raw)) {
                        r.identity_text = c->text;
                        r.identity_sha = scope::content_hash(c->text);
                    }
                }
            }
            r.budget = pf::measure(pf::gather(io, pf::kAllSections), pf::priced_catalog(), id ? std::string_view{*id} : std::string_view{},
                                   orchestrating, retrieval_notice);
            out.send(Msg{std::move(r)});
        },
        ++o.gen, m.d.smart.orchestration(), proactive_enabled_for_thread(m));
}

// Apply one settled row to the stored config. Returns false for a row that
// is not a setting (headers, actions).
[[nodiscard]] bool commit_row(pf::Config& cfg, const form::Field& f) {
    if (f.id == kProfileRow) {
        if (const auto* c = std::get_if<form::field::Choice>(&f.value))
            if (auto p = pf::parse_profile(c->id())) { cfg = pf::apply_profile(cfg, *p); return true; }
        return false;   // custom: a no-op by construction
    }
    if (f.id == kIdentityRow) {
        if (const auto* c = std::get_if<form::field::Choice>(&f.value))
            if (auto id = pf::parse_identity(c->id())) { cfg.identity = *id; return true; }
        return false;
    }
    if (f.id == kFormatRow) {
        if (const auto* c = std::get_if<form::field::Choice>(&f.value))
            return set_format(cfg, c->id());
        return false;
    }
    if (f.id == kMcpRow) {
        if (const auto* t = std::get_if<form::field::Toggle>(&f.value)) { cfg.mcp = t->on; return true; }
        return false;
    }
    if (const auto* t = std::get_if<form::field::Toggle>(&f.value)) {
        const std::string_view id{f.id};
        if (id == kOtherRow) { cfg.tools.other = t->on; return true; }
        if (id.starts_with(kToolPre)) {
            const auto name = id.substr(kToolPre.size());
            if (pf::tool_index(name) < pf::kToolTable.size()) { cfg.tools.set_tool(name, t->on); return true; }
        }
    }
    if (std::string_view{f.id}.starts_with(kSectionPre)) {
        const auto s = pf::parse_section(std::string_view{f.id}.substr(kSectionPre.size()));
        const auto* t = std::get_if<form::field::Toggle>(&f.value);
        if (s && t) { cfg.sections.set(*s, t->on); return true; }
    }
    return false;
}

} // namespace

namespace {

// The rows that write settings outside the prefill config: the tool profile
// and each built-in tool's place. nullopt for any other row.
[[nodiscard]] std::optional<Cmd> commit_tool_row(Model& m, const form::Field& f) {
    const auto* c = std::get_if<form::field::Choice>(&f.value);
    const std::string_view id{f.id};
    if (!c) return std::nullopt;
    if (id == kToolProfileRow) {
        if (!tl::env_pins().profile.empty()) return Cmd::none();   // locked
        const std::string next{tp::to_string(tp::profile_from(c->id()))};
        if (next == m.d.persisted.tool_profile) return Cmd::none();
        m.d.persisted.tool_profile = next;
        return save_record(m);   // publish_derived tells the tool layer
    }
    if (!id.starts_with(kToolPre)) return std::nullopt;
    const auto name = id.substr(kToolPre.size());
    if (pf::tool_index(name) >= pf::kToolTable.size() || pf::prefill_pin().pinned) return Cmd::none();
    const std::string_view at = c->id();
    pf::Config cfg = m.d.persisted.prefill;
    cfg.tools.set_tool(name, at != kOff);
    auto eager = m.d.persisted.tool_eager;
    if (tl::env_pins().eager.empty()) {
        // Off forgets the tool's pin: turned back on, it starts where the
        // profile puts it.
        const bool def = tp::profile_sends(name, tool_placement(m).lim);
        eager = tp::with_placement(std::move(eager), name, at == kOff ? def : at == kUpFront, def);
    }
    if (cfg == m.d.persisted.prefill && eager == m.d.persisted.tool_eager) return Cmd::none();
    m.d.persisted.prefill = std::move(cfg);
    m.d.persisted.tool_eager = std::move(eager);
    return save_record(m);
}

} // namespace

Cmd prefill_update(Model& m, msg::PrefillMsg pm) {
    return std::visit(overload{
        [&](OpenPrefill& e) -> Cmd {
            pn::Prefill o;
            rebuild(m, o);
            (void)form::focus_row(o.form, e.focus);
            Cmd c = measure(m, o);
            m.ui.panel.descend(std::move(o));
            return c;
        },
        [&](ClosePrefill) -> Cmd {
            ascend(m);
            return Cmd::none();
        },
        [&](PrefillPaste& e) -> Cmd {
            if (auto* o = m.ui.panel.get<pn::Prefill>())
                (void)form::paste_into_focused(o->form, e.text);
            return Cmd::none();
        },
        [&](PrefillMeasured& e) -> Cmd {
            auto* o = m.ui.panel.get<pn::Prefill>();
            if (!o || e.gen != o->gen) return Cmd::none();   // closed, or a newer read is out
            o->budget = std::move(e.budget);
            o->identity_status = std::move(e.identity_status);
            o->identity_text = std::move(e.identity_text);
            o->identity_sha = std::move(e.identity_sha);
            if (!o->form.editing()) rebuild(m, *o);
            return Cmd::none();
        },
        [&](PrefillIdentityApproved& e) -> Cmd {
            auto* o = m.ui.panel.get<pn::Prefill>();
            if (!o) return Cmd::none();
            o->identity_view = false;
            o->scroll.y = 0;   // a new list: the old offset would hide its top
            o->identity_status = std::move(e.status);
            rebuild(m, *o, kIdentityFile);
            return measure(m, *o);   // the identity now counts as yours
        },
        [&](PrefillKey& e) -> Cmd {
            auto* o = m.ui.panel.get<pn::Prefill>();
            if (!o) return Cmd::none();

            const auto applied = form::keys::apply(o->form, e.action);
            if (applied.close) {
                // Esc in a sub-view goes back to the main rows.
                if (o->tools_view || o->identity_view) {
                    const auto back = o->tools_view ? kToolsRow : kIdentityFile;
                    o->tools_view = o->identity_view = false;
                    o->scroll.y = 0;   // a new list: the old offset would hide its top
                    rebuild(m, *o, back);
                    return Cmd::none();
                }
                return prefill_update(m, msg::PrefillMsg{ClosePrefill{}});
            }

            if (applied.fired) {
                const auto* f = o->form.focused();
                if (f && f->id == kToolsRow) {
                    o->tools_view = true;
                    o->scroll.y = 0;   // a new list: the old offset would hide its top
                    rebuild(m, *o);
                    form::move_edge(o->form, false);   // the main pane's cursor index means nothing here
                    return Cmd::none();
                }
                // Step one: open the review of the whole file.
                if (f && f->id == kIdentityFile) {
                    if (o->identity_status != "not approved" || o->identity_sha.empty())
                        return Cmd::none();
                    o->identity_view = true;
                    o->scroll.y = 0;   // a new list: the old offset would hide its top
                    rebuild(m, *o, kApproveRow);
                    return Cmd::none();
                }
                // Step two: approve exactly the bytes shown. A file edited since
                // has another hash and is refused as changed.
                if (!f || f->id != kApproveRow) return Cmd::none();
                return cmd::io_task_isolated(
                    [](Io io, const maya::unlocked& cap, maya::Sink<Msg> out, std::stop_token,
                       std::string sha) {
                        const auto r = pf::approve_identity(io, cap, sha);
                        out.send(Msg{PrefillIdentityApproved{
                            r ? std::string{"verified"} : std::string{pf::to_string(r.error())}}});
                    },
                    o->identity_sha);
            }

            // Mid-edit keystrokes must leave the form alone (see web_search.cpp).
            if (applied.settled < 0) return Cmd::none();
            {
                const auto& row = o->form.fields[static_cast<std::size_t>(applied.settled)];
                const std::string row_id = row.id;
                if (auto c = commit_tool_row(m, row)) {
                    rebuild(m, *o, row_id);
                    o->form.dirty = false;   // just saved
                    return std::move(*c);
                }
            }
            if (pf::prefill_pin().pinned) return Cmd::none();   // every row is locked

            const auto& row = o->form.fields[static_cast<std::size_t>(applied.settled)];
            pf::Config cfg = m.d.persisted.prefill;
            if (!commit_row(cfg, row) || cfg == m.d.persisted.prefill) {
                rebuild(m, *o, row.id);
                return Cmd::none();
            }
            const bool identity_changed = cfg.identity != m.d.persisted.prefill.identity;
            m.d.persisted.prefill = std::move(cfg);
            Cmd out = save_record(m);
            rebuild(m, *o, row.id);
            o->form.dirty = false;   // just saved: don't say "unsaved"
            if (identity_changed && m.d.persisted.prefill.identity == pf::Identity::Custom)
                return Cmd::batch(std::move(out), measure(m, *o));
            return out;
        },
    }, pm);
}

} // namespace xibe::app::detail
