#include "ai/ProcessRunner.hpp"
#include "core/Platform.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <system_error>
#include <thread>

#if HEM_WINDOWS
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#else
    #include <cerrno>
    #include <csignal>
    #include <fcntl.h>
    #include <poll.h>
    #include <sys/wait.h>
    #include <unistd.h>
#endif

namespace hem::ai {

namespace fs = std::filesystem;

std::string quoteWindowsArg(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos) return a;
    std::string out = "\"";
    std::size_t backslashes = 0;
    for (const char c : a) {
        if (c == '\\') { ++backslashes; continue; }
        if (c == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(c);
        }
        backslashes = 0;
    }
    out.append(backslashes * 2, '\\');
    out.push_back('"');
    return out;
}

std::string findExecutable(const std::string& name, const std::vector<std::string>& extraDirs) {
    std::error_code ec;
    const fs::path p(name);
    if (p.is_absolute()) return fs::is_regular_file(p, ec) ? name : std::string();

    std::vector<std::string> dirs;
    if (const char* path = std::getenv("PATH")) {
#if HEM_WINDOWS
        const char sep = ';';
#else
        const char sep = ':';
#endif
        std::string s(path);
        std::size_t start = 0;
        while (start <= s.size()) {
            const auto end = s.find(sep, start);
            std::string d = s.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (d.size() >= 2 && d.front() == '"' && d.back() == '"') d = d.substr(1, d.size() - 2);
            if (!d.empty()) dirs.push_back(d);
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    dirs.insert(dirs.end(), extraDirs.begin(), extraDirs.end());
#if HEM_WINDOWS
    const char* exts[] = {".exe", ".cmd", ".bat"};
#else
    const char* exts[] = {""};
#endif
    for (const char* ext : exts) {
        for (const auto& d : dirs) {
            const fs::path cand = fs::path(d) / (name + ext);
            if (!fs::is_regular_file(cand, ec)) continue;
#if !HEM_WINDOWS
            if (::access(cand.c_str(), X_OK) != 0) continue;
#endif
            return cand.string();
        }
    }
    return {};
}

#if HEM_WINDOWS

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

void drain(HANDLE h, std::string* sink) {
    char buf[8192];
    for (;;) {
        DWORD got = 0;
        if (!::ReadFile(h, buf, sizeof buf, &got, nullptr) || got == 0) break;
        if (sink->size() < 32u * 1024u * 1024u) sink->append(buf, got);
    }
}

bool endsWithNoCase(const std::string& s, const char* suffix) {
    const std::string suf(suffix);
    if (s.size() < suf.size()) return false;
    for (std::size_t i = 0; i < suf.size(); ++i) {
        char a = s[s.size() - suf.size() + i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (a != suf[i]) return false;
    }
    return true;
}

} // namespace

ProcessResult runProcess(const std::string& program, const std::vector<std::string>& args,
                         const std::string& stdinText, const std::string& workingDir,
                         int timeoutSeconds) {
    ProcessResult r;
    std::string cmd;
    std::wstring appName;
    if (endsWithNoCase(program, ".cmd") || endsWithNoCase(program, ".bat")) {
        // cmd.exe /s /c "<whole line>": the outer quotes are stripped and the
        // rest runs as typed.
        std::string line = quoteWindowsArg(program);
        for (const auto& a : args) line += " " + (a.empty() ? std::string("\"\"") : quoteWindowsArg(a));
        cmd = "cmd.exe /d /s /c \"" + line + "\"";
        char sys[MAX_PATH] = {};
        ::GetSystemDirectoryA(sys, MAX_PATH);
        appName = widen(std::string(sys) + "\\cmd.exe");
    } else {
        cmd = quoteWindowsArg(program);
        for (const auto& a : args) cmd += " " + (a.empty() ? std::string("\"\"") : quoteWindowsArg(a));
        appName = widen(program);
    }

    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr, errR = nullptr, errW = nullptr;
    if (!::CreatePipe(&inR, &inW, &sa, 0) || !::CreatePipe(&outR, &outW, &sa, 0) || !::CreatePipe(&errR, &errW, &sa, 0)) {
        r.launchError = "could not make pipes";
        for (HANDLE h : {inR, inW, outR, outW, errR, errW}) if (h) ::CloseHandle(h);
        return r;
    }
    ::SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);

    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }

    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inR;
    si.hStdOutput = outW;
    si.hStdError = errW;
    PROCESS_INFORMATION pi{};
    std::wstring wcmd = widen(cmd);
    const std::wstring wdir = widen(workingDir);
    const BOOL ok = ::CreateProcessW(appName.c_str(), wcmd.data(), nullptr, nullptr, TRUE,
                                     CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                                     nullptr, wdir.empty() ? nullptr : wdir.c_str(), &si, &pi);
    ::CloseHandle(inR);
    ::CloseHandle(outW);
    ::CloseHandle(errW);
    if (!ok) {
        r.launchError = "could not start " + program + " (Windows error " + std::to_string(::GetLastError()) + ")";
        ::CloseHandle(inW); ::CloseHandle(outR); ::CloseHandle(errR);
        if (job) ::CloseHandle(job);
        return r;
    }
    if (job) ::AssignProcessToJobObject(job, pi.hProcess);
    ::ResumeThread(pi.hThread);
    r.started = true;

    std::thread tOut(drain, outR, &r.out);
    std::thread tErr(drain, errR, &r.err);
    std::thread tIn([inW, &stdinText] {
        std::size_t done = 0;
        while (done < stdinText.size()) {
            DWORD wrote = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(stdinText.size() - done, 65536));
            if (!::WriteFile(inW, stdinText.data() + done, chunk, &wrote, nullptr) || wrote == 0) break;
            done += wrote;
        }
        ::CloseHandle(inW);
    });

    const DWORD waitMs = static_cast<DWORD>(timeoutSeconds) * 1000u;
    if (::WaitForSingleObject(pi.hProcess, waitMs) == WAIT_TIMEOUT) {
        r.timedOut = true;
        if (job) ::TerminateJobObject(job, 1);
        else     ::TerminateProcess(pi.hProcess, 1);
        ::WaitForSingleObject(pi.hProcess, 5000);
    }
    DWORD code = 0;
    ::GetExitCodeProcess(pi.hProcess, &code);
    r.exitCode = static_cast<int>(code);
    // Anything the program started that is still holding the pipes open
    // goes with the job, so the readers finish.
    if (job) ::TerminateJobObject(job, 0);
    tIn.join();
    tOut.join();
    tErr.join();
    ::CloseHandle(outR);
    ::CloseHandle(errR);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    if (job) ::CloseHandle(job);
    return r;
}

