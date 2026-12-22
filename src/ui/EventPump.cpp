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
    std::function<void()> tick;
    UINT_PTR              id = 0;

    static thread_local Impl* current;
    static void CALLBACK fired(HWND, UINT, UINT_PTR id, DWORD) {
        if (current != nullptr && current->id == id) current->tick();
    }
};
thread_local ModalTicker::Impl* ModalTicker::Impl::current = nullptr;

ModalTicker::ModalTicker(std::function<void()> tick, int everyMs) : impl_(std::make_unique<Impl>()) {
    impl_->tick    = std::move(tick);
    Impl::current  = impl_.get();
    impl_->id      = SetTimer(nullptr, 0, static_cast<UINT>(std::max(1, everyMs)), &Impl::fired);
}

ModalTicker::~ModalTicker() {
    if (impl_->id != 0) KillTimer(nullptr, impl_->id);
    if (Impl::current == impl_.get()) Impl::current = nullptr;
}

#else

PumpResult pumpMessages(double) { return {}; }

struct ModalTicker::Impl {};
ModalTicker::ModalTicker(std::function<void()>, int) {}
ModalTicker::~ModalTicker() = default;

#endif

} // namespace hem::ui
