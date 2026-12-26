// A window with the panel's picture in it, on a thread of its own.
#pragma once

#include <memory>

#include "hw/board/controls.h"
#include "hw/display/iftu.h"
#include "hw/display/picture.h"

class Window {
public:
    Window();   // throws std::runtime_error if there cannot be one
    ~Window();  // closes it
    void show(const vitaemu::Picture& picture);
    void show_later(vitaemu::Glance picture);  // drawn on a thread of the window's
    vitaemu::Controls controls() const;  // what the keys and the mouse hold now
    bool wants_more() const;  // open, and the last picture has been up for half of 1/60 of a second
    bool closed() const;      // by the user

private:
    struct State;
    std::unique_ptr<State> state_;
};
