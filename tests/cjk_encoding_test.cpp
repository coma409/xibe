// cjk_encoding_test — the tool chain's CJK / Windows text-encoding contract.
//
// Covers what the tools promise for files whose bytes are not plain UTF-8 and
// for the scripts Windows runs:
//   • .ps1/.psm1/.psd1 with non-ASCII get a UTF-8 BOM (PowerShell 5.1 reads
//     BOM-less UTF-8 as the ANSI code page and breaks on Chinese);
//   • .cmd/.bat are written with CRLF endings and, when non-ASCII, a leading
//     @chcp 65001>nul (cmd.exe cannot parse LF, a BOM, or UTF-8 under 936);
//   • legacy GBK/ANSI and UTF-16 text files are read decoded and labelled,
//     found by grep with a Chinese pattern, edited/replaced on the decoded
//     text, and written back in their OWN encoding; write keeps the encoding
//     when the new text fits and falls back to UTF-8 with a warning when it
//     does not; apply_patch keeps it too.

#include <maya/core/target.hpp>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unistd.h>   // getpid

#include <nlohmann/json.hpp>

#include "xibe/tool/mcp_tools_backends.hpp"
#include "xibe/tool/mcp_tools_bridge.hpp"
#include "xibe/tool/registry.hpp"
#include "xibe/tool/spec.hpp"
#include "xibe/tool/tool.hpp"
#include "xibe/tool/util/fs_helpers.hpp"
#include "agtest_cap.hpp"

#include <mcp/tools/util/text_encoding.hpp>
#include <mcp/tools/util/utf8.hpp>
#include "xibe/tool/util/utf8.hpp"

namespace fs = std::filesystem;
using nlohmann::json;
using namespace xibe;

namespace {

int g_checks = 0;
int g_fails  = 0;

void check(bool ok, const std::string& what) {
    ++g_checks;
    if (ok) std::printf("ok:   %s\n", what.c_str());
    else { std::printf("FAIL: %s\n", what.c_str()); ++g_fails; }
}

tools::ExecResult run(std::string_view name, json args) {
    const auto td = tools::find(name);
    if (!td) return std::unexpected(tools::ToolError::unknown(
        "tool not in registry: " + std::string{name}));
    return tool::DynamicDispatch::execute_with(agtest::cap(), td, name, args,
                                               xibe::tools::CallContext{});
}

bool has(const tools::ExecResult& r, std::string_view needle) {
    return r && r->text.find(needle) != std::string::npos;
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)),
                       std::istreambuf_iterator<char>());
}

void spit(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << s;
}

} // namespace

