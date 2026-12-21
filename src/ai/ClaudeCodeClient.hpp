#pragma once

#include <string>
#include <vector>

namespace hem::ai {

// Runs the Claude Code command-line program ("claude") on this PC in its
// one-shot print mode, signed in with the producer's own Claude
// subscription, and returns Claude's text answer.
//
// This is the ONE part of RiffForge that uses the internet, and only when
// the producer picks "Claude (my subscription)" in the AI Arranger. What is
// sent: the arranger instructions, the request, and the current piano-roll
// notes / beat steps as text. No audio, no files.
//
// How it is run (Claude Code docs, code.claude.com/docs/en/headless):
//   claude -p --output-format json --system-prompt-file <file>
//          --tools "" --no-session-persistence [--model <alias>]
// with the request on stdin, in an empty temporary folder. Not --bare:
// bare mode does not use the subscription login. --tools "" switches all
// of Claude Code's tools off, so it can only answer in text. The JSON
// answer's "is_error" is checked before "result" is used.
// If this Claude Code is too old for a flag, the call is retried once with
// the bare minimum (-p --output-format json, instructions on stdin).
class ClaudeCodeClient {
public:
    struct Result {
        bool        ok = false;
        std::string content;     // Claude's answer text
        std::string error;       // plain words when !ok
        double      seconds = 0.0;
    };

    // Where to look for the program. Empty = search PATH and the usual
    // install folders. Tests point this at a stand-in program.
    void setExecutable(std::string path) { exe_ = std::move(path); }
    void setTimeoutSeconds(int s) noexcept { timeoutSec_ = (s < 10) ? 10 : (s > 900 ? 900 : s); }

    // Full path of the claude program, or "" if it is not installed.
    std::string locate() const;

    // "claude --version" output (first line), or "" if it would not run.
    std::string version() const;

    // Ask once. `model` is "" / "default" for Claude Code's own default,
    // or an alias such as "sonnet", "opus", "haiku".
    Result ask(const std::string& systemPrompt, const std::string& userText,
               const std::string& model) const;

    // The model choices shown in the window.
    static std::vector<std::string> modelChoices();

private:
    std::string exe_;
    int         timeoutSec_ = 240;
};

} // namespace hem::ai
