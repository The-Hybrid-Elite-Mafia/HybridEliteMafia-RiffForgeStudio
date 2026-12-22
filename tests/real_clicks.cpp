// Real mouse and keyboard on the real RiffForge window (Windows only).
//
//   real_clicks --app RiffForge.exe --out DIR [--only clips] [--drag-by helper]
//
// Starts the app, drags files onto it from another window, moves, trims,
// fades, splits and deletes clips, renames and deletes tracks, clicks SNAP,
// presses Ctrl+Z and Ctrl+Y, clicks UNDO, REDO, SPLIT and DELETE and turns
// the eight knobs of the instrument panel. After every edit it presses SAVE
// and reads the saved song from outside, so the app is not asked how it did.
// With HEM plugins installed it also opens their windows and counts how often
// RiffForge's own picture still changes.
//
// `--drag-by helper` is for a rehearsal in Wine, whose own drag does not reach
// windows like ours: the file drag is then left to a helper outside Wine. It
// reads DIR/drag.txt (from x y, to x y), drags, and removes the file.
//
// The app gets its own empty Documents folder under DIR. Writes pictures,
// report.txt and a bounce with the song it was made from. Exit 1 on any
// failure.

#include "midi/MidiFile.hpp"
#include "project/HemProject.hpp"
#include "project/WavIo.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/PianoRollView.hpp"
#include "tools/MiniPng.hpp"

#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using hem::project::HemProject;

std::ofstream g_report;
int           g_passed = 0, g_failed = 0;
fs::path      g_out;