int main() {
    std::printf("cjk_encoding_test\n");

    auto root = fs::temp_directory_path() /
                ("xibe_cjk_encoding_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    root = fs::canonical(root);
    ::setenv("HOME", root.c_str(), 1);
    ::setenv("USERPROFILE", root.c_str(), 1);
    ::setenv("XIBE_OLLAMA_HOST", "127.0.0.1:1", 1);
    ::unsetenv("XIBE_MCP_CONFIG");
    ::unsetenv("XIBE_DOCS_DIR");
    tools::util::set_workspace_root(::xibe::IoAccess::grant(), root);

    namespace te = ::mcp::tools::util;

    // ── .ps1: non-ASCII PowerShell scripts get a UTF-8 BOM ───────────────
    {
        auto ps1 = root / "cn.ps1";
        auto r = run("write", {{"file_path", ps1.string()},
                               {"content", "Write-Output \"你好-世界\"\n"}});
        check(r.has_value() && slurp(ps1).starts_with("\xEF\xBB\xBF"),
              "write: non-ASCII .ps1 is saved with a UTF-8 BOM");
        check(has(r, "BOM"), "write: result notes the .ps1 BOM");
        auto r2 = run("write", {{"file_path", ps1.string()},
                                {"content", "Write-Output \"再见\"\n"}});
        check(r2.has_value() && slurp(ps1).starts_with("\xEF\xBB\xBF")
              && !slurp(ps1).starts_with("\xEF\xBB\xBF\xEF\xBB\xBF"),
              "write: overwriting a .ps1 still has exactly one BOM");

        auto ascii_ps1 = root / "ascii.ps1";
        auto r3 = run("write", {{"file_path", ascii_ps1.string()},
                                {"content", "Write-Output \"ok\"\n"}});
        check(r3.has_value() && !slurp(ascii_ps1).starts_with("\xEF\xBB\xBF"),
              "write: pure-ASCII .ps1 stays plain UTF-8 (no BOM)");

        // edit of an existing BOM-less UTF-8 .ps1 doesn't strip anything and
        // keeps the file valid; a UTF-8 BOM file stays a UTF-8 BOM file.
        auto bom_ps1 = root / "bom.ps1";
        spit(bom_ps1, std::string("\xEF\xBB\xBF") + "Write-Output \"你好\"\n");
        auto ed = run("edit", {{"path", bom_ps1.string()},
                               {"edits", json::array({{{"old_text", "你好"},
                                                       {"new_text", "您好"}}})}});
        check(ed.has_value() && slurp(bom_ps1)
                                   == std::string("\xEF\xBB\xBF") + "Write-Output \"您好\"\n",
              "edit: keeps the UTF-8 BOM and the Chinese text of a .ps1");
    }

    // ── .cmd/.bat: CRLF endings + a code-page switch for non-ASCII ───────
    {
        auto cmd = root / "cn.cmd";
        auto r = run("write", {{"file_path", cmd.string()},
                               {"content", "@echo off\necho 你好\n"}});
        const auto bytes = slurp(cmd);
        check(r.has_value() && bytes.starts_with("@chcp 65001>nul\r\n"),
              "write: non-ASCII .cmd gets @chcp 65001>nul first");
        check(bytes.find("echo 你好\r\n") != std::string::npos
              && bytes.find('\n') != std::string::npos
              && [&] { for (std::size_t i = 0; i < bytes.size(); ++i)
                           if (bytes[i] == '\n' && (i == 0 || bytes[i - 1] != '\r'))
                               return false;
                       return true; }(),
              "write: .cmd is CRLF throughout");
        auto r2 = run("write", {{"file_path", cmd.string()}, {"content", bytes}});
        const auto again = slurp(cmd);
        check(r2.has_value() && again.starts_with("@chcp 65001>nul\r\n")
              && again.find("@chcp 65001>nul\r\n@chcp 65001>nul") == std::string::npos,
              "write: .cmd code-page switch is not duplicated");

        auto ascii_cmd = root / "ascii.cmd";
        auto ra = run("write", {{"file_path", ascii_cmd.string()},
                                {"content", "@echo off\necho hi\n"}});
        const auto ab = slurp(ascii_cmd);
        check(ra.has_value() && ab.starts_with("@echo off\r\n")
              && ab.find("chcp") == std::string::npos,
              "write: pure-ASCII .cmd gets CRLF but no chcp");
    }

    // ── legacy GBK/ANSI files stay GBK through read/grep/edit/replace ────
    {
        bool lossy = false;
        const std::string gbk_raw = te::encode_text(
            "你好，世界\n第二行：中文测试\n", te::TextEncoding::LegacyAnsi, &lossy);
        const bool gbk_ok = !lossy && !te::is_valid_utf8(gbk_raw)
            && te::detect_text_encoding(gbk_raw) == te::TextEncoding::LegacyAnsi;
        if (gbk_ok) {
            const auto gbk = root / "gbk.txt";
            spit(gbk, gbk_raw);
            auto rd = run("read", {{"path", gbk.string()}});
            check(has(rd, "你好，世界") && has(rd, "GBK/ANSI"),
                  "read: GBK file is decoded to UTF-8 and labelled");
            check(!has(rd, "binary"), "read: GBK file is not refused as binary");

            auto gr = run("grep", {{"pattern", "中文测试"}, {"path", root.string()}});
            check(has(gr, "gbk.txt"), "grep: a Chinese pattern finds a GBK file");

            auto ed = run("edit", {{"path", gbk.string()},
                                   {"edits", json::array({{{"old_text", "你好"},
                                                           {"new_text", "您好"}}})}});
            check(ed.has_value() && has(ed, "GBK/ANSI"),
                  "edit: GBK file edit succeeds and reports the kept encoding");
            check(slurp(gbk) == te::encode_text("您好，世界\n第二行：中文测试\n",
                                                 te::TextEncoding::LegacyAnsi),
                  "edit: GBK file is still GBK bytes on disk");
            auto rd2 = run("read", {{"path", gbk.string()}});
            check(has(rd2, "您好，世界"), "read: edited GBK file reads back");

            // apply_patch keeps GBK too.
            auto ap = run("apply_patch", {{"path", gbk.string()},
                                          {"patch",
                                           "--- a/gbk.txt\n+++ b/gbk.txt\n@@ -1 +1 @@\n"
                                           "-您好，世界\n+再见，世界\n"}});
            check(ap.has_value() && slurp(gbk) == te::encode_text(
                                        "再见，世界\n第二行：中文测试\n",
                                        te::TextEncoding::LegacyAnsi),
                  "apply_patch: GBK file stays GBK on disk");

            // write over a GBK file keeps GBK when the new text fits.
            auto wr = run("write", {{"file_path", gbk.string()},
                                    {"content", "新的内容\n"}});
            check(wr.has_value() && has(wr, "kept")
                  && slurp(gbk) == te::encode_text("新的内容\n",
                                                    te::TextEncoding::LegacyAnsi),
                  "write: overwriting a GBK file keeps GBK when the text fits");

            auto rp = run("replace", {{"path", root.string()}, {"glob", "gbk.txt"},
                                      {"find", "新的"}, {"replacement", "旧的"},
                                      {"apply", true}});
            check(rp.has_value()
                  && slurp(gbk) == te::encode_text("旧的内容\n",
                                                    te::TextEncoding::LegacyAnsi),
                  "replace: matches the decoded text and writes GBK back");

            // Content GBK cannot represent: saved as UTF-8 and the result says
            // so up front rather than writing '?' bytes.
            auto wl = run("write", {{"file_path", gbk.string()},
                                    {"content", "\xF0\x9F\x98\x80 emoji\n"}});
            check(wl.has_value() && has(wl, "UTF-8")
                  && slurp(gbk) == "\xF0\x9F\x98\x80 emoji\n",
                  "write: non-GBK text falls back to UTF-8 with a warning");

            // jx-assistant's rule: a character the legacy page cannot represent
            // is a REFUSED edit (file untouched, error names the code point),
            // never a '?' silently written into the file.
            const auto gbk_reject = root / "gbk_reject.txt";
            const std::string reject_orig =
                te::encode_text("echo 中文\r\n", te::TextEncoding::LegacyAnsi);
            spit(gbk_reject, reject_orig);
            auto ed_bad = run("edit", {{"path", gbk_reject.string()},
                                       {"edits", json::array({{{"old_text", "中文"},
                                                               {"new_text", "中文 \xF0\x9F\x98\x80"}}})}});
            check(!ed_bad.has_value()
                      && ed_bad.error().detail.find("U+1F600") != std::string::npos
                      && slurp(gbk_reject) == reject_orig,
                  "edit: a char GBK cannot represent is refused (file untouched, U+1F600 named)");

            auto ap_bad = run("apply_patch", {{"path", gbk_reject.string()},
                                              {"patch",
                                               "--- a/gbk_reject.txt\n+++ b/gbk_reject.txt\n"
                                               "@@ -1 +1 @@\n-echo 中文\n+echo \xF0\x9F\x98\x80\n"}});
            check(!ap_bad.has_value()
                      && ap_bad.error().detail.find("U+1F600") != std::string::npos
                      && slurp(gbk_reject) == reject_orig,
                  "apply_patch: same refusal for a legacy-encoded file");
        } else {
            std::printf("skip: ANSI code page is not GBK on this host\n");
        }
    }

    // ── UTF-16LE with BOM (PowerShell `>` / Out-File) is text, not binary ─
    {
        const auto u16 = root / "utf16.txt";
        const std::string body = "你好，世界\nsecond line\n";
        spit(u16, te::encode_text(body, te::TextEncoding::Utf16Le));

        auto rd = run("read", {{"path", u16.string()}});
        check(has(rd, "你好，世界") && has(rd, "UTF-16LE"),
              "read: UTF-16LE file is decoded and labelled");
        check(!has(rd, "binary"), "read: UTF-16LE file is not refused as binary");

        auto gr = run("grep", {{"pattern", "second line"}, {"path", root.string()}});
        check(has(gr, "utf16.txt"), "grep: finds text in a UTF-16LE file");

        auto gr2 = run("grep", {{"pattern", "你好"}, {"path", root.string()}});
        check(has(gr2, "utf16.txt"), "grep: Chinese pattern finds a UTF-16LE file");

        auto ed = run("edit", {{"path", u16.string()},
                               {"edits", json::array({{{"old_text", "second line"},
                                                       {"new_text", "second line edited"}}})}});
        const auto after = slurp(u16);
        check(ed.has_value() && after.starts_with("\xFF\xFE")
              && after == te::encode_text("你好，世界\nsecond line edited\n",
                                          te::TextEncoding::Utf16Le),
              "edit: edited UTF-16LE file stays UTF-16LE on disk");

        auto rp = run("replace", {{"path", root.string()}, {"glob", "utf16.txt"},
                                  {"find", "second"}, {"replacement", "2nd"},
                                  {"apply", true}});
        check(rp.has_value()
              && slurp(u16) == te::encode_text("你好，世界\n2nd line edited\n",
                                                te::TextEncoding::Utf16Le),
              "replace: UTF-16LE file stays UTF-16LE on disk");

        // BOM-less UTF-16LE ASCII (redirected tool output without BOM) is
        // still text, not binary.
        const auto u16_nobom = root / "utf16_nobom.txt";
        const std::string nb = te::encode_text("plain ascii line\none more\n",
                                               te::TextEncoding::Utf16Le);
        spit(u16_nobom, nb.substr(2));   // drop the BOM
        auto rdnb = run("read", {{"path", u16_nobom.string()}});
        check(has(rdnb, "plain ascii line"), "read: BOM-less UTF-16LE ASCII is decoded");
    }

    // ── byte-capped captures end mid-character; mojibake detection ────────
    {
        const std::string whole = "第一行：你好，世界\n第二行：销售订单与采购订单中文";
        for (int cut = 1; cut <= 3; ++cut) {
            std::string piece = whole.substr(0, whole.size() - static_cast<std::size_t>(cut));
            std::string want = piece;
            while (!want.empty() && !te::is_valid_utf8(want)) want.pop_back();
            check(te::to_valid_utf8(piece) == want,
                  "to_valid_utf8 (mcp-cpp): a cut UTF-8 tail is trimmed, not re-decoded as GBK");
            check(::xibe::tools::util::to_valid_utf8(piece) == want,
                  "to_valid_utf8 (xibe): same tail trim");
        }
#ifdef _WIN32
        // Mixed capture: a GBK line followed by a UTF-8 line cut mid-character.
        std::string mixed = te::encode_text("cmd 的中文提示\r\n", te::TextEncoding::LegacyAnsi);
        const std::string tail = "最后一行中文";
        mixed += tail.substr(0, tail.size() - 1);
        const std::string fixed = te::to_valid_utf8(mixed);
        check(fixed.find("cmd 的中文提示") != std::string::npos
                  && fixed.find("最后一行中") != std::string::npos
                  && fixed.find("\xEF\xBF\xBD") == std::string::npos,
              "to_valid_utf8: mixed GBK + cut UTF-8 keeps both lines readable");
#endif
        check(!te::looks_mojibake("正常中文：销售订单与采购订单的执行情况，English 123。"),
              "looks_mojibake: normal Chinese is not flagged");
        check(te::looks_mojibake("閿€鍞崟鍒楄〃"),
              "looks_mojibake: UTF-8 decoded as GBK is flagged");
        check(te::looks_mojibake("hello \xEF\xBF\xBD world"),
              "looks_mojibake: U+FFFD is flagged");
        check(!te::looks_mojibake("这里有一个字：銆"),
              "looks_mojibake: a single stray sample char is not enough");
    }

    std::printf("%d checks, %d failures\n", g_checks, g_fails);
    if (g_fails == 0) { std::printf("PASSED\n"); return 0; }
    std::printf("FAILED\n");
    return 1;
}
