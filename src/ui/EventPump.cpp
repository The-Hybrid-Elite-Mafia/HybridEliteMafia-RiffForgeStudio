#include "ui/EventPump.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

#ifdef _WIN32
#  include <windows.h>
#endif

namespace hem::ui {

#ifdef _WIN32

PumpResult pumpMessages(double budgetMs) {
    using Clock = std::chrono::steady_clock;
    const auto end = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                        std::chrono::duration<double, std::milli>(std::max(0.0, budgetMs)));
    PumpResult r;
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        if (m.message == WM_QUIT) { r.quit = true; continue; }
        TranslateMessage(&m);
        DispatchMessageW(&m);
        ++r.handled;
        if (Clock::now() >= end) break;   // the rest waits until RiffForge has drawn
    }
    return r;
}

// A timer without a window: Windows runs it from any message loop of this
// thread, its own loops for menus and window dragging included.
struct ModalTicker::Impl {
    using Clock = std::chrono::steady_clock;
    std::function<void()>     draw;
    std::chrono::milliseconds quiet{0};
    Clock::time_point         last = Clock::now();
    UINT_PTR                  id   = 0;

    void look() {
        if (Clock::now() - last < quiet) return;
        draw();
        last = Clock::now();
    }

    static thread_local Impl* current;
    static void CALLBACK fired(HWND, UINT, UINT_PTR id, DWORD) {
        if (current != nullptr && current->id == id) current->look();
    }
};
thread_local ModalTicker::Impl* ModalTicker::Impl::current = nullptr;

ModalTicker::ModalTicker(std::function<void()> draw, int everyMs, int quietMs) : impl_(std::make_unique<Impl>()) {
    impl_->draw    = std::move(draw);
    impl_->quiet   = std::chrono::milliseconds(quietMs);
    Impl::current  = impl_.get();
    impl_->id      = SetTimer(nullptr, 0, static_cast<UINT>(std::max(1, everyMs)), &Impl::fired);
}

void ModalTicker::drawn() { impl_->last = Impl::Clock::now(); }

ModalTicker::~ModalTicker() {
    if (impl_->id != 0) KillTimer(nullptr, impl_->id);
    if (Impl::current == impl_.get()) Impl::current = nullptr;
}

#else

PumpResult pumpMessages(double) { return {}; }

struct ModalTicker::Impl {};
ModalTicker::ModalTicker(std::function<void()>, int, int) {}
void ModalTicker::drawn() {}
ModalTicker::~ModalTicker() = default;

#endif

} // namespace hem::ui
