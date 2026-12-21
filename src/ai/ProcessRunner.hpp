#pragma once

#include <string>
#include <vector>

namespace hem::ai {

// Run a program, feed it text on stdin, collect stdout and stderr, and
// stop it (and everything it started) if it runs past the time limit.
// Blocking: call from a worker thread.
//
// Windows: CreateProcess with pipes, no console window, inside a Job
// Object that kills the whole process tree when the run ends or times
// out, so nothing is left running. A .cmd/.bat program is started through
// cmd.exe. Linux: fork/exec in its own process group.
struct ProcessResult {
    bool        started  = false;   // the program could be launched at all
    bool        timedOut = false;
    int         exitCode = -1;
    std::string out;                // stdout
    std::string err;                // stderr
    std::string launchError;        // why it could not start
};

ProcessResult runProcess(const std::string& program,
                         const std::vector<std::string>& args,
                         const std::string& stdinText,
                         const std::string& workingDir,
                         int timeoutSeconds);

// Windows command-line quoting for one argument (the rules the Microsoft
// C runtime uses to split argv). Public for testing.
std::string quoteWindowsArg(const std::string& a);

// Look for an executable by name: an absolute path is checked as is,
// otherwise each PATH folder is tried (with .exe and .cmd on Windows) and
// then `extraDirs`. Returns "" if not found.
std::string findExecutable(const std::string& name, const std::vector<std::string>& extraDirs = {});

} // namespace hem::ai