void line(const std::string& text) {
    std::printf("%s\n", text.c_str());
    std::fflush(stdout);
    g_report << text << '\n' << std::flush;
}
void check(bool ok, const std::string& what, const std::string& detail = {}) {
    line(std::string(ok ? "[PASS] " : "[FAIL] ") + what + (ok || detail.empty() ? "" : "\n       " + detail));
    ++(ok ? g_passed : g_failed);
}
void     wait(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
double   seconds() { return static_cast<double>(GetTickCount64()) / 1000.0; }
double   exactly() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
template <class... A> std::string fmt(std::format_string<A...> f, A&&... a) { return std::format(f, std::forward<A>(a)...); }

// ---- Mouse and keys --------------------------------------------------------

POINT g_hand{0, 0};                                    // where this program last put the mouse

void mouseTo(int x, int y) {
    g_hand = {x, y};
    INPUT in{};
    in.type       = INPUT_MOUSE;
    in.mi.dx      = static_cast<LONG>((x * 65536LL + 32768) / std::max(1, GetSystemMetrics(SM_CXSCREEN)));
    in.mi.dy      = static_cast<LONG>((y * 65536LL + 32768) / std::max(1, GetSystemMetrics(SM_CYSCREEN)));
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    SendInput(1, &in, sizeof in);
}
void mouseButton(bool down) {
    // Under Wine a busy window can send the mouse back to an older place.
    POINT now{};
    if (GetCursorPos(&now) && (std::abs(now.x - g_hand.x) > 1 || std::abs(now.y - g_hand.y) > 1)) {
        line(fmt("(the mouse had been moved from {},{} to {},{}: put back)", g_hand.x, g_hand.y, now.x, now.y));
        mouseTo(g_hand.x, g_hand.y);
        wait(30);
    }
    INPUT in{};
    in.type       = INPUT_MOUSE;
    in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    SendInput(1, &in, sizeof in);
}
void keyEvent(WORD vk, bool down) {
    INPUT in{};
    in.type       = INPUT_KEYBOARD;
    in.ki.wVk     = vk;
    in.ki.wScan   = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = (down ? 0u : KEYEVENTF_KEYUP) | (vk == VK_DELETE ? KEYEVENTF_EXTENDEDKEY : 0u);
    SendInput(1, &in, sizeof in);
}
void key(WORD vk, bool ctrl = false) {
    if (ctrl) { keyEvent(VK_CONTROL, true); wait(40); }
    keyEvent(vk, true);
    wait(80);
    keyEvent(vk, false);
    if (ctrl) { wait(40); keyEvent(VK_CONTROL, false); }
    wait(350);
}
void type(const std::string& text) {
    for (const char c : text) {
        const SHORT k = VkKeyScanA(c);
        if (HIBYTE(k) & 1) keyEvent(VK_SHIFT, true);
        keyEvent(LOBYTE(k), true);
        wait(30);
        keyEvent(LOBYTE(k), false);
        if (HIBYTE(k) & 1) keyEvent(VK_SHIFT, false);
        wait(30);
    }
}

// ---- Pictures --------------------------------------------------------------

struct Shot { int w = 0, h = 0; std::vector<std::uint8_t> rgba; };
Shot grab(int x, int y, int w, int h) {
    Shot s{w, h, std::vector<std::uint8_t>(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4)};
    HDC     screen = GetDC(nullptr);
    HDC     mem    = CreateCompatibleDC(screen);
    HBITMAP bmp    = CreateCompatibleBitmap(screen, w, h);
    HGDIOBJ old    = SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, w, h, screen, x, y, SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize     = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth    = w;
    bi.bmiHeader.biHeight   = -h;
    bi.bmiHeader.biPlanes   = 1;
    bi.bmiHeader.biBitCount = 32;
    GetDIBits(mem, bmp, 0, static_cast<UINT>(h), s.rgba.data(), &bi, DIB_RGB_COLORS);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    for (std::size_t i = 0; i + 3 < s.rgba.size(); i += 4) {
        std::swap(s.rgba[i], s.rgba[i + 2]);
        s.rgba[i + 3] = 255;
    }
    return s;
}
int g_picture = 0;
void picture(const std::string& name) {
    const Shot s = grab(0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    char n[8];
    std::snprintf(n, sizeof n, "%02d_", ++g_picture % 100);
    hem::tools::writeRgbaPng((g_out / (n + name + ".png")).string(), s.rgba.data(), s.w, s.h);
}

// ---- A window to drag files from, like Explorer ----------------------------

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"   // Windows' own interface has none
#endif
struct DropSource final : IDropSource {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** p) override {
        *p = (id == IID_IUnknown || id == IID_IDropSource) ? this : nullptr;
        return *p != nullptr ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE   AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE   Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL esc, DWORD keys) override {
        return esc ? DRAGDROP_S_CANCEL : (keys & MK_LBUTTON) ? S_OK : DRAGDROP_S_DROP;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
};
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

std::vector<fs::path> g_files;            // one row each, then a row with all of them
constexpr int         kRow = 34;
std::atomic<HWND>     g_filesWindow{nullptr};
int                   g_filesX = 0, g_filesY = 40;
bool                  g_helperDrags = false;
std::mutex            g_dragLock;
std::string           g_lastDrag = "no drag was started by this program";

void dragFiles(const std::vector<fs::path>& files) {
    std::vector<LPITEMIDLIST> full;
    for (const auto& f : files)
        if (LPITEMIDLIST id = ILCreateFromPathW(f.wstring().c_str())) full.push_back(id);
    IShellFolder* folder = nullptr;
    LPCITEMIDLIST last   = nullptr;
    if (!full.empty() && SUCCEEDED(SHBindToParent(full[0], IID_IShellFolder, reinterpret_cast<void**>(&folder), &last))) {
        std::vector<LPCITEMIDLIST> names;
        for (auto* id : full) names.push_back(ILFindLastID(id));
        IDataObject* data = nullptr;
        if (SUCCEEDED(folder->GetUIObjectOf(nullptr, static_cast<UINT>(names.size()), names.data(), IID_IDataObject, nullptr,
                                            reinterpret_cast<void**>(&data)))) {
            DropSource source;
            DWORD      effect = 0;
            const HRESULT hr = DoDragDrop(data, &source, DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK, &effect);
            const std::scoped_lock lock(g_dragLock);
            g_lastDrag = std::format("Windows' drag of {} file(s) ended with {} and effect {}", files.size(),
                                     hr == DRAGDROP_S_DROP ? "a drop" : hr == DRAGDROP_S_CANCEL ? "a cancel" : "an error", effect);
            data->Release();
        }
        folder->Release();
    }
    for (auto* id : full) ILFree(id);
}
LRESULT CALLBACK filesProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_LBUTTONDOWN) {
        const auto row = static_cast<std::size_t>(std::max(0, static_cast<int>(HIWORD(lp))) / kRow);
        if (row < g_files.size()) dragFiles({g_files[row]});
        else                      dragFiles(g_files);
        return 0;
    }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        for (std::size_t i = 0; i <= g_files.size(); ++i) {
            const std::wstring t = i < g_files.size() ? g_files[i].filename().wstring() : L"ALL OF THEM";
            TextOutW(dc, 10, static_cast<int>(i) * kRow + 9, t.c_str(), static_cast<int>(t.size()));
        }
        EndPaint(w, &ps);
        return 0;
    }
    if (m == WM_CLOSE) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(w, m, wp, lp);
}
void filesWindow() {
    OleInitialize(nullptr);
    WNDCLASSW c{};
    c.lpfnWndProc   = filesProc;
    c.hInstance     = GetModuleHandleW(nullptr);
    c.lpszClassName = L"HemFiles";
    c.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));   // the arrow
    c.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
    RegisterClassW(&c);
    g_filesWindow = CreateWindowExW(WS_EX_TOPMOST, L"HemFiles", L"Files", WS_POPUP | WS_VISIBLE, g_filesX, g_filesY, 220,
                                    kRow * (static_cast<int>(g_files.size()) + 1), nullptr, nullptr, c.hInstance, nullptr);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    DestroyWindow(g_filesWindow);
    OleUninitialize();
}

// ---- The app ---------------------------------------------------------------

struct App {
    PROCESS_INFORMATION proc{};
    HWND                window = nullptr;
    std::jthread              brake;                    // makes the PC look slow
    mutable std::atomic<bool> letGo = false;            // the brake rests
    fs::path            docs;
    int                 x0 = 0, y0 = 0, w = 1, h = 1;   // its picture on the screen

    std::vector<HWND> windows() const {
        struct Find { DWORD pid; std::vector<HWND> found; } f{proc.dwProcessId, {}};
        EnumWindows([](HWND hw, LPARAM p) -> BOOL {
            auto& ff = *reinterpret_cast<Find*>(p);
            DWORD pid = 0;
            GetWindowThreadProcessId(hw, &pid);
            if (pid == ff.pid && IsWindowVisible(hw)) ff.found.push_back(hw);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&f));
        return f.found;
    }
    void front() const { BringWindowToTop(window); SetForegroundWindow(window); wait(200); }

