#pragma once
// win_shell_encode — the pure, platform-independent PowerShell command
// encoder used by the Ctrl+G code-block runner's Windows path.
//
// A PowerShell block is run via `powershell -EncodedCommand <base64>`, where
// the base64 is of the UTF-16LE (little-endian) bytes of the script. This is
// PowerShell's documented contract: -EncodedCommand sidesteps every layer of
// cmd.exe / argv quoting (nested quotes, newlines, `$vars`, `&|<>` all pass
// through untouched) because the whole script is one opaque base64 argument.
//
// This lives in a header \u2014 not buried #if _WIN32 in codeblock.cpp \u2014 so the
// encoder can be unit-tested on ANY platform. A bug here (wrong endianness,
// bad base64 padding) would silently corrupt EVERY PowerShell block on
// Windows, and that branch can't be compiled on the Linux/macOS dev+CI hosts;
// making the transform pure + testable is the honest way to cover it.

#include <cstddef>
#include <string>
#include <string_view>

namespace xibe::win_shell {

// Base64-encode `bytes` (standard alphabet, '=' padded). Pure; no deps.
// `constexpr` so the whole transform is compile-time evaluable, which lets
// the known-answer self-check at the bottom of this header run at build time
// on EVERY platform (see the static_assert block) — the Windows runner path
// can't be compiled on the Linux/macOS CI hosts, so a compile-time proof is
// the only cross-platform guard against silently corrupting encoded scripts.
[[nodiscard]] constexpr std::string base64(const std::string& bytes) {
    static constexpr char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string enc;
    enc.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const unsigned b0 = static_cast<unsigned char>(bytes[i]);
        const unsigned b1 = i + 1 < bytes.size() ? static_cast<unsigned char>(bytes[i + 1]) : 0u;
        const unsigned b2 = i + 2 < bytes.size() ? static_cast<unsigned char>(bytes[i + 2]) : 0u;
        const unsigned triple = (b0 << 16) | (b1 << 8) | b2;
        enc.push_back(kB64[(triple >> 18) & 0x3F]);
        enc.push_back(kB64[(triple >> 12) & 0x3F]);
        enc.push_back(i + 1 < bytes.size() ? kB64[(triple >> 6) & 0x3F] : '=');
        enc.push_back(i + 2 < bytes.size() ? kB64[triple & 0x3F] : '=');
    }
    return enc;
}

// One UTF-16 code unit (or a surrogate pair) as little-endian bytes.
[[nodiscard]] constexpr std::string utf16le_unit(char32_t u) {
    std::string out;
    if (u <= 0xFFFF) {
        out.push_back(static_cast<char>(u & 0xFF));
        out.push_back(static_cast<char>((u >> 8) & 0xFF));
    } else {
        const char32_t v  = u - 0x10000;
        const char32_t hi = 0xD800 + (v >> 10);
        const char32_t lo = 0xDC00 + (v & 0x3FF);
        out.push_back(static_cast<char>(hi & 0xFF));
        out.push_back(static_cast<char>((hi >> 8) & 0xFF));
        out.push_back(static_cast<char>(lo & 0xFF));
        out.push_back(static_cast<char>((lo >> 8) & 0xFF));
    }
    return out;
}

// Widen `body` (UTF-8) to UTF-16LE bytes. -EncodedCommand wants UTF-16LE, so a
// non-ASCII script — a Chinese path, a Chinese string literal — has to be
// DECODED to code units first. Copying one byte per unit turned every Chinese
// character into two garbage units. Invalid/lone bytes become U+FFFD.
[[nodiscard]] constexpr std::string to_utf16le_bytes(const std::string& body) {
    std::string bytes;
    bytes.reserve(body.size() * 2);
    for (std::size_t i = 0; i < body.size();) {
        const unsigned char b0 = static_cast<unsigned char>(body[i]);
        char32_t cp   = 0xFFFD;
        std::size_t need = 0;
        if (b0 < 0x80)                { cp = b0;         need = 0; }
        else if ((b0 & 0xE0) == 0xC0) { cp = b0 & 0x1F;   need = 1; }
        else if ((b0 & 0xF0) == 0xE0) { cp = b0 & 0x0F;   need = 2; }
        else if ((b0 & 0xF8) == 0xF0) { cp = b0 & 0x07;   need = 3; }
        bool ok = true;
        for (std::size_t k = 1; ok && k <= need; ++k) {
            if (i + k >= body.size()) { ok = false; break; }
            const unsigned char bk = static_cast<unsigned char>(body[i + k]);
            if ((bk & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (bk & 0x3F);
        }
        if (!ok) { cp = 0xFFFD; need = 0; }
        bytes += utf16le_unit(cp);
        i += need + 1;
    }
    return bytes;
}

// The full `-EncodedCommand` payload (base64 of UTF-16LE), no `powershell`
// prefix \u2014 so tests can assert the payload directly.
[[nodiscard]] constexpr std::string encoded_command(const std::string& body) {
    return base64(to_utf16le_bytes(body));
}

// PowerShell 5.1 encoding prologue, prepended to every block xibe runs.
// $OutputEncoding=ASCII / [Console]::OutputEncoding=OEM / Get-Content 等按 ANSI
// 解读 ⇒ 中文丢字或乱码；写面（Out-File/Set-Content）刻意不设，避免给 .bat/.cmd
// 写出 BOM。try/catch 防止无控制台会话在首行死掉。
[[nodiscard]] constexpr std::string_view ps51_prologue() {
    return "try{$OutputEncoding=[Console]::OutputEncoding=[Text.Encoding]::UTF8;"
           "$PSDefaultParameterValues['Get-Content:Encoding']='utf8';"
           "$PSDefaultParameterValues['Select-String:Encoding']='utf8';"
           "$PSDefaultParameterValues['Import-Csv:Encoding']='utf8'}catch{}; ";
}

// The complete command line the Windows runner spawns for a PowerShell block.
[[nodiscard]] constexpr std::string powershell_command(const std::string& body) {
    return "powershell -NoProfile -ExecutionPolicy Bypass -EncodedCommand "
         + encoded_command(std::string{ps51_prologue()} + body);
}

// ---------------------------------------------------------------------------
// Compile-time known-answer test. These vectors were generated with the
// documented ground truth
//     python3 -c 'import base64;print(base64.b64encode(S.encode("utf-16-le")))'
// which is byte-identical to PowerShell's
//     [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes(S))
// Because encoded_command is constexpr, these static_asserts FAIL THE BUILD
// — on Linux, macOS, and Windows alike — if the endianness or base64 padding
// ever regresses. No ctest run required; a plain `cmake --build` proves it,
// since this header is included by the always-compiled codeblock.cpp TU.
namespace detail {
consteval bool kat(const char* body, const char* want) {
    return encoded_command(std::string(body)) == std::string(want);
}
static_assert(kat("", ""),                                    "empty");
static_assert(kat("A", "QQA="),                               "single char / 2-pad");
static_assert(kat("AB", "QQBCAA=="),                          "1-pad boundary");
static_assert(kat("echo hi", "ZQBjAGgAbwAgAGgAaQA="),         "ascii + space");
static_assert(kat("Write-Host \"x\"",
                  "VwByAGkAdABlAC0ASABvAHMAdAAgACIAeAAiAA=="), "quotes / cmdlet");
static_assert(kat("a\nb", "YQAKAGIA"),                        "embedded newline");
} // namespace detail

} // namespace xibe::win_shell
