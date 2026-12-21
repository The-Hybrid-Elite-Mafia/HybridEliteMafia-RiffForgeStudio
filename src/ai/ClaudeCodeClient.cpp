#include "ai/ClaudeCodeClient.hpp"
#include "ai/MiniJson.hpp"
#include "ai/ProcessRunner.hpp"
#include "core/Platform.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <system_error>

namespace hem::ai {

namespace fs = std::filesystem;

namespace {

std::string envOr(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

// Folders Claude Code is usually installed to, besides PATH.
std::vector<std::string> usualInstallDirs() {
    std::vector<std::string> d;
#if HEM_WINDOWS
    if (auto p = envOr("USERPROFILE"); !p.empty()) d.push_back(p + "\\.local\\bin");   // native installer
    if (auto p = envOr("APPDATA"); !p.empty())     d.push_back(p + "\\npm");           // npm install -g
#else
    if (auto p = envOr("HOME"); !p.empty()) {
        d.push_back(p + "/.local/bin");
        d.push_back(p + "/.claude/local");
    }
#endif
    return d;
}

// A fresh empty folder for one run; removed afterwards.
struct TempRunDir {
    fs::path path;
    TempRunDir() {
        std::error_code ec;
        static std::atomic<unsigned> counter{0};
        std::random_device rd;
        const fs::path base = fs::temp_directory_path(ec) / "hem-riffforge-arranger";
        fs::create_directories(base, ec);
        for (int i = 0; i < 20; ++i) {
            const fs::path p = base / ("run-" + std::to_string(rd()) + "-" + std::to_string(counter++));
            if (fs::create_directory(p, ec)) { path = p; return; }
        }
    }
    ~TempRunDir() {
        std::error_code ec;
        if (!path.empty()) fs::remove_all(path, ec);
    }
};

std::string firstLine(const std::string& s) {
    std::string t = s.substr(0, s.find_first_of("\r\n"));
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
    return t;
}

std::string shorten(const std::string& s, std::size_t n) {
    std::string t;
    for (const char c : s) {
        t.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
        if (t.size() >= n) { t += "..."; break; }
    }
    return t;
}

bool looksLikeUnknownFlag(const ProcessResult& p) {
    const std::string all = p.err + p.out;
    return all.find("unknown option") != std::string::npos ||
           all.find("Unknown option") != std::string::npos ||
           all.find("unknown argument") != std::string::npos ||
           all.find("error: option") != std::string::npos;
}

} // namespace

std::vector<std::string> ClaudeCodeClient::modelChoices() {
    return {"default", "sonnet", "opus", "haiku"};
}

std::string ClaudeCodeClient::locate() const {
    if (!exe_.empty()) return findExecutable(exe_);
    return findExecutable("claude", usualInstallDirs());
}

std::string ClaudeCodeClient::version() const {
    const std::string exe = locate();
    if (exe.empty()) return {};
    TempRunDir dir;
    const auto p = runProcess(exe, {"--version"}, {}, dir.path.string(), 30);
    if (!p.started || p.timedOut || p.exitCode != 0) return {};
    return firstLine(p.out);
}

ClaudeCodeClient::Result ClaudeCodeClient::ask(const std::string& systemPrompt,
                                               const std::string& userText,
                                               const std::string& model) const {
    Result r;
    const std::string exe = locate();
    if (exe.empty()) {
        r.error = "Claude Code is not installed on this PC (the 'claude' program was not found)";
        return r;
    }
    TempRunDir dir;
    if (dir.path.empty()) { r.error = "could not make a temporary folder"; return r; }
    const fs::path promptFile = dir.path / "arranger-instructions.txt";
    {
        std::ofstream f(promptFile, std::ios::binary);
        f << systemPrompt;
        if (!f) { r.error = "could not write the instructions file"; return r; }
    }

    std::vector<std::string> args = {"-p", "--output-format", "json",
                                     "--system-prompt-file", promptFile.string(),
                                     "--tools", "", "--no-session-persistence"};
    if (!model.empty() && model != "default") { args.push_back("--model"); args.push_back(model); }

    const auto t0 = std::chrono::steady_clock::now();
    ProcessResult p = runProcess(exe, args, userText, dir.path.string(), timeoutSec_);
    if (p.started && !p.timedOut && p.exitCode != 0 && looksLikeUnknownFlag(p)) {
        // Older Claude Code: the minimum flags, instructions in front of the request.
        std::vector<std::string> minimal = {"-p", "--output-format", "json"};
        if (!model.empty() && model != "default") { minimal.push_back("--model"); minimal.push_back(model); }
        p = runProcess(exe, minimal, "INSTRUCTIONS:\n" + systemPrompt + "\n\n" + userText,
                       dir.path.string(), timeoutSec_);
    }
    r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    if (!p.started) { r.error = "Claude Code would not start: " + p.launchError; return r; }
    if (p.timedOut) {
        r.error = "Claude took longer than " + std::to_string(timeoutSec_) + " s and was stopped";
        return r;
    }
    const auto pr = json::parse(p.out);
    if (!pr.ok || !pr.value.isObject()) {
        const std::string why = !p.err.empty() ? p.err : p.out;
        r.error = "Claude Code did not answer (exit " + std::to_string(p.exitCode) + ")" +
                  (why.empty() ? std::string() : ": " + shorten(why, 220));
        return r;
    }
    const json::Value* isErr = pr.value.find("is_error");
    const json::Value* result = pr.value.find("result");
    const std::string text = (result && result->isString()) ? result->asString() : std::string();
    if ((isErr && isErr->isBool() && isErr->asBool()) || p.exitCode != 0) {
        r.error = "Claude said no" + (text.empty() ? std::string() : ": " + shorten(text, 220)) +
                  " (check that Claude Code is signed in and your usage limit is not used up)";
        return r;
    }
    if (text.empty()) { r.error = "Claude's answer was empty"; return r; }
    r.content = text;
    r.ok = true;
    return r;
}

} // namespace hem::ai