    bool start(const fs::path& exe, const fs::path& home) {
        docs = home / "Documents" / "RiffForge Studio";
        std::error_code ec;
        fs::create_directories(home / "Documents", ec);
        SetEnvironmentVariableW(L"USERPROFILE", home.wstring().c_str());
        SetEnvironmentVariableW(L"HEM_HEADLESS", L"1");
        STARTUPINFOW si{};
        si.cb = sizeof si;
        std::wstring cmd = L"\"" + exe.wstring() + L"\"";
        if (!CreateProcessW(exe.wstring().c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                            exe.parent_path().wstring().c_str(), &si, &proc)) return false;
        for (int i = 0; i < 300 && window == nullptr; ++i) {
            wait(100);
            for (HWND hw : windows()) {
                wchar_t t[200] = {};
                GetWindowTextW(hw, t, 199);
                if (std::wstring(t).find(L"RiffForge") != std::wstring::npos) window = hw;
            }
        }
        if (window == nullptr) return false;
        // The whole window on the screen, the file window beside it.
        const int width = std::min(1920, GetSystemMetrics(SM_CXSCREEN) - 240);
        RECT r{0, 0, width, width * 9 / 16};
        AdjustWindowRect(&r, static_cast<DWORD>(GetWindowLongW(window, GWL_STYLE)), FALSE);
        SetWindowPos(window, HWND_TOP, 0, 0, r.right - r.left, r.bottom - r.top, SWP_SHOWWINDOW);
        wait(3000);
        front();
        RECT  c{};
        POINT p{0, 0};
        GetClientRect(window, &c);
        ClientToScreen(window, &p);
        x0 = p.x; y0 = p.y; w = std::max(1L, c.right); h = std::max(1L, c.bottom);
        return true;
    }
    // Two or three pictures a second, like a PC with heavy plugin windows
    // open: after each picture the app's window thread stands still for the
    // rest of 0.4 s. A machine that is slow already is held up less.
    void slowDown() {
        brake = std::jthread([this](std::stop_token enough) {
            while (!enough.stop_requested()) {
                if (letGo) { wait(20); continue; }
                const double from = exactly();
                DWORD_PTR    r    = 0;
                wait(45);
                SendMessageTimeoutW(window, WM_NULL, 0, 0, SMTO_NORMAL, 2000, &r);
                wait(10);                               // into its next picture, not between two
                SuspendThread(proc.hThread);
                wait(std::max(20, 400 - static_cast<int>((exactly() - from) * 1000.0)));
                ResumeThread(proc.hThread);
            }
        });
    }
    // Until the app has gone round its loop a few times more.
    void caughtUp() const {
        for (int i = 0; i < 5; ++i) {
            DWORD_PTR r = 0;
            SendMessageTimeoutW(window, WM_NULL, 0, 0, SMTO_NORMAL, 5000, &r);
            wait(20);
        }
    }
    void stop() {
        brake = {};
        if (proc.hProcess == nullptr) return;
        PostMessageW(window, WM_CLOSE, 0, 0);
        if (WaitForSingleObject(proc.hProcess, 8000) != WAIT_OBJECT_0) TerminateProcess(proc.hProcess, 1);
        CloseHandle(proc.hProcess);
        CloseHandle(proc.hThread);
        proc = {};
    }

    // Everything below speaks the faceplate's own 1920 x 1080 places.
    int  sx(double cx) const { return x0 + static_cast<int>(std::lround(cx * w / 1920.0)); }
    int  sy(double cy) const { return y0 + static_cast<int>(std::lround(cy * h / 1080.0)); }
    void point(double cx, double cy) const { mouseTo(sx(cx), sy(cy)); wait(60); }
    void click(double cx, double cy, int settle = 250) const {
        point(cx, cy);
        mouseButton(true); wait(120); mouseButton(false);
        wait(settle);
    }
    void drag(double ax, double ay, double bx, double by) const {
        point(ax, ay);
        mouseButton(true); wait(150);
        for (int i = 1; i <= 12; ++i) { mouseTo(sx(ax + (bx - ax) * i / 12.0), sy(ay + (by - ay) * i / 12.0)); wait(35); }
        wait(200);
        mouseButton(false);
        wait(300);
    }
    // Drag a row of the file window (its last row: all files) onto the app.
    void drop(std::size_t row, double cx, double cy) const {
        letGo = true;                                   // some drag sources give up on a slow window
        wait(450);
        const int ax = g_filesX + 60, ay = g_filesY + static_cast<int>(row) * kRow + 18, bx = sx(cx), by = sy(cy);
        if (g_helperDrags) {
            std::ofstream(g_out / "drag.tmp") << ax << ' ' << ay << ' ' << bx << ' ' << by << '\n';
            std::error_code ec;
            fs::rename(g_out / "drag.tmp", g_out / "drag.txt", ec);
            for (int i = 0; i < 100 && fs::exists(g_out / "drag.txt", ec); ++i) wait(100);
        } else {
            mouseTo(ax, ay); wait(150);
            mouseButton(true); wait(250);
            for (int i = 1; i <= 16; ++i) { mouseTo(ax + (bx - ax) * i / 16, ay + (by - ay) * i / 16); wait(35); }
            wait(400);
            mouseButton(false);
        }
        wait(1000);
        front();
        wait(300);
        letGo = false;
    }
    // A control of the faceplate, by its name on that page.
    static hem::ui::Rect place(hem::ui::Tab tab, std::string_view name) {
        std::size_t n = 0;
        const auto* all = hem::ui::controlManifest(n);
        for (std::size_t i = 0; i < n; ++i)
            if (all[i].tab == tab && all[i].name == name) return all[i].rect;
        return {};
    }
    void press(hem::ui::Tab tab, std::string_view name) const {
        const auto r = place(tab, name);
        click(r.x + r.w * 0.5, r.y + r.h * 0.5, 350);
    }
    Shot see(const hem::ui::Rect& r) const { return grab(sx(r.x), sy(r.y), sx(r.x + r.w) - sx(r.x), sy(r.y + r.h) - sy(r.y)); }
    // BOUNCE on the ARRANGE page; copies the file to `to`.
    hem::project::WavBuffer bounce(const fs::path& to) const {
        const auto before = files(".wav");
        click(1663, 132);
        fs::path made;
        for (int i = 0; i < 300 && made.empty(); ++i) {
            wait(100);
            for (const auto& f : files(".wav"))
                if (before.count(f) == 0) made = f;
        }
        // Written to the end: it has stopped growing for 1.5 s.
        std::error_code ec;
        std::uintmax_t  size = 0;
        for (int still = 0, i = 0; still < 15 && i < 600; ++i) {
            wait(100);
            const auto now = fs::file_size(made, ec);
            still = !ec && now == size && now > 1000 ? still + 1 : 0;
            size  = now;
        }
        fs::remove(to, ec);
        fs::copy_file(made, to, ec);
        return ec ? hem::project::WavBuffer{} : hem::project::readWav(to.string());
    }
    void undo(int n = 1) const { while (n-- > 0) key('Z', true); }
    void redo(int n = 1) const { while (n-- > 0) key('Y', true); }

