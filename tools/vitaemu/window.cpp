#include "window.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>

#include "motion_keys.h"
#include "mouse_fingers.h"

using Clock = std::chrono::steady_clock;

namespace {
namespace button = vitaemu::button;
constexpr struct {
    int key;
    std::uint32_t button;
} kKeys[] = {
    {VK_UP, button::up},      {VK_RIGHT, button::right}, {VK_DOWN, button::down},     {VK_LEFT, button::left},
    {'X', button::cross},     {'C', button::circle},     {'V', button::triangle},     {'Z', button::square},
    {'Q', button::l},         {'E', button::r},          {VK_RETURN, button::start},  {VK_BACK, button::select},
    {'H', button::ps},        {'P', button::power},      {VK_OEM_PLUS, button::volume_up}, {VK_OEM_MINUS, button::volume_down},
};
constexpr struct {
    int key;
    unsigned axis;
    std::uint8_t value;
} kSticks[] = {{'A', 0, 0}, {'D', 0, 255}, {'W', 1, 0}, {'S', 1, 255}, {'J', 2, 0}, {'L', 2, 255}, {'I', 3, 0}, {'K', 3, 255}};
}  // namespace

struct Window::State {
    std::thread thread;
    HWND window = nullptr;
    std::atomic<bool> closed = false;
    std::mutex lock;  // for what is below
    vitaemu::Controls controls;
    unsigned width = 960, height = 544;
    std::vector<std::uint32_t> pixels;
    Clock::time_point shown{};
    std::vector<std::uint32_t> turned;    // of put(), which one thread is in at a time
    std::optional<vitaemu::Glance> next;  // for `artist`
    bool drawing = false, ending = false;
    std::condition_variable changed;      // of these three
    std::thread artist;                   // there once it had something to draw
    std::optional<POINT> dragged;  // the right button's last place, in points of the picture
    MouseFingers mouse;            // the left button's
    unsigned mouse_x = 0, mouse_y = 0;
    int wheeled = 0;               // of the wheel, what has not made a step yet

    void draw_all() {
        vitaemu::Picture picture;
        std::unique_lock hold(lock);
        for (;;) {
            changed.wait(hold, [&] { return next || ending; });
            if (ending)
                return;
            {
                const vitaemu::Glance it = std::move(*next);
                next.reset();
                drawing = true;
                hold.unlock();
                it.draw(picture);
            }  // and the machine's memory is let go
            put(picture);
            hold.lock();
            drawing = false;
            changed.notify_all();
        }
    }
    void put(const vitaemu::Picture& picture) {
        turned.resize(picture.pixels.size());
        const std::uint32_t* from = picture.pixels.data();
        std::uint32_t* to = turned.data();
        for (std::size_t i = 0, n = turned.size(); i < n; i++)  // red is the low byte; Windows wants blue there
            to[i] = (from[i] & 0xFF00) | (from[i] & 0xFF) << 16 | (from[i] >> 16 & 0xFF);
        {
            const std::lock_guard hold(lock);
            width = picture.width;
            height = picture.height;
            pixels.swap(turned);
        }
        if (!closed)
            InvalidateRect(window, nullptr, FALSE);
    }

