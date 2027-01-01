// A window with the panel's picture in it, on a thread of its own.
#pragma once

#include <functional>
#include <memory>

#include "core/scheduler.h"
#include "hw/board/controls.h"
#include "hw/display/picture.h"

class Window {
public:
    // With a monitor on HDMI, M goes over to its picture and back; `monitor_first` begins with it.
    // With a Bluetooth keyboard, Control and K (Cmd and K on a Mac) gives it the PC's keys, and back.
    // Throws std::runtime_error if there cannot be a window.
    explicit Window(bool has_monitor = false, bool monitor_first = false, bool has_keyboard = false);
    ~Window();  // closes it
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;
    Window(Window&&) = delete;
    Window& operator=(Window&&) = delete;
    void show(const vitaemu::Picture& picture);
    void show_later(std::function<void(vitaemu::Picture&)> draw);  // on a thread of the window's
    void tell_time(vitaemu::Picoseconds machine);                  // on its clock now: the title says how fast it runs
    vitaemu::Controls controls() const;                            // what the keys and the mouse hold now
    bool wants_more() const;      // open, and the last picture has been up for half of 1/60 of a second
    bool monitor() const;         // its picture is wanted, not the panel's
    bool threads_turned() const;  // Y has been pressed an odd number of times: run --two-threads
    bool closed() const;          // by the user

private:
    struct State;
    std::unique_ptr<State> state_;
};

// Runs the program and gives its status. A Mac's windows need the first thread, which this is called on: with
// `wanted` the program then runs on another one.
int beside_the_window(bool wanted, const std::function<int()>& program);