    std::set<fs::path> files(const char* ext) const {
        std::set<fs::path> s;
        std::error_code ec;
        for (const auto& e : fs::recursive_directory_iterator(docs, ec))
            if (e.path().extension() == ext) s.insert(e.path());
        return s;
    }
    // Press SAVE and read the song that was written. Saves are named by the
    // second, so an earlier one is removed first.
    HemProject save(std::string* text = nullptr) const {
        std::error_code ec;
        for (const auto& f : files(".hemproj")) fs::remove(f, ec);
        click(1720, 92, 100);
        HemProject p;
        bool ok = false;
        for (int i = 0; i < 100 && !ok; ++i) {
            wait(100);
            const auto now = files(".hemproj");
            if (!now.empty()) { wait(200); p = HemProject::loadFromFile(now.begin()->string(), &ok); }
        }
        if (text != nullptr) *text = ok ? describe(p) : "SAVE wrote nothing";
        return p;
    }
    static std::string describe(const HemProject& p) {
        std::string s;
        for (std::size_t t = 0; t < p.tracks.size(); ++t) {
            s += "[" + p.tracks[t].name;
            for (const auto& c : p.audioClips)
                if (c.trackIndex == static_cast<int>(t))
                    s += " | " + fmt("{:.6f} +{:.6f}", static_cast<double>(c.timelineStartSamples) / 48000.0, static_cast<double>(c.lengthSamples) / 48000.0) +
                         fmt(" from {:.6f} in {:.6f}", static_cast<double>(c.sourceOffsetSamples) / 48000.0, static_cast<double>(c.fadeInSamples) / 48000.0) +
                         fmt(" out {:.6f}", static_cast<double>(c.fadeOutSamples) / 48000.0) + " <" + fs::path(c.wavPath).filename().string() + ">";
            for (const auto& v : p.vst3Slots)
                if (v.channel == static_cast<int>(t)) s += " | plugin " + fs::path(v.modulePath).filename().string();
            s += "] ";
        }
        return s;
    }
};

// Places on the ARRANGE page: seconds at 120 BPM, 26 of them across.
double X(double sec) { return 676.0 + sec / 26.0 * 748.0; }
double Y(int row, double part = 0.5) { return 323.0 + 49.0 * row + 4.0 + part * 40.0; }
constexpr double kNameX = 560.0;

// What a test expects of clip `n` of track `row`, in seconds.
struct Clip { double start, length, from = 0.0; };
bool has(const HemProject& p, int row, const std::vector<Clip>& want, double slack = 0.0005) {
    std::vector<hem::project::AudioClipEntry> c;
    for (const auto& a : p.audioClips)
        if (a.trackIndex == row) c.push_back(a);
    if (c.size() != want.size()) return false;
    std::sort(c.begin(), c.end(), [](const auto& a, const auto& b) { return a.timelineStartSamples < b.timelineStartSamples; });
    for (std::size_t i = 0; i < c.size(); ++i)
        if (std::fabs(static_cast<double>(c[i].timelineStartSamples) / 48000.0 - want[i].start) > slack ||
            std::fabs(static_cast<double>(c[i].lengthSamples) / 48000.0 - want[i].length) > slack ||
            std::fabs(static_cast<double>(c[i].sourceOffsetSamples) / 48000.0 - want[i].from) > slack)
            return false;
    return true;
}
float knob(const HemProject& p, int row, hem::ui::MixerField f) {
    for (const auto& [id, v] : p.params)
        if (id == static_cast<std::int32_t>(hem::ui::mixerParam(row, f))) return v;
    return -1.0f;
}
bool snapOn(const HemProject& p) {
    for (const auto& [id, v] : p.params)
        if (id == static_cast<std::int32_t>(hem::ui::ParamId::SessionSnap)) return v >= 0.5f;
    return true;
}
bool named(const HemProject& p, std::size_t row, const std::string& name) { return row < p.tracks.size() && p.tracks[row].name == name; }

bool threeTracks(App& a) {
    std::string s;
    for (std::size_t i = 0; i < 3; ++i) a.drop(i, 1600, 430);
    const auto p = a.save(&s);
    { const std::scoped_lock lock(g_dragLock); s += "(" + g_lastDrag + ")"; }
    const bool ok = p.tracks.size() == 3 && named(p, 0, "Banjo take") && has(p, 0, {{0, 8}}) && has(p, 1, {{0, 8}}) && has(p, 2, {{0, 8}});
    check(ok, "DROP: three files dragged onto the window make three tracks", s);
    picture("dropped");
    if (!ok) check(false, "the rest of this part was not run: it needs those three tracks");
    return ok;
}

