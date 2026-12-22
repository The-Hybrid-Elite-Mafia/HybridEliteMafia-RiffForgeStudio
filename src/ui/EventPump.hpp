#pragma once

// Window messages, shared fairly between RiffForge and the plugin windows.
//
// Every plugin window lives on RiffForge's window thread (VST3 asks for
// that) and redraws itself from a Windows timer. Windows hands out timer
// messages for as long as one is due, so "handle messages until none are
// left" never ends once the plugin windows take longer to draw than their
// timers wait: RiffForge's own picture and buttons then stand still.
//
// Windows only; elsewhere these do nothing.

#include <functional>
#include <memory>

namespace hem::ui {

struct PumpResult {
    int  handled = 0;       // messages handled
    bool quit    = false;   // Windows asked the program to close
};

// Handle this thread's waiting window messages for at most about `budgetMs`
// (one message is never cut short), then return so the caller can draw its
// own picture. Windows hands out mouse and key messages before redraws and
// timers, so a click never waits behind a plugin window. Main thread.
PumpResult pumpMessages(double budgetMs);

// While a window is dragged by its title bar, or a plugin has a menu or a
// message box open, Windows runs a message loop of its own and pumpMessages()
// does not return. The ticker calls `tick` about every `everyMs` all the
// same. `tick` runs on the thread that made the ticker, and also between
// ordinary messages: it must be able to tell that it is not needed.
class ModalTicker {
public:
    ModalTicker(std::function<void()> tick, int everyMs);
    ~ModalTicker();
    ModalTicker(const ModalTicker&)            = delete;
    ModalTicker& operator=(const ModalTicker&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace hem::ui
