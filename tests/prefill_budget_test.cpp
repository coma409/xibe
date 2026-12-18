// prefill_budget_test - the token calculator agrees with what is sent.

#include "agtest.hpp"

#include "xibe/domain/prefill_config.hpp"
#include "xibe/domain/retrieved_context.hpp"
#include "xibe/prefill/budget.hpp"
#include "xibe/prefill/compose.hpp"
#include "xibe/prefill/gather.hpp"
#include "xibe/tool/registry.hpp"
#include "xibe/tool/tool_plan.hpp"

#include <string>
#include <vector>

namespace pf = xibe::prefill;
namespace tools = xibe::tools;

namespace {
auto io() { return ::xibe::IoAccess::grant(); }
// The test process's world, read once; compose() and measure() are pure over it.
pf::Inputs world() { return pf::gather(io(), pf::kAllSections); }

// The native registry priced the way priced_catalog() prices the live one.
std::vector<pf::PricedTool> natives() {
    std::vector<pf::PricedTool> out;
    for (const auto& t : tools::native_registry())
        if (t.advertise && !tools::withheld_by_policy(t))
            out.push_back({t.name.value, true, tools::plan::schema_tokens(t)});
    return out;
}
}

// The text bytes of the tally are exactly the composed prompt's, for every
// preset, with this session's real AGENTS.md, CLAUDE.md, memory and skills.
TEST_CASE("prefill budget: text bytes equal compose() for every preset") {
    const auto b = pf::measure(world(), natives());
    for (pf::Profile p : pf::kProfiles) {
        if (p == pf::Profile::Custom) continue;
        const auto c = pf::apply_profile({}, p);
        const auto t = pf::tally(b, c);
        const auto sent = pf::compose({c.identity, c.sections, {}, !pf::advertises_tools(c), pf::assumed_reach(c)},
                                      world()).size();
        check(t.text_bytes + t.yours_bytes == sent, std::string{pf::to_string(p)} + " text matches");
    }
    // Both memory tiers on and off, sandbox without environment: the two
    // corrections hold off the presets too.
    pf::Config odd = pf::apply_profile({}, pf::Profile::Xibe);
    odd.sections.set(pf::Section::Environment, false);
    odd.sections.set(pf::Section::ClaudeMd, false);
    const auto t = pf::tally(b, odd);
    check(t.text_bytes + t.yours_bytes == pf::compose({odd.identity, odd.sections, {}, false, pf::assumed_reach(odd)}, world()).size(),
          "custom mix matches");
    // Chat sends no tool, so its text carries the no-tools line.
    pf::Config chat = pf::apply_profile({}, pf::Profile::Chat);
    check(b.no_tools_bytes > 0, "the no-tools line is measured");
    const auto with_note = pf::tally(b, chat).text_bytes;
    chat.tools.set_tool("read", true);
    check(pf::tally(b, chat).text_bytes + b.no_tools_bytes == with_note,
          "one advertised tool drops the line");
    // Compact formatting with no tools: the tally still equals what is sent.
    pf::Config small = pf::apply_profile({}, pf::Profile::Chat);
    small.sections.set(pf::Section::OutputFormatting, false);
    small.sections.set(pf::Section::OutputRules, true);
    check(b.no_tools_compact_bytes > 0, "the compact no-tools line is measured");
    const auto st = pf::tally(b, small);
    check(st.text_bytes + st.yours_bytes
              == pf::compose({small.identity, small.sections, {}, true, pf::assumed_reach(small)}, world()).size(),
          "compact formatting without tools matches");

    // Smart Mode is removed: measure() must never account for a smart-mode
    // block, and the tally must equal the plain composed prompt.
    const auto full = pf::default_config();
    const auto idle = pf::tally(b, full).text_bytes;
    const auto busy = pf::measure(world(), natives(), {}, true);
    check(busy.smart_mode_bytes == 0, "no smart-mode block is measured");
    check(pf::tally(busy, full).text_bytes == idle,
          "orchestrating adds no smart-mode text");

    // The retrieval notice is appended after compose(), so the tally adds
    // exactly its bytes, and only for a thread whose requests carry it.
    const auto noticed = pf::measure(world(), natives(), {}, false, true);
    check(noticed.retrieval_notice_bytes == xibe::retrieved_context::kNotice.size(),
          "the notice is measured");
    check(pf::tally(b, full).text_bytes == idle, "no retrieval, no notice");
    check(pf::tally(noticed, full).text_bytes == idle + noticed.retrieval_notice_bytes,
          "proactive retrieval adds the notice");
}

// Any single tool off, from the full preset: the tally follows each block's
// fallback text byte for byte (tool_mentions.hpp).
TEST_CASE("prefill budget: each tool off prices the text that is sent") {
    const auto b = pf::measure(world(), natives());
    for (const auto& e : pf::kToolTable) {
        auto c = pf::default_config();
        c.tools.set_tool(e.name, false);
        const auto t = pf::tally(b, c);
        const auto sent = pf::compose({c.identity, c.sections, {}, false, pf::assumed_reach(c)}, world()).size();
        check(t.text_bytes + t.yours_bytes == sent, std::string{e.name} + " off matches");
    }
}

TEST_CASE("prefill budget: custom identity is the user's, and counted") {
    const std::string persona = "You are a terse reviewer.";
    const auto b = pf::measure(world(), {}, persona);
    pf::Config c{};
    c.identity = pf::Identity::Custom;
    const auto t = pf::tally(b, c);
    check(t.text_bytes == 0, "no xibe text");
    check(t.yours_bytes == pf::compose({pf::Identity::Custom, {}, persona, false, pf::kReachEverything}, world()).size(),
          "persona bytes counted as yours");
    // Unverified: the turn sends the xibe line, so the calculator does too.
    const auto fallback = pf::measure(world(), {});
    check(pf::tally(fallback, c).yours_bytes
              == pf::compose({pf::Identity::Xibe, {}, {}, false, pf::kReachEverything}, world()).size(),
          "fallback priced as the xibe line");
}

TEST_CASE("prefill budget: tools follow the selection") {
    const auto cat = natives();
    const auto b = pf::measure(world(), cat);
    std::size_t all = 0;
    for (const auto& t : cat) all += t.tokens;

    const auto xibe = pf::apply_profile({}, pf::Profile::Xibe);
    check(pf::tally(b, xibe).tool_tokens == all, "xibe prices every advertised native");
    check(pf::tally(b, pf::apply_profile({}, pf::Profile::Chat)).tool_tokens == 0, "chat has no tools");

    auto less = xibe;
    less.tools.set_tool("edit", false);
    const auto edit = b.tool_tokens[pf::tool_index("edit")];
    check(edit > 0, "edit has a cost");
    check(pf::tally(b, less).tool_tokens == all - edit, "turning a tool off removes its cost");

    // The ladder costs more at every rung.
    std::size_t prev = 0;
    for (pf::Profile p : {pf::Profile::Chat, pf::Profile::Draft, pf::Profile::Refine,
                          pf::Profile::Build, pf::Profile::Xibe}) {
        const auto n = pf::tally(b, pf::apply_profile({}, p)).total_tokens();
        check(n >= prev, std::string{pf::to_string(p)} + " costs at least the rung below");
        prev = n;
    }
}