void clipClicks(App& a) {
    std::string s;
    if (!threeTracks(a)) return;
    a.drag(X(2), Y(0), X(8), Y(1));
    auto p = a.save(&s);
    check(has(p, 0, {}) && has(p, 1, {{0, 8}, {6, 8}}), "CLIPS: a clip dragged 6 s to the right and one track down", s);
    picture("moved");
    a.undo();
    p = a.save(&s);
    check(has(p, 0, {{0, 8}}) && has(p, 1, {{0, 8}}), "UNDO: it goes back", s);
    a.redo();
    p = a.save(&s);
    check(has(p, 0, {}) && has(p, 1, {{0, 8}, {6, 8}}), "REDO: it moves again", s);
    a.undo();
    a.drag(X(8) - 3, Y(0, 0.8), X(6) - 3, Y(0, 0.8));
    a.drag(X(0) + 3, Y(0, 0.8), X(1) + 3, Y(0, 0.8));
    p = a.save(&s);
    check(has(p, 0, {{1, 5, 1}}), "CLIPS: both edges dragged in", s);
    a.drag(X(1) + 2, Y(0, 0.05), X(2) + 2, Y(0, 0.05));
    a.drag(X(6) - 2, Y(0, 0.05), X(4.5) - 2, Y(0, 0.05));
    p = a.save(&s);
    const auto fade = [&](bool in) {
        for (const auto& c : p.audioClips)
            if (c.trackIndex == 0) return static_cast<double>(in ? c.fadeInSamples : c.fadeOutSamples) / 48000.0;
        return 0.0;
    };
    check(std::fabs(fade(true) - 1.0) < 0.1 && std::fabs(fade(false) - 1.5) < 0.1, "CLIPS: fades pulled in with the orange grips", s);
    picture("trimmed_and_faded");
    a.point(X(3), Y(0));
    key('S');
    p = a.save(&s);
    check(has(p, 0, {{1, 2, 1}, {3, 3, 3}}), "CLIPS: S splits the clip under the mouse", s);
    picture("split");
    a.click(X(4), Y(0));
    key(VK_DELETE);
    p = a.save(&s);
    check(has(p, 0, {{1, 2, 1}}), "CLIPS: Delete removes the picked piece", s);
    a.undo(6);
    p = a.save(&s);
    check(has(p, 0, {{0, 8}}) && fade(true) == 0.0 && fade(false) == 0.0, "UNDO: six steps, back to the start", s);
    a.redo(6);
    p = a.save(&s);
    check(has(p, 0, {{1, 2, 1}}), "REDO: six steps forward", s);

    // Leave a song with every kind of edit, and its bounce, to compare with Audacity.
    a.undo();
    a.drop(3, X(10.05), Y(0));
    a.drag(X(2), Y(1), X(5), Y(1));
    a.point(X(3), Y(2));
    key('S');
    a.drag(X(5), Y(2), X(9), Y(1));
    p = a.save(&s);
    std::ofstream(g_out / "song.txt") << s << "\n";
    float peak = 0.0f;
    for (const auto& ch : a.bounce(g_out / "bounce.wav").channels)
        for (const float v : ch) peak = std::max(peak, std::fabs(v));
    check(peak > 0.05f && peak < 1.0f, std::format("BOUNCE: the edited song is written, loudest peak {:.3f}", peak), s);
    picture("song_to_compare");
}

void snapClicks(App& a) {
    std::string s;
    if (!threeTracks(a)) return;
    a.drop(3, X(10.05), Y(0));
    auto p = a.save(&s);
    check(p.tracks.size() == 3 && has(p, 0, {{0, 8}, {10, 2}}), "DROP: a file let go on track 1 at bar 6 lands there, on the grid", s);
    a.undo();
    p = a.save(&s);
    check(has(p, 0, {{0, 8}}), "UNDO: takes it off", s);
    a.click(1342, 116);
    p = a.save(&s);
    check(!snapOn(p), "SNAP: a click on the readout turns it off", s);
    picture("snap_off");
    const auto start = [&] {
        for (const auto& c : p.audioClips)
            if (c.trackIndex == 1) return static_cast<double>(c.timelineStartSamples) / 48000.0;
        return -1.0;
    };
    const auto onGrid = [&] { const double g = start() * 8.0; return std::fabs(g - std::round(g)) < 1e-4; };
    a.drag(X(2), Y(1), X(3.3), Y(1));
    p = a.save(&s);
    check(std::fabs(start() - 1.3) < 0.08 && !onGrid(), "SNAP off: a dragged clip stays where you let go", s);
    a.undo();
    a.click(1342, 116);
    a.drag(X(2), Y(1), X(3.3), Y(1));
    p = a.save(&s);
    check(snapOn(p) && std::fabs(start() - 1.3) < 0.14 && onGrid(), "SNAP on: the same drag lands on the grid", s);
    a.drop(4, 1600, 430);
    p = a.save(&s);
    check(p.tracks.size() == 7, "DROP: four files at once make four tracks", s);
    picture("seven_tracks");
    a.undo();
    p = a.save(&s);
    check(p.tracks.size() == 3, "UNDO: one step takes all four off", s);
}

// Two taps on the skull half a second apart, three times over. The tempo has
// to come from the clicks, however late the app gets round to them.
void tapClicks(App& a) {
    for (const int gap : {500, 420, 610}) {
        std::string s;
        wait(2500);                                   // a new series
        a.point(1507, 115);
        const auto tap = [] { mouseButton(true); const double at = exactly(); wait(60); mouseButton(false); return at; };
        const double first = tap();
        wait(gap - 60);
        const double real = tap() - first;
        wait(600);
        const double got = 60.0 / a.save(&s).bpm;
        check(std::fabs(got - real) < 0.04, fmt("TAP TEMPO: taps {:.0f} ms apart give {:.0f} ms", real * 1000.0, got * 1000.0));
    }
}

