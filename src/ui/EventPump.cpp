#include "ui/EventPump.hpp"

#include <utility>

#ifdef _WIN32
#  include <windows.h>
#endif

namespace hem::ui {

#ifdef _WIN32

PumpResult pumpMessages(double) {
    PumpResult r;
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        if (m.message == WM_QUIT) { r.quit = true; continue; }
        TranslateMessage(&m);
        DispatchMessageW(&m);
        ++r.handled;
    }
    return r;
}

struct ModalTicker::Impl {};
ModalTicker::ModalTicker(std::function<void()>, int) {}

#else

PumpResult pumpMessages(double) { return {}; }

struct ModalTicker::Impl {};
ModalTicker::ModalTicker(std::function<void()>, int) {}

#endif

ModalTicker::~ModalTicker() = default;

} // namespace hem::ui