#else

ProcessResult runProcess(const std::string& program, const std::vector<std::string>& args,
                         const std::string& stdinText, const std::string& workingDir,
                         int timeoutSeconds) {
    ProcessResult r;
    int pin[2], pout[2], perr[2];
    if (::pipe(pin) != 0) { r.launchError = "could not make pipes"; return r; }
    if (::pipe(pout) != 0) { ::close(pin[0]); ::close(pin[1]); r.launchError = "could not make pipes"; return r; }
    if (::pipe(perr) != 0) {
        ::close(pin[0]); ::close(pin[1]); ::close(pout[0]); ::close(pout[1]);
        r.launchError = "could not make pipes";
        return r;
    }
    int report[2];   // tells the parent if exec failed
    if (::pipe(report) != 0) {
        for (int f : {pin[0], pin[1], pout[0], pout[1], perr[0], perr[1]}) ::close(f);
        r.launchError = "could not make pipes";
        return r;
    }
    ::fcntl(report[1], F_SETFD, FD_CLOEXEC);

    std::vector<std::string> store;
    store.push_back(program);
    store.insert(store.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (auto& s : store) argv.push_back(s.data());
    argv.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        for (int f : {pin[0], pin[1], pout[0], pout[1], perr[0], perr[1], report[0], report[1]}) ::close(f);
        r.launchError = "fork failed";
        return r;
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        ::dup2(pin[0], 0);
        ::dup2(pout[1], 1);
        ::dup2(perr[1], 2);
        for (int f : {pin[0], pin[1], pout[0], pout[1], perr[0], perr[1], report[0]}) ::close(f);
        if (!workingDir.empty() && ::chdir(workingDir.c_str()) != 0) {
            const int e = errno;
            (void)!::write(report[1], &e, sizeof e);
            ::_exit(127);
        }
        ::execv(program.c_str(), argv.data());
        const int e = errno;
        (void)!::write(report[1], &e, sizeof e);
        ::_exit(127);
    }
    ::setpgid(pid, pid);
    ::close(pin[0]);
    ::close(pout[1]);
    ::close(perr[1]);
    ::close(report[1]);
    int childErr = 0;
    const auto n = ::read(report[0], &childErr, sizeof childErr);
    ::close(report[0]);
    if (n == static_cast<ssize_t>(sizeof childErr)) {
        ::close(pin[1]); ::close(pout[0]); ::close(perr[0]);
        ::waitpid(pid, nullptr, 0);
        r.launchError = "could not start " + program + " (errno " + std::to_string(childErr) + ")";
        return r;
    }
    r.started = true;

    ::signal(SIGPIPE, SIG_IGN);
    ::fcntl(pin[1], F_SETFL, O_NONBLOCK);
    std::size_t sent = 0;
    if (stdinText.empty()) { ::close(pin[1]); pin[1] = -1; }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
    bool outOpen = true, errOpen = true;
    char buf[8192];
    while (outOpen || errOpen || pin[1] >= 0) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) { r.timedOut = true; break; }
        pollfd fds[3];
        int nf = 0;
        int iOut = -1, iErr = -1, iIn = -1;
        if (outOpen) { fds[nf] = {pout[0], POLLIN, 0}; iOut = nf++; }
        if (errOpen) { fds[nf] = {perr[0], POLLIN, 0}; iErr = nf++; }
        if (pin[1] >= 0) { fds[nf] = {pin[1], POLLOUT, 0}; iIn = nf++; }
        const int pr = ::poll(fds, static_cast<nfds_t>(nf), static_cast<int>(std::min<long long>(left, 250)));
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) continue;
        if (iOut >= 0 && (fds[iOut].revents & (POLLIN | POLLHUP | POLLERR))) {
            const auto k = ::read(pout[0], buf, sizeof buf);
            if (k <= 0) outOpen = false; else r.out.append(buf, static_cast<std::size_t>(k));
        }
        if (iErr >= 0 && (fds[iErr].revents & (POLLIN | POLLHUP | POLLERR))) {
            const auto k = ::read(perr[0], buf, sizeof buf);
            if (k <= 0) errOpen = false; else r.err.append(buf, static_cast<std::size_t>(k));
        }
        if (iIn >= 0 && (fds[iIn].revents & (POLLOUT | POLLERR | POLLHUP))) {
            const auto k = (fds[iIn].revents & POLLOUT)
                ? ::write(pin[1], stdinText.data() + sent, stdinText.size() - sent) : -1;
            if (k > 0) sent += static_cast<std::size_t>(k);
            if (k <= 0 || sent >= stdinText.size()) { ::close(pin[1]); pin[1] = -1; }
        }
    }
    if (r.timedOut) ::kill(-pid, SIGKILL);
    if (pin[1] >= 0) ::close(pin[1]);
    ::close(pout[0]);
    ::close(perr[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    ::kill(-pid, SIGKILL);   // anything it left behind in its group
    r.exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return r;
}

#endif

} // namespace hem::ai