// A note drawn in the piano roll, and the plugin list lying over the clips.
void rollClicks(App& a, bool plugins) {
    using hem::ui::PianoRollEditor;
    std::string s;
    if (!threeTracks(a)) return;
    a.click(1182, 214, 500);
    const double step = PianoRollEditor::kGridW / 32.0, row = PianoRollEditor::kGridY + 10.5 * PianoRollEditor::kRowH;
    a.drag(PianoRollEditor::kGridX + 8.5 * step, row, PianoRollEditor::kGridX + 13.5 * step, row);
    a.click(583, 212, 500);
    auto p = a.save(&s);
    hem::midi::MidiFile notes;
    for (const auto& c : p.midiClips) notes.parseBytes(c.smfBytes);
    const bool one = notes.notes().size() == 1;
    const auto n   = one ? notes.notes()[0] : hem::midi::Note{};
    check(one && n.startTick == 8 * PianoRollEditor::kStepTicks && n.lengthTicks == 6 * PianoRollEditor::kStepTicks - 10, "PIANO ROLL: a note drawn from step 9 to step 14",
          fmt("{} notes, the first from tick {} for {}", notes.notes().size(), n.startTick, n.lengthTicks));
    if (!plugins) return;
    a.click(1596, 392);                               // an empty slot opens the plugin list
    wait(20000);                                      // the first scan opens every plugin once
    a.caughtUp();
    picture("plugin_list");
    a.drag(X(2), Y(1), X(4), Y(1));
    p = a.save(&s);
    check(has(p, 1, {{0, 8}}), "PLUGIN LIST: a drag on it leaves the clip underneath alone", s);
    a.click(1335, 170);                               // its X
    a.caughtUp();                                     // gone from the screen
    a.drag(X(2), Y(1), X(4), Y(1));
    p = a.save(&s);
    check(has(p, 1, {{2, 8}}), "PLUGIN LIST: closed, the same drag moves the clip", s);
    picture("plugin_list_closed");
}

// UNDO, REDO, SPLIT and DELETE on the bottom rail.
void buttonClicks(App& a) {
    using hem::ui::Tab;
    std::string s;
    if (!threeTracks(a)) return;
    a.press(Tab::ArrangeRiffLab, "Transport.Play");
    wait(3000);
    a.press(Tab::ArrangeRiffLab, "Transport.Pause");
    a.click(X(6), Y(1));
    a.press(Tab::ArrangeRiffLab, "Edit.Split");
    auto p = a.save(&s);
    std::vector<double> starts;
    double all = 0.0;
    for (const auto& c : p.audioClips)
        if (c.trackIndex == 1) {
            starts.push_back(static_cast<double>(c.timelineStartSamples) / 48000.0);
            all += static_cast<double>(c.lengthSamples) / 48000.0;
        }
    std::sort(starts.begin(), starts.end());
    const double cut = starts.size() == 2 ? starts[1] : 0.0;
    check(starts.size() == 2 && cut > 1.5 && cut < 6.0 && std::fabs(all - 8.0) < 0.001 && has(p, 0, {{0, 8}}) && has(p, 2, {{0, 8}}),
          fmt("SPLIT button: cuts the picked clip at the playhead, {:.3f} s", cut), s);
    picture("split_button");
    a.press(Tab::ArrangeRiffLab, "Edit.Delete");
    p = a.save(&s);
    check(has(p, 1, {{0, cut}}) && has(p, 0, {{0, 8}}), "DELETE button: removes the picked piece", s);
    // Each page: UNDO twice there, look, REDO twice there, look.
    const int tabX[5] = {583, 783, 980, 1182, 1450};
    for (int i = 0; i < 5; ++i) {
        const auto tab = static_cast<Tab>(i);
        if (i > 0) a.click(tabX[i], 214, 500);
        if (i > 0) picture("page_" + std::to_string(i + 1));
        a.press(tab, "Edit.Undo");
        a.press(tab, "Edit.Undo");
        if (i > 0) a.click(583, 212, 500);
        p = a.save(&s);
        const bool back = has(p, 1, {{0, 8}});
        if (i > 0) a.click(tabX[i], 214, 500);
        a.press(tab, "Edit.Redo");
        a.press(tab, "Edit.Redo");
        if (i > 0) a.click(583, 212, 500);
        p = a.save(&s);
        check(back && has(p, 1, {{0, cut}}), fmt("UNDO and REDO buttons on page {}: two steps back and two forward", i + 1), s);
    }
}

