// Plugin windows must never hold up RiffForge's own window.
//
// Each stand-in window redraws the way a plugin window does (a 33 ms Windows
// timer, the speed the HEM plugins ask for) and takes 40 ms over it, which is
// what a real one takes on a computer without a graphics card. Before the
// fix the message loop never got to the end of them.
//
// Windows only: other systems have no plugin windows.

#include "TestKit.hpp"
#include "ui/EventPump.hpp"

#ifdef _WIN32
#  include <windows.h>
#  include <algorithm>
#  include <array>
#  include <string>
#endif

namespace hem::test {

#ifdef _WIN32

namespace {

double nowMs() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return 1000.0 * static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}
void busy(double ms) { for (const double t = nowMs(); nowMs() - t < ms;) {} }

constexpr int    kWindows   = 4;
constexpr double kDrawMs    = 40.0;
constexpr double kGiveUpMs  = 2500.0;     // the timers stop here, so that a loop that never ends does end

struct FakeWindow { HWND hwnd = nullptr; int draws = 0; bool click = false; double clickAt = 0.0; };
std::array<FakeWindow, kWindows> gWindows;
double                           gStart = 0.0;
int                              gMenuTicks = 0;

LRESULT CALLBACK fakeProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    for (auto& f : gWindows) {
        if (f.hwnd != h) continue;
        if (msg == WM_TIMER) {
            if (nowMs() - gStart > kGiveUpMs) { KillTimer(h, 1); return 0; }
            busy(kDrawMs);
            ++f.draws;
            return 0;
        }
        if (msg == WM_LBUTTONDOWN) { f.click = true; f.clickAt = nowMs(); return 0; }
        if (msg == WM_APP) {                       // "a menu is open": a loop of its own for 400 ms
            MSG m;
            for (const double t = nowMs(); nowMs() - t < 400.0; Sleep(1))
                while (nowMs() - t < 400.0 && PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
            return 0;
        }
    }
    return DefWindowProcW(h, msg, w, l);
}

void openWindows(bool timers) {
    static const bool once = [] {
        WNDCLASSW wc{};
        wc.lpfnWndProc   = &fakeProc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"HemFakePluginWindow";
        return RegisterClassW(&wc) != 0;
    }();
    (void)once;
    gStart = nowMs();
    for (auto& f : gWindows) {
        f      = {};
        f.hwnd = CreateWindowExW(0, L"HemFakePluginWindow", L"", WS_OVERLAPPED, 0, 0, 64, 64, nullptr, nullptr,
                                 GetModuleHandleW(nullptr), nullptr);
        if (timers) SetTimer(f.hwnd, 1, 33, nullptr);
    }
}
void closeWindows() {
    for (auto& f : gWindows) { DestroyWindow(f.hwnd); f = {}; }
}

} // namespace

void runWindowGates() {
    {
        openWindows(true);
        check(gWindows[0].hwnd != nullptr && gWindows[3].hwnd != nullptr, "PLUGIN WINDOWS: four test windows open");
        Sleep(60);                                 // every timer is due
        int    frames = 0;
        double worst = 0.0, last = nowMs();
        while (nowMs() - gStart < 2000.0) {
            hem::ui::pumpMessages(8.0);
            const double t = nowMs();
            worst = std::max(worst, t - last);
            last  = t;
            ++frames;
        }
        std::string draws;
        int fewest = 1 << 30, most = 0;
        for (const auto& f : gWindows) {
            draws += (draws.empty() ? "" : ", ") + std::to_string(f.draws);
            fewest = std::min(fewest, f.draws);
            most   = std::max(most, f.draws);
        }
        closeWindows();
        check(frames >= 20 && worst < 120.0,
              "PLUGIN WINDOWS: with four slow windows open RiffForge keeps getting its turn",
              std::to_string(frames) + " turns in 2 s, longest wait " + std::to_string(static_cast<int>(worst)) + " ms");
        check(fewest >= 5 && most <= 2 * fewest, "PLUGIN WINDOWS: every one of the four is still redrawn, fairly",
              "redraws: " + draws);
    }
    {
        openWindows(true);
        Sleep(60);
        PostMessageW(gWindows[2].hwnd, WM_LBUTTONDOWN, 0, 0);
        const double t = nowMs();
        hem::ui::pumpMessages(8.0);
        const bool   got  = gWindows[2].click;
        const double took = got ? gWindows[2].clickAt - t : -1.0;
        closeWindows();
        check(got && took < 20.0, "PLUGIN WINDOWS: a mouse click is handled before any redraw",
              got ? std::to_string(static_cast<int>(took)) + " ms" : "not handled in this turn");
    }
    {
        openWindows(false);
        gMenuTicks = 0;
        {
            hem::ui::ModalTicker ticker([] { ++gMenuTicks; }, 15, 0);
            PostMessageW(gWindows[1].hwnd, WM_APP, 0, 0);
            hem::ui::pumpMessages(8.0);
        }
        const int during = gMenuTicks;
        PostMessageW(gWindows[1].hwnd, WM_APP, 0, 0);
        hem::ui::pumpMessages(8.0);
        closeWindows();
        check(during >= 8, "PLUGIN WINDOWS: the picture keeps moving while a plugin's menu is open or a window is dragged",
              std::to_string(during) + " updates in 0.4 s");
        check(gMenuTicks == during, "PLUGIN WINDOWS: the extra updates stop with the ticker");
    }
    {
        // A slow computer: one picture takes 60 ms. "Handle messages until
        // none are left" (what GLFW does) must still come to an end, or no
        // click is ever answered.
        int pictures = 0;
        hem::ui::ModalTicker ticker([&] { ++pictures; Sleep(60); }, 15, 40);
        Sleep(60);
        const auto t0 = GetTickCount64();
        MSG m;
        while (GetTickCount64() - t0 < 1500 && PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        const auto took = GetTickCount64() - t0;
        check(took < 300 && pictures >= 1, "SLOW COMPUTER: drawing in between never keeps RiffForge from its clicks",
              "back after " + std::to_string(took) + " ms, " + std::to_string(pictures) + " picture(s)");
    }
}

#else

void runWindowGates() {
    const auto r = hem::ui::pumpMessages(8.0);
    hem::ui::ModalTicker ticker([] {}, 15, 40);
    check(r.handled == 0 && !r.quit, "PLUGIN WINDOWS: Windows only, nothing to do on this system");
}

#endif

} // namespace hem::test