    void key(int code, bool down, bool again) {
        const std::lock_guard hold(lock);
        if (code == 'U' && down && !again)
            controls.usb_cable = !controls.usb_cable;
        if (code == 'N' && down && !again)
            controls.network_adapter = !controls.network_adapter;
        if (code == VK_CONTROL)  // a second finger comes or goes where the first one is
            mouse.move(controls, mouse_x, mouse_y, down);
        if (code == 'R' && down)
            motion_keys::flat(controls.motion);
        if (code == 'T' && down && !again)
            motion_keys::upright(controls.motion);
        if (code == 'G')
            controls.motion.shake = down;
        for (const auto& k : kKeys)
            if (k.key == code)
                controls.buttons = down ? controls.buttons | k.button : controls.buttons & ~k.button;
        for (const auto& s : kSticks)
            if (s.key == code)
                controls.sticks[s.axis] = down ? s.value : std::uint8_t{0x80};
    }
    // The picture's place in the window: as large as it fits, in its own proportions.
    RECT place(const RECT& area) const {
        const double scale = std::min(double(area.right) / width, double(area.bottom) / height);
        const int pw = static_cast<int>(width * scale), ph = static_cast<int>(height * scale), x = (area.right - pw) / 2, y = (area.bottom - ph) / 2;
        return {x, y, x + pw, y + ph};
    }
    // The left button is down; with `two` there is a second finger, opposite.
    void finger(HWND of, int x, int y, bool two) {
        RECT area;
        GetClientRect(of, &area);
        const std::lock_guard hold(lock);
        const RECT at = place(area);
        if (at.right <= at.left || at.bottom <= at.top)
            return;
        const auto part = [](int v, int from, int to, int points) {
            return static_cast<unsigned>(std::clamp((v - from) * points / (to - from), 0, points - 1));
        };
        mouse_x = part(x, at.left, at.right, 1920), mouse_y = part(y, at.top, at.bottom, 1088);
        mouse.move(controls, mouse_x, mouse_y, two);
    }
    // The right button pressed (`begins`) or moved with it held.
    void tilt(HWND of, int x, int y, bool begins) {
        RECT area;
        GetClientRect(of, &area);
        const std::lock_guard hold(lock);
        const RECT at = place(area);
        if (at.right <= at.left || at.bottom <= at.top || (!begins && !dragged))
            return;
        const POINT to{(x - at.left) * 960 / (at.right - at.left), (y - at.top) * 544 / (at.bottom - at.top)};
        if (!begins)
            motion_keys::drag(controls.motion, dragged->x, dragged->y, to.x, to.y);
        dragged = to;
    }
    void wheel(int delta) {
        const std::lock_guard hold(lock);
        wheeled += delta;
        motion_keys::turn(controls.motion, wheeled / WHEEL_DELTA);
        wheeled %= WHEEL_DELTA;
    }
    void retitle(HWND of) {
        std::string text;
        {
            const std::lock_guard hold(lock);
            text = motion_keys::title(controls.motion);
        }
        SetWindowTextA(of, text.c_str());
    }
    void let_go(bool everything) {
        const std::lock_guard hold(lock);
        if (everything) {
            const bool cable = controls.usb_cable, adapter = controls.network_adapter;  // they stay in
            auto motion = controls.motion;          // and it stays as it is held
            motion.shake = false;
            controls = {};
            controls.usb_cable = cable;
            controls.network_adapter = adapter;
            controls.motion = motion;
            dragged.reset();
        }
        mouse.lift(controls);
    }

    void paint(HDC to, const RECT& area) {
        const std::lock_guard hold(lock);
        const RECT at = place(area);
        const int w = area.right, h = area.bottom, x = at.left, y = at.top, pw = at.right - at.left, ph = at.bottom - at.top;
        const HBRUSH black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        for (const RECT& edge : {RECT{0, 0, w, y}, RECT{0, y + ph, w, h}, RECT{0, y, x, y + ph}, RECT{x + pw, y, w, y + ph}})
            FillRect(to, &edge, black);
        if (pixels.empty()) {
            const RECT all{x, y, x + pw, y + ph};
            FillRect(to, &all, black);
            return;
        }
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof info.bmiHeader;
        info.bmiHeader.biWidth = static_cast<LONG>(width);
        info.bmiHeader.biHeight = -static_cast<LONG>(height);
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        SetStretchBltMode(to, HALFTONE);
        StretchDIBits(to, x, y, pw, ph, 0, 0, static_cast<int>(width), static_cast<int>(height), pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
    }

    static LRESULT CALLBACK handle(HWND window, UINT message, WPARAM w, LPARAM l) {
        auto* self = reinterpret_cast<State*>(GetWindowLongPtrA(window, GWLP_USERDATA));
        switch (message) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            const HDC to = BeginPaint(window, &ps);
            RECT area;
            GetClientRect(window, &area);
            if (self)
                self->paint(to, area);
            EndPaint(window, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_KEYDOWN:
        case WM_KEYUP:
            if (self) {
                self->key(static_cast<int>(w), message == WM_KEYDOWN, l & 1 << 30);
                self->retitle(window);
            }
            return 0;
        case WM_RBUTTONDOWN:
            SetCapture(window);
            if (self)
                self->tilt(window, static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l)), true);
            return 0;
        case WM_RBUTTONUP:
            if (!(w & MK_LBUTTON))
                ReleaseCapture();
            if (self)
                self->dragged.reset();
            return 0;
        case WM_MOUSEWHEEL:
            if (self) {
                self->wheel(GET_WHEEL_DELTA_WPARAM(w));
                self->retitle(window);
            }
            return 0;
        case WM_LBUTTONDOWN:
            SetCapture(window);
            if (self) {
                const std::lock_guard hold(self->lock);
                self->mouse.press((w & MK_SHIFT) != 0);  // with Shift on the back
            }
            [[fallthrough]];
        case WM_MOUSEMOVE:
            if (self && (w & MK_LBUTTON))
                self->finger(window, static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l)), (w & MK_CONTROL) != 0);
            if (self && (w & MK_RBUTTON)) {
                self->tilt(window, static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l)), false);
                self->retitle(window);
            }
            return 0;
        case WM_LBUTTONUP:
            if (!(w & MK_RBUTTON))
                ReleaseCapture();
            [[fallthrough]];
        case WM_KILLFOCUS:  // what is held then would stay held
            if (self)
                self->let_go(message == WM_KILLFOCUS);
            return 0;
        case WM_CLOSE:
            if (self)
                self->closed = true;
            DestroyWindow(window);
            return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
        default: return DefWindowProcA(window, message, w, l);
        }
    }
};