// The eight knobs of the instrument panel: each is dragged, has to look
// different after it, and has to be in the saved song. Then the two that set
// how long notes ring are heard in the bounce.
void knobClicks(App& a) {
    using hem::ui::ParamId;
    using hem::ui::Tab;
    std::string s;
    const auto value = [](const HemProject& p, ParamId id) {
        for (const auto& [k, v] : p.params)
            if (k == static_cast<std::int32_t>(id)) return static_cast<double>(v);
        return -1.0;
    };
    const auto length = [](const hem::project::WavBuffer& w) { return static_cast<double>(w.numFrames()) / 48000.0; };
    a.click(1182, 214, 500);
    a.press(Tab::BeatPianoRoll, "Beat.GenCountryTrap");
    a.click(583, 212, 500);
    const double asBuilt = length(a.bounce(g_out / "beat_factory.wav"));
    const auto first = a.save(&s);
    const struct { const char* name; ParamId id; double by; } knobs[] = {
        {"Phys.StringTension", ParamId::Phys_StringTension, 40},   {"Phys.StringRing", ParamId::Phys_StringRing, -400},
        {"Phys.PickPosition", ParamId::Phys_PickPosition, 40},     {"Phys.BodyResonance", ParamId::Phys_BodyResonance, 40},
        {"Phys.SubWeight", ParamId::Phys_SubWeight, -40},          {"Phys.SubLength", ParamId::Phys_SubLength, -400},
        {"Phys.HarmonicDrive", ParamId::Phys_HarmonicDrive, 40},   {"Phys.PitchEnvelope", ParamId::Phys_PitchEnvelope, 40}};
    a.click(980, 214, 500);
    a.point(960, 1040);
    wait(300);
    picture("instrument_page");
    std::vector<bool> turned;
    for (const auto& k : knobs) {
        const auto r = App::place(Tab::InstrumentForge, k.name);
        const double cx = r.x + r.w * 0.5, cy = r.y + r.h * 0.5;
        const Shot was = a.see(r);
        a.drag(cx, cy, cx, std::clamp(cy - k.by, 5.0, 1075.0));
        a.point(960, 1040);
        wait(200);
        a.caughtUp();
        turned.push_back(a.see(r).rgba != was.rgba);
    }
    picture("knobs_turned");
    a.click(583, 212, 500);
    const auto p = a.save(&s);
    for (std::size_t i = 0; i < std::size(knobs); ++i) {
        const double from = value(first, knobs[i].id), to = value(p, knobs[i].id);
        check(turned[i] && from >= 0.0 && (knobs[i].by > 0 ? to > from + 0.05 : to < from - 0.05) && to >= 0.0,
              fmt("KNOB {}: turns on the screen and in the song, {:.2f} to {:.2f}", knobs[i].name, from, to));
    }
    const double shortened = length(a.bounce(g_out / "beat_short.wav"));
    check(asBuilt > shortened + 2.0 && shortened > 3.9,
          fmt("KNOBS STRING RING and 808 LENGTH: the bounced beat rings out {:.2f} s at the factory setting, {:.2f} s with both turned down",
              asBuilt - 4.0, shortened - 4.0));
}

// How often a small part of the app's picture (the running time readout)
// changes in `span` seconds, and the longest it stood still.
std::string motion(const App& a, double span) {
    int    changes = 0;
    double longest = 0.0, last = seconds();
    const double t0 = last;
    Shot was = grab(a.sx(1015), a.sy(100), a.sx(1120) - a.sx(1015), a.sy(130) - a.sy(100));
    while (seconds() - t0 < span) {
        Shot now = grab(a.sx(1015), a.sy(100), was.w, was.h);
        if (now.rgba != was.rgba) {
            ++changes;
            longest = std::max(longest, seconds() - last);
            last    = seconds();
            was     = std::move(now);
        }
        wait(4);
    }
    longest = std::max(longest, seconds() - last);
    return fmt("{:.1f} picture updates a second, longest standstill {:.0f} ms", changes / span, longest * 1000.0) +
           (longest < 1.0 ? "" : " STOOD STILL");
}

void trackClicks(App& a, bool plugins) {
    std::string s;
    if (!threeTracks(a)) return;
    a.click(kNameX, Y(1));
    if (plugins) {
        a.click(390, 331);
        wait(20000);                                  // the first scan opens every plugin once
        a.click(240, 408, 2500);                      // the first plugin in the list
    }
    a.drag(1500, 886, 1585, 886);                     // SEND A of track 2
    const auto before = a.save(&s);
    const float send  = knob(before, 1, hem::ui::MixerField::AuxA);
    check(send > 0.3f && before.vst3Slots.size() == (plugins ? 1u : 0u), "TRACKS: track 2 has a knob turned" +
              std::string(plugins ? " and a real HEM plugin" : ""), s);
    a.click(kNameX, Y(1), 40);
    a.click(kNameX, Y(1), 500);
    a.caughtUp();                                     // the box is there to type in
    picture("rename_box");
    type("Lap steel");
    key(VK_RETURN);
    auto p = a.save(&s);
    check(named(p, 1, "Lap steel"), "TRACKS: double-click on the name, type, Enter", s);
    a.undo();
    p = a.save(&s);
    check(named(p, 1, "Slide lick"), "UNDO: the old name", s);
    a.redo();
    a.click(kNameX, Y(1));
    key(VK_DELETE);
    wait(600);
    p = a.save(&s);
    check(p.tracks.size() == 2 && named(p, 1, "Sub") && p.vst3Slots.empty() && knob(p, 1, hem::ui::MixerField::AuxA) == 0.0f,
          "TRACKS: Delete takes the track away, with its plugin and knob", s);
    picture("track_deleted");
    a.undo();
    p = a.save(&s);
    const bool plug = !plugins || (p.vst3Slots.size() == 1 && before.vst3Slots.size() == 1 && p.vst3Slots[0].channel == 1 &&
                                   p.vst3Slots[0].modulePath == before.vst3Slots[0].modulePath &&
                                   p.vst3Slots[0].state == before.vst3Slots[0].state);
    check(p.tracks.size() == 3 && named(p, 1, "Lap steel") && has(p, 1, {{0, 8}}) && plug &&
              knob(p, 1, hem::ui::MixerField::AuxA) == send,
          "UNDO: the track is back with its clip, its knob" + std::string(plugins ? " and its plugin's settings, byte for byte" : ""), s);
    picture("track_back");

    if (!plugins) { line("[INFO] no HEM plugins here: plugin windows not measured"); return; }
    for (int i = 1; i < 4; ++i) a.click(240, 408 + 26 * (i + 2), 1500);
    a.click(545, 115);                                // PLAY
    wait(800);
    const std::string still = motion(a, 3.0);
    check(still.find("STOOD") == std::string::npos, "PLUGIN WINDOWS: none open: " + still);
    for (int i = 0; i < 4; ++i) {
        const auto was = a.windows();
        const double t0 = seconds();
        a.front();
        a.click(1596, 358 + 39.5 * i, 50);
        HWND w = nullptr;
        while (seconds() - t0 < 15.0 && w == nullptr) {
            wait(50);
            for (HWND hw : a.windows())
                if (std::find(was.begin(), was.end(), hw) == was.end()) w = hw;
        }
        const double opened = seconds() - t0;
        if (w == nullptr) { check(false, fmt("PLUGIN WINDOWS: window {:.0f} did not open within 15 s", i + 1.0)); break; }
        SetWindowPos(w, HWND_TOP, 40 + 60 * i, 330 + 40 * i, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        wait(1000);
        const std::string m = motion(a, 3.0);
        check(m.find("STOOD") == std::string::npos, fmt("PLUGIN WINDOWS: {:.0f} open (after {:.1f} s): ", i + 1.0, opened) + m);
    }
    picture("plugin_windows");
}

} // namespace

