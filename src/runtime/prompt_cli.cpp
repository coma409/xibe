// `xibe prompt` — see prompt_cli.hpp.

#include "xibe/runtime/prompt_cli.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <maya/widget/xibe/report.hpp>

#include "xibe/domain/catalog.hpp"
#include "xibe/domain/smart_cost.hpp"        // read/write price, format_usd
#include "xibe/util/modelsdev.hpp"          // load_cached
#include "xibe/io/persistence.hpp"
#include "xibe/mcp/client.hpp"
#include "xibe/prefill/budget.hpp"          // tokens_of_bytes
#include "xibe/prefill/compose.hpp"
#include "xibe/prefill/gather.hpp"
#include "xibe/prefill/identity_file.hpp"
#include "xibe/prefill/policy.hpp"
#include "xibe/provider/msg_shared.hpp"     // openai_chat_tools
#include "xibe/provider/selection.hpp"
#include "xibe/tool/subagent.hpp"
#include "xibe/tool/tool_loading.hpp"
#include "xibe/tool/tool_plan.hpp"

namespace xibe::prompt_cli {

namespace pf = prefill;
namespace tl = tools::tool_loading;
namespace tp = tools::plan;

namespace {

// The overlay id system_prompt_for picks (prefill/policy.cpp).
std::string_view overlay_id(const provider::Selection& sel) {
    return sel.kind != provider::Kind::OpenAI ? "anthropic"
         : sel.is_oauth_native()              ? "chatgpt"
                                              : "openai";
}

// One spec as this provider's encoder writes it into `tools`.
std::size_t encoded_bytes(const provider::Selection& sel, const provider::ToolSpec& s) {
    if (sel.kind == provider::Kind::Anthropic) {
        // anthropic/transport.cpp tool_spec_to_json.
        nlohmann::json j;
        j["name"] = s.name;
        j["description"] = s.description;
        j["input_schema"] = s.input_schema;
        if (s.eager_input_streaming) j["eager_input_streaming"] = true;
        if (s.defer_loading) j["defer_loading"] = true;
        return j.dump().size();
    }
    provider::ToolSpec plain = s;
    plain.defer_loading = false;   // never on these wires; priced as if sent
    const auto arr = provider::wire::openai_chat_tools({plain});
    return arr.empty() ? 0 : arr.front().dump().size();
}

std::string kind_name(const provider::Selection& sel) {
    const auto id = sel.provider_id();
    if (!id.empty()) return std::string{id};
    return sel.kind == provider::Kind::Anthropic ? "anthropic" : "openai";
}

} // namespace

Report build(Io io, const BuildInputs& in) {
    Report r;
    r.provider = kind_name(in.selection);
    r.model = in.model;
    r.context_window = in.context_window;
    static const std::vector<tools::ToolDef> kNone;
    const auto& catalog = in.catalog ? *in.catalog : kNone;

    // The pool, as launch_stream filters it: weak models lose the footgun
    // tools, and the prefill config decides natives by switch, plugins by MCP.
    const bool weak_model = is_weak_model(in.model);
    auto pool = tl::pool_of(catalog, [&](const tools::ToolDef& t) {
        const auto& n = t.name.value;
        const bool weak_hidden = n == "skill" || n == "remember" || n == "forget"
                              || n == "wipe_memory" || n == "question";
        const bool allowed = t.origin == tools::ToolOrigin::Native
                                 ? in.prefill.tools.enabled(n) : in.prefill.mcp;
        return !(weak_model && weak_hidden) && allowed;
    });

    // The plan, through the one entry point every request builder uses.
    tl::Request tr;
    tr.pool = pool;
    tr.limits = tl::limits_for(in.selection, in.context_window, in.model);
    tr.server_instructions = in.server_instructions;
    tr.mode = tl::current();
    std::vector<provider::ToolSpec> specs;
    const auto plan = tl::plan_into(tr, specs);
    const auto reach = tl::reach_of(tr.pool, plan);
    r.loading = std::string{tp::to_string(tr.mode)};
    r.profile = tr.limits.lean ? "lean"
              : (tr.limits.core && tr.mode != tp::Loading::All) ? "core" : "full";
    r.on_demand = plan.on_demand;

    // The prompt, composed against that reach: system_prompt_for's TUI
    // overload, then the smart-mode block when the turn would add it.
    if (in.selection.kind != provider::Kind::ExternalAcp) {
        const pf::Inputs inputs = in.gathered ? *in.gathered : pf::gather(io, in.prefill.sections);
        const pf::Composition c{in.prefill.identity, in.prefill.sections, in.custom_identity,
                                !pf::advertises_tools(in.prefill), reach};
        const std::string base = pf::compose(c, inputs);
        r.system_prompt = pf::with_overlay(base, overlay_id(in.selection));
        // Each block alone, through compose() itself; what the shared
        // wrappers and separators add or save is the "joins" row, so the
        // rows sum to the prompt exactly.
        auto alone = [&](pf::Identity id, pf::SectionSet s) {
            return pf::compose({id, s, in.custom_identity, c.no_tools, reach}, inputs).size();
        };
        long long sum = 0;
        auto row = [&](std::string name, long long bytes) {
            if (bytes == 0) return;
            sum += bytes;
            r.sections.push_back({std::move(name), bytes,
                                  pf::tokens_of_bytes(static_cast<std::size_t>(std::max(0LL, bytes)))});
        };
        row("identity", static_cast<long long>(alone(in.prefill.identity, {})));
        for (pf::Section s : pf::kSections) {
            if (!in.prefill.sections.has(s)) continue;
            long long b = 0;
            if (s == pf::Section::SandboxStanza) {
                if (!in.prefill.sections.has(pf::Section::Environment)) continue;
                b = static_cast<long long>(alone(pf::Identity::None, {pf::Section::Environment, s}))
                  - static_cast<long long>(alone(pf::Identity::None, {pf::Section::Environment}));
            } else {
                b = static_cast<long long>(alone(pf::Identity::None, {s}));
            }
            if (s == pf::Section::Skills) r.skills_bytes = static_cast<std::size_t>(std::max(0LL, b));
            row(std::string{pf::tag_name(s)}, b);
        }
        row("overlay", static_cast<long long>(r.system_prompt.size())
                     - static_cast<long long>(base.size()));
        row("joins", static_cast<long long>(r.system_prompt.size()) - sum);
    }
    r.system_bytes = r.system_prompt.size();

    // The tools, in wire order, priced as encoded.
    std::unordered_map<std::string_view, const tools::ToolDef*> by_name;
    for (const auto& t : catalog) by_name.emplace(t.name.value, &t);
    for (const auto& s : specs) {
        ToolRow row;
        row.name = s.name;
        row.deferred = s.defer_loading;
        row.bytes = encoded_bytes(in.selection, s);
        row.tokens = pf::tokens_of_bytes(row.bytes);
        if (s.name == tp::kSearchToolName) row.group = "catalog";
        else if (auto it = by_name.find(s.name); it != by_name.end()
                 && it->second->origin != tools::ToolOrigin::Native)
            row.group = it->second->origin_id.empty() ? "mcp" : it->second->origin_id;
        else row.group = "native";
        (row.deferred ? r.deferred_tool_bytes : r.eager_tool_bytes) += row.bytes;
        r.tools.push_back(std::move(row));
    }
    return r;
}

namespace {

std::size_t tok(std::size_t bytes) { return pf::tokens_of_bytes(bytes); }

std::string cost(std::size_t bytes) {
    return std::to_string(bytes) + " bytes  ~" + std::to_string(tok(bytes)) + " tokens";
}

void print_text(const Report& r, bool full) {
    namespace rep = maya::report;
    constexpr int kGutter = 28;
    std::vector<maya::Element> rows;
    rows.push_back(rep::words("xibe prompt: one request to " + r.provider + " / "
        + (r.model.empty() ? std::string{"(no model)"} : r.model) + " (window "
        + (r.context_window ? std::to_string(r.context_window) : std::string{"unknown"}) + ")"));
    rows.push_back(rep::words("tool profile " + r.profile + ", MCP loading " + r.loading
        + ". Estimated tokens are bytes / 3.5.", maya::look::tone::dim()));
    rows.push_back(rep::blank());

    rows.push_back(rep::entry("system prompt", cost(r.system_bytes), kGutter));
    for (const auto& s : r.sections)
        rows.push_back(rep::indent(rep::entry(s.name,
            cost(static_cast<std::size_t>(std::max<long long>(0, s.bytes))), kGutter - 2)));

    // Eager first, then deferred; within each, grouped by origin.
    for (const bool deferred : {false, true}) {
        std::map<std::string, std::vector<const ToolRow*>> groups;
        std::size_t n = 0, bytes = 0;
        for (const auto& t : r.tools)
            if (t.deferred == deferred) { groups[t.group].push_back(&t); ++n; bytes += t.bytes; }
        if (n == 0) continue;
        rows.push_back(rep::blank());
        rows.push_back(rep::entry(std::string{deferred ? "deferred tools" : "eager tools"}
                                      + " (" + std::to_string(n) + ")",
            cost(bytes) + (deferred ? "  (no prompt tokens until loaded)" : ""), kGutter));
        for (auto& [g, list] : groups) {
            std::size_t gb = 0;
            for (const auto* t : list) gb += t->bytes;
            rows.push_back(rep::indent(rep::entry(g + " (" + std::to_string(list.size()) + ")",
                                                  cost(gb), kGutter - 2)));
            std::ranges::sort(list, [](const ToolRow* a, const ToolRow* b) { return a->bytes > b->bytes; });
            for (const auto* t : list)
                rows.push_back(rep::indent(rep::entry(t->name, cost(t->bytes), kGutter - 4), 4));
        }
    }
    if (r.on_demand) {
        rows.push_back(rep::blank());
        rows.push_back(rep::words("on demand (found with tool_search): "
                                  + std::to_string(r.on_demand) + " tools"));
    }
    rows.push_back(rep::blank());
    rows.push_back(rep::entry("skills catalog", cost(r.skills_bytes) + " (inside the system prompt)", kGutter));
    rows.push_back(rep::entry("total before your message", cost(r.prompt_bytes()), kGutter));
    // What that prompt costs at the model's published price: written into
    // the cache on a cold request, read back from it on a warm one.
    if (const auto p = catalog_price_for(r.model, r.provider)) {
        const int tokens = static_cast<int>(tok(r.prompt_bytes()));
        const auto& t = p->at(tokens);
        char buf[160];
        std::snprintf(buf, sizeof buf, "$%.2f in, $%.2f out, cache $%.2f read / $%.2f write (per 1M)",
                      t.input, t.output, smart::read_price(t), smart::write_price(t));
        rows.push_back(rep::entry("price (models.dev)", buf, kGutter));
        rows.push_back(rep::entry("this prompt costs",
            "\xe2\x89\x88" + smart::format_usd(tokens * smart::write_price(t) / 1e6) + " cold, \xe2\x89\x88"
            + smart::format_usd(tokens * smart::read_price(t) / 1e6) + " from the cache", kGutter));
    }
    rows.push_back(rep::blank());
    rows.push_back(rep::words("change it in Settings \xe2\x86\x92 Prefill: prompt sections, the tool "
                              "profile, and each tool up front, on demand or off "
                              "(settings.json: prefill, tool_profile, tool_eager)"));
    rep::print(rep::doc(std::move(rows)));
    if (full) std::printf("\n----- system prompt -----\n%s\n", r.system_prompt.c_str());
}

void print_json(const Report& r, bool full) {
    nlohmann::json j;
    j["provider"] = r.provider;
    j["model"] = r.model;
    j["context_window"] = r.context_window;
    j["tool_profile"] = r.profile;
    j["tool_loading"] = r.loading;
    nlohmann::json secs = nlohmann::json::array();
    for (const auto& s : r.sections) secs.push_back({{"name", s.name}, {"bytes", s.bytes}, {"tokens", s.tokens}});
    j["system"] = {{"bytes", r.system_bytes}, {"tokens", tok(r.system_bytes)}, {"sections", std::move(secs)}};
    if (full) j["system"]["text"] = r.system_prompt;
    nlohmann::json tools = nlohmann::json::array();
    for (const auto& t : r.tools)
        tools.push_back({{"name", t.name}, {"group", t.group}, {"bytes", t.bytes},
                         {"tokens", t.tokens}, {"deferred", t.deferred}});
    j["tools"] = std::move(tools);
    j["on_demand"] = r.on_demand;
    j["skills"] = {{"bytes", r.skills_bytes}, {"tokens", tok(r.skills_bytes)}};
    j["totals"] = {{"system_bytes", r.system_bytes},
                   {"eager_tool_bytes", r.eager_tool_bytes},
                   {"deferred_tool_bytes", r.deferred_tool_bytes},
                   {"bytes", r.prompt_bytes()},
                   {"tokens", tok(r.prompt_bytes())}};
    std::printf("%s\n", j.dump(2).c_str());
}

} // namespace

int run(Io io, const Options& opt) {
    // Context windows and prices come from the models.dev snapshot; read it
    // from disk (no network) so this report has them.
    modelsdev::load_cached();
    const auto sa = tools::subagent::current();
    const std::string model = sa.installed ? sa.model : std::string{};
    std::size_t window = 0;
    for (const auto& mi : sa.candidates)
        if (mi.id.value == model && mi.context_window > 0) {
            window = static_cast<std::size_t>(mi.context_window);
            break;
        }
    if (window == 0 && !model.empty())
        window = static_cast<std::size_t>(std::max(0, catalog_context_window_for(model)));

    const auto settings = persistence::load_settings(io);
    BuildInputs in;
    in.selection = provider::active();
    in.model = model;
    in.context_window = window;
    in.prefill = pf::effective_prefill(settings.prefill);
    if (in.prefill.identity == pf::Identity::Custom) {
        if (auto got = pf::load_identity(io)) in.custom_identity = std::move(*got);
        else in.prefill.identity = pf::Identity::Xibe;
    }
    in.orchestrate = sa.smart.orchestration();

    // Natives only unless asked: connecting MCP servers spawns them, and a
    // remote one is a network call.
    std::optional<tools::Catalog> live;
    if (opt.mcp) {
        live.emplace(tools::wire_tools());
        in.catalog = &**live;
        in.server_instructions = mcp::mcp_server_instructions();
    } else {
        in.catalog = &tools::native_registry();
    }
    const auto r = build(io, in);
    if (opt.json) print_json(r, opt.full);
    else print_text(r, opt.full);
    return 0;
}

}  // namespace xibe::prompt_cli
