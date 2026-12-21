// Stand-in for the Claude Code "claude" program, used only by the AI
// Arranger tests. It answers like `claude -p --output-format json` does
// (an object with "is_error" and "result") and writes what it was given
// to the file named by FAKE_CLAUDE_LOG so the tests can check it.
//
// FAKE_CLAUDE_MODE:
//   good      (default) a valid arranger answer
//   error     is_error true, like a signed-out Claude Code, exit 1
//   oldflags  refuses --tools / --system-prompt-file / --no-session-persistence
//             like an older version, otherwise answers like "good"
//   garbage   prints plain text and exits 2
//   hang      never answers (the caller's time limit must stop it)
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
    #include <fcntl.h>
    #include <io.h>
#endif

namespace {

std::string jsonQuote(const std::string& s) {
    std::string o = "\"";
    for (const char c : s) {
        switch (c) {
        case '"':  o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n";  break;
        case '\r': o += "\\r";  break;
        case '\t': o += "\\t";  break;
        default:   o.push_back(c);
        }
    }
    return o + "\"";
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::vector<std::string> args(argv + 1, argv + argc);
    if (args.size() == 1 && args[0] == "--version") {
        std::printf("9.9.9 (Claude Code)\n");
        return 0;
    }
    const char* m = std::getenv("FAKE_CLAUDE_MODE");
    const std::string mode = m ? m : "good";

    if (mode == "oldflags") {
        for (const auto& a : args)
            if (a == "--tools" || a == "--system-prompt-file" || a == "--no-session-persistence") {
                std::fprintf(stderr, "error: unknown option '%s'\n", a.c_str());
                return 1;
            }
    }
    if (mode == "hang") {
        std::this_thread::sleep_for(std::chrono::seconds(600));
        return 0;
    }

    const std::string input((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());

    // What the instructions file held (if one was passed).
    std::string sys;
    for (std::size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == "--system-prompt-file") {
            std::ifstream f(args[i + 1], std::ios::binary);
            std::stringstream ss;
            ss << f.rdbuf();
            sys = ss.str();
        }
    if (const char* logPath = std::getenv("FAKE_CLAUDE_LOG")) {
        std::ofstream log(logPath, std::ios::binary);
        log << "ARGC " << args.size() << "\n";
        for (const auto& a : args) log << "ARG [" << a << "]\n";
        log << "SYS " << (sys.find("AI Arranger") != std::string::npos ? "ok" : "missing") << "\n";
        log << "STDIN\n" << input;
    }

    if (mode == "garbage") {
        std::printf("Something went wrong\n");
        return 2;
    }
    if (mode == "error") {
        std::printf("{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":true,"
                    "\"result\":\"Not logged in. Please run /login\"}\n");
        return 1;
    }
    const std::string answer =
        "Here you go:\n{\"reply\":\"Claude: banjo roll and a steady 808.\","
        "\"roll\":{\"action\":\"replace\",\"notes\":[{\"start\":0,\"length\":240,\"pitch\":62,\"velocity\":100},"
        "{\"start\":240,\"length\":240,\"pitch\":65,\"velocity\":96},{\"start\":480,\"length\":480,\"pitch\":69,\"velocity\":110}]},"
        "\"beat\":{\"action\":\"replace\",\"lanes\":{\"808\":[1,9,17,25]}}}";
    std::printf("{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"result\":%s,"
                "\"session_id\":\"fake\"}\n", jsonQuote(answer).c_str());
    return 0;
}