int main(int argc, char** argv) {
    fs::path exe, out = "real-clicks-out";
    std::string only;
    bool        slow = false;                         // every part on a slow PC
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::string(argv[i]) == "--app") exe = fs::absolute(argv[i + 1]);
        if (std::string(argv[i]) == "--out") out = argv[i + 1];
        if (std::string(argv[i]) == "--only") only = argv[i + 1];
        if (std::string(argv[i]) == "--slow") slow = std::string(argv[i + 1]) == "yes";
        if (std::string(argv[i]) == "--drag-by") g_helperDrags = std::string(argv[i + 1]) == "helper";
    }
    std::error_code ec;
    fs::create_directories(out, ec);
    g_out = fs::absolute(out);
    g_report.open(g_out / "report.txt");
    if (exe.empty() || !fs::exists(exe)) { line("usage: real_clicks --app RiffForge.exe --out DIR"); return 2; }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (GetSystemMetrics(SM_CXSCREEN) < 1920) {       // GitHub's machine starts with a small screen
        DEVMODEW m{};
        m.dmSize = sizeof m;
        m.dmPelsWidth = 1920; m.dmPelsHeight = 1080;
        m.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
        ChangeDisplaySettingsW(&m, 0);
        wait(1500);
    }
    line(fmt("screen {} x {}", GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)));

    // Short plucked recordings to drag in.
    const struct { const char* name; double hz, sec; } takes[] = {{"Banjo take", 220, 8}, {"Slide lick", 330, 8}, {"Sub", 55, 8}, {"Hat", 6000, 2}};
    for (const auto& t : takes) {
        hem::project::WavBuffer w;
        w.sampleRate = 48000; w.numChannels = 1;
        w.channels.assign(1, std::vector<float>(static_cast<std::size_t>(t.sec * 48000)));
        for (std::size_t i = 0; i < w.channels[0].size(); ++i)
            w.channels[0][i] = static_cast<float>(0.18 * std::exp(-5.0 * static_cast<double>(i % 24000) / 48000.0) *
                                                  std::sin(2.0 * 3.14159265358979 * t.hz * static_cast<double>(i) / 48000.0));
        fs::create_directories(g_out / "recordings", ec);
        g_files.push_back(g_out / "recordings" / (std::string(t.name) + ".wav"));
        hem::project::writeWav(g_files.back().string(), w, hem::project::WavFormat::Float32);
    }
    const int width = std::min(1920, GetSystemMetrics(SM_CXSCREEN) - 240);
    g_filesX = width + 12;
    std::thread files;
    if (!g_helperDrags) {
        files = std::thread(filesWindow);
        while (g_filesWindow == nullptr) wait(50);
    }

    wchar_t common[MAX_PATH] = {};
    SHGetFolderPathW(nullptr, CSIDL_PROGRAM_FILES_COMMON, nullptr, 0, common);
    const bool plugins = fs::exists(fs::path(common) / "VST3" / "HEM Dark Matter.vst3", ec);

    const std::pair<const char*, std::function<void(App&)>> parts[] = {
        {"clips", clipClicks}, {"drop_and_snap", snapClicks}, {"buttons", buttonClicks}, {"knobs", knobClicks},
        {"tracks", [&](App& a) { trackClicks(a, plugins); }},
        {"roll_and_list", [&](App& a) { rollClicks(a, plugins); }},
        {"tap", tapClicks},
        {"tap_slow_pc", [](App& a) { a.slowDown(); tapClicks(a); }},
        {"clips_slow_pc", [](App& a) { a.slowDown(); clipClicks(a); }},
        {"knobs_slow_pc", [](App& a) { a.slowDown(); knobClicks(a); }}};
    for (const auto& [name, run] : parts) {
        if (!only.empty() && only != name) continue;
        line(std::string("---- ") + name);
        App a;
        if (a.start(exe, g_out / "home" / name)) {
            if (slow) a.slowDown();
            run(a);
        }
        else check(false, "the app opens a window", exe.string());
        a.stop();
    }
    if (!g_helperDrags) {
        PostMessageW(g_filesWindow, WM_CLOSE, 0, 0);
        files.join();
    }
    line("Results: " + std::to_string(g_passed) + " passed, " + std::to_string(g_failed) + " failed");
    return g_failed == 0 ? 0 : 1;
}