Window::Window() : state_(std::make_unique<State>()) {
    std::promise<bool> opened;
    std::future<bool> result = opened.get_future();
    state_->thread = std::thread([s = state_.get(), opened = std::move(opened)]() mutable {
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        WNDCLASSA kind{};
        kind.lpfnWndProc = State::handle;
        kind.hInstance = GetModuleHandleA(nullptr);
        kind.hCursor = LoadCursorA(nullptr, MAKEINTRESOURCEA(32512));
        kind.lpszClassName = "VitaEMU";
        RegisterClassA(&kind);
        RECT area{0, 0, 960, 544};
        AdjustWindowRect(&area, WS_OVERLAPPEDWINDOW, FALSE);
        s->window = CreateWindowExA(0, "VitaEMU", "VitaEMU", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, area.right - area.left,
                                    area.bottom - area.top, nullptr, nullptr, kind.hInstance, nullptr);
        if (s->window) {
            SetWindowLongPtrA(s->window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(s));
            ShowWindow(s->window, SW_SHOWNORMAL);
        }
        opened.set_value(s->window != nullptr);
        MSG message;
        while (s->window && GetMessageA(&message, nullptr, 0, 0) > 0)
            DispatchMessageA(&message);
    });
    if (!result.get()) {
        state_->thread.join();
        throw std::runtime_error("no window could be opened");
    }
    timeBeginPeriod(1);  // a machine held to the PC's clock waits for a few milliseconds at a time
}

Window::~Window() {
    timeEndPeriod(1);
    if (state_->artist.joinable()) {
        {
            const std::lock_guard hold(state_->lock);
            state_->ending = true;
        }
        state_->changed.notify_all();
        state_->artist.join();
    }
    if (!state_->closed)
        PostMessageA(state_->window, WM_CLOSE, 0, 0);
    state_->thread.join();
}

void Window::show(const vitaemu::Picture& picture) {
    {
        std::unique_lock hold(state_->lock);  // an earlier one does not come after it
        state_->changed.wait(hold, [&] { return !state_->next && !state_->drawing; });
        state_->shown = Clock::now();
    }
    state_->put(picture);
}

void Window::show_later(vitaemu::Glance picture) {
    {
        const std::lock_guard hold(state_->lock);
        state_->next = std::move(picture);
        state_->shown = Clock::now();
        if (!state_->artist.joinable())
            state_->artist = std::thread([s = state_.get()] { s->draw_all(); });
    }
    state_->changed.notify_all();
}

vitaemu::Controls Window::controls() const {
    const std::lock_guard hold(state_->lock);
    return state_->controls;
}
bool Window::wants_more() const {
    const std::lock_guard hold(state_->lock);
    return !state_->closed && !state_->next && !state_->drawing && Clock::now() - state_->shown >= std::chrono::milliseconds(8);
}
bool Window::closed() const { return state_->closed; }

#else

struct Window::State {};
Window::Window() { throw std::runtime_error("there is no window on this system yet; use --picture"); }
Window::~Window() = default;
void Window::show(const vitaemu::Picture&) {}
void Window::show_later(vitaemu::Glance) {}
vitaemu::Controls Window::controls() const { return {}; }
bool Window::wants_more() const { return false; }
bool Window::closed() const { return false; }

#endif
