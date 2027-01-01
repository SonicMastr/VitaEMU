#include "window.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>

#include <timeapi.h>

#include <shlobj.h>

#include "button_bar.h"
#include "gamepads.h"
#include "motion_keys.h"
#include "mouse_fingers.h"
#include "pc_keys.h"
#include "run_rates.h"
#include "screenshot.h"
#include "typed_keys.h"

using Clock = std::chrono::steady_clock;

namespace {
namespace button = vitaemu::button;
constexpr struct {
    int key;
    std::uint32_t button;
} kKeys[] = {
    {VK_UP, button::up},
    {VK_RIGHT, button::right},
    {VK_DOWN, button::down},
    {VK_LEFT, button::left},
    {'X', button::cross},
    {'C', button::circle},
    {'V', button::triangle},
    {'Z', button::square},
    {'Q', button::l},
    {'E', button::r},
    {'1', button::l2},
    {'2', button::l3},
    {'3', button::r3},
    {'4', button::r2},
    {VK_RETURN, button::start},
    {VK_BACK, button::select},
    {'H', button::ps},
    {'P', button::power},
    {VK_OEM_PLUS, button::volume_up},
    {VK_OEM_MINUS, button::volume_down},
};
constexpr struct {
    int key;
    unsigned axis;
    std::uint8_t value;
} kSticks[] = {{'A', 0, 0}, {'D', 0, 255}, {'W', 1, 0}, {'S', 1, 255},
               {'J', 2, 0}, {'L', 2, 255}, {'I', 3, 0}, {'K', 3, 255}};

constexpr UINT kNewRates = WM_APP;  // a message of our own: the title is another

// Windows' own library for controllers of the Xbox kind, if it is there.
class XInput {
public:
    XInput() {
        for (const char* name : {"xinput1_4.dll", "xinput9_1_0.dll"}) {
            if (const HMODULE library = LoadLibraryExA(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                // Number 100 tells of the middle button too; only the newer library has it.
                FARPROC get = GetProcAddress(library, reinterpret_cast<const char*>(100));
                if (!get)
                    get = GetProcAddress(library, "XInputGetState");
                get_ = reinterpret_cast<Get*>(get);
                return;
            }
        }
    }
    // The first one there is. Places where none is take long to ask, so that is done every two seconds.
    std::optional<gamepads::Pad> look() {
        if (!get_)
            return std::nullopt;
        if (place_ < kPlaces) {
            if (const auto pad = ask(place_))
                return pad;
            place_ = kPlaces;
        }
        if (Clock::now() < next_)
            return std::nullopt;
        next_ = Clock::now() + std::chrono::seconds(2);
        for (unsigned n = 0; n < kPlaces; n++) {
            if (const auto pad = ask(n)) {
                place_ = n;
                return pad;
            }
        }
        return std::nullopt;
    }

private:
    static constexpr unsigned kPlaces = 4;
    struct Held {
        DWORD count;
        WORD buttons;
        BYTE left_trigger, right_trigger;
        std::array<std::int16_t, 4> sticks;
        DWORD more;
    };
    using Get = DWORD WINAPI(DWORD place, Held* held);
    std::optional<gamepads::Pad> ask(unsigned place) const {
        Held held{};
        if (get_(place, &held) != ERROR_SUCCESS)
            return std::nullopt;
        return gamepads::xbox(held.buttons, held.left_trigger, held.right_trigger, held.sticks);
    }
    Get* get_ = nullptr;
    unsigned place_ = kPlaces;
    Clock::time_point next_;
};
}  // namespace

struct Window::State {
    std::thread thread;
    HWND window = nullptr;
    std::atomic<bool> closed = false;
    bool has_monitor = false;
    bool has_keyboard = false;
    std::atomic<bool> monitor = false;  // its picture is shown
    std::atomic<bool> threads_turned = false;
    std::mutex lock;  // for what is below
    vitaemu::Controls controls;
    bool typing = false;  // the keys are the Bluetooth keyboard's
    unsigned width = 960, height = 544;
    std::vector<std::uint32_t> pixels;
    bool fresh = false;                  // `pixels` is not `painted` yet
    std::vector<std::uint32_t> painted;  // the window's thread's own
    Clock::time_point shown;
    RunRates rates;
    std::vector<std::uint32_t> turned;            // of put(), which one thread is in at a time
    std::function<void(vitaemu::Picture&)> next;  // for `artist`
    bool drawing = false, ending = false;
    std::condition_variable changed;  // of these three
    std::thread artist;               // there once it had something to draw
    std::optional<POINT> dragged;     // the right button's last place, in points of the picture
    MouseFingers mouse;               // the left button's
    unsigned mouse_x = 0, mouse_y = 0;
    int wheeled = 0;                          // of the wheel, what has not made a step yet
    std::optional<gamepads::Pad> xbox, sony;  // what the controllers hold, while the window is in front
    HANDLE sony_device = nullptr;
    XInput xinput;                               // for the window's thread, as the next one is
    std::optional<WINDOWPLACEMENT> small_place;  // where the window goes back to, while it fills the screen
    // The row of buttons, for the window's thread
    std::optional<unsigned> pressed;  // the one that the mouse went down on
    std::uint32_t held = 0;           // the console's button that it holds
    bool letting_go = false;          // as soon as it was down for long enough
    Clock::time_point pressed_at, said;
    const char* says = nullptr;  // what became of the last screenshot
    bool on_the_back = false;    // as `mouse` has it

    void draw_all() {
        vitaemu::Picture picture;
        std::unique_lock hold(lock);
        for (;;) {
            changed.wait(hold, [&] { return next || ending; });
            if (ending)
                return;
            {
                const auto draw = std::exchange(next, nullptr);
                drawing = true;
                hold.unlock();
                draw(picture);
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
            rates.add_picture();
            width = picture.width;
            height = picture.height;
            pixels.swap(turned);
            fresh = true;
        }
        if (!closed) {
            const RECT area = picture_area(window);
            InvalidateRect(window, &area, FALSE);
        }
    }

    void key(int code, bool down, bool again) {
        const std::lock_guard hold(lock);
        if (code == 'M' && down && !again && has_monitor) {
            monitor = !monitor;
            mouse.lift(controls);
        }
        if (code == 'U' && down && !again)
            controls.usb_cable = !controls.usb_cable;
        if (code == 'N' && down && !again)
            controls.network_adapter = !controls.network_adapter;
        if (code == 'Y' && down && !again)
            threads_turned = !threads_turned;
        if (code == 'O' && down && !again)
            controls.jack = controls.jack == vitaemu::Jack::empty ? vitaemu::Jack::headphones : vitaemu::Jack::empty;
        if (code == VK_CONTROL)  // a second finger comes or goes where the first one is
            mouse.move(controls, mouse_x, mouse_y, down);
        if (code == 'R' && down)
            motion_keys::flat(controls.motion);
        if (code == 'T' && down && !again)
            motion_keys::upright(controls.motion);
        if (code == 'G')
            controls.motion.shake = down;
        for (const auto& k : kKeys) {
            if (k.key == code)
                controls.buttons = down ? controls.buttons | k.button : controls.buttons & ~k.button;
        }
        for (const auto& s : kSticks) {
            if (s.key == code) {
                auto& stick = controls.sticks[s.axis];
                if (down) {
                    stick = s.value;
                } else if (stick == s.value) {
                    stick = 0x80;
                }
            }
        }
    }
    // Control and K: the keys go to the Bluetooth keyboard, and back.
    void change_keys(HWND of) {
        {
            const std::lock_guard hold(lock);
            typing = !typing;
            controls.keys = {};
            controls.buttons = 0;
            controls.sticks = vitaemu::Controls{}.sticks;
            mouse.move(controls, mouse_x, mouse_y, false);  // Control put a second finger down
        }
        retitle(of);
    }
    // Whether the key was for the Bluetooth keyboard. `about` is what Windows says of it beside its number.
    bool type(bool down, LPARAM about) {
        const auto holds = [](int key) { return GetKeyState(key) < 0; };
        const std::lock_guard hold(lock);
        if (!typing)
            return false;
        typed_keys::press(controls.keys, pc_keys::usage(about >> 16 & 0xFF, about >> 24 & 1), down);
        controls.keys.held = typed_keys::held(holds(VK_CONTROL), holds(VK_SHIFT), holds(VK_MENU));
        return true;
    }
    void look_at_xbox(HWND of) {
        const auto pad = GetForegroundWindow() == of ? xinput.look() : std::nullopt;
        const std::lock_guard hold(lock);
        xbox = pad;
    }
    // Something from a controller that is not Windows' own kind. It comes only while the window is in front.
    void look_at_sony(HRAWINPUT input) {
        UINT size = 0;
        GetRawInputData(input, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER));
        std::vector<std::uint64_t> room((size + 7) / 8);
        if (size < sizeof(RAWINPUTHEADER) ||
            GetRawInputData(input, RID_INPUT, room.data(), &size, sizeof(RAWINPUTHEADER)) != size)
            return;
        const RAWINPUT& in = *reinterpret_cast<const RAWINPUT*>(room.data());
        RID_DEVICE_INFO device{};
        device.cbSize = sizeof device;
        UINT length = sizeof device;
        if (in.header.dwType != RIM_TYPEHID ||
            GetRawInputDeviceInfoA(in.header.hDevice, RIDI_DEVICEINFO, &device, &length) == UINT(-1) ||
            device.hid.dwVendorId != gamepads::kSony)
            return;
        for (DWORD n = 0; n < in.data.hid.dwCount; n++) {
            const std::span report(in.data.hid.bRawData + std::size_t{n} * in.data.hid.dwSizeHid,
                                   in.data.hid.dwSizeHid);
            if (const auto pad = gamepads::sony(static_cast<std::uint16_t>(device.hid.dwProductId), report)) {
                const std::lock_guard hold(lock);
                sony = pad;
                sony_device = in.header.hDevice;
            }
        }
    }
    // F11 or Alt and Enter: the whole screen, and back.
    void whole_screen(HWND of) {
        const LONG_PTR style = GetWindowLongPtrA(of, GWL_STYLE);
        if (small_place) {
            SetWindowLongPtrA(of, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
            SetWindowPlacement(of, &*small_place);
            SetWindowPos(of, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            small_place.reset();
            return;
        }
        WINDOWPLACEMENT now{};
        now.length = sizeof now;
        MONITORINFO screen{};
        screen.cbSize = sizeof screen;
        if (!GetWindowPlacement(of, &now) || !GetMonitorInfoA(MonitorFromWindow(of, MONITOR_DEFAULTTONEAREST), &screen))
            return;
        small_place = now;
        const RECT& all = screen.rcMonitor;
        SetWindowLongPtrA(of, GWL_STYLE, style & ~static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW));
        SetWindowPos(of, HWND_TOP, all.left, all.top, all.right - all.left, all.bottom - all.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    // The row of buttons below the picture is there unless the picture has the whole screen. Any thread may ask.
    static int bar_height(HWND of) {
        return (GetWindowLongPtrA(of, GWL_STYLE) & WS_CAPTION) == WS_CAPTION
                   ? MulDiv(button_bar::kHeight, static_cast<int>(GetDpiForWindow(of)), 96)
                   : 0;
    }
    static RECT picture_area(HWND of) {
        RECT area{};
        GetClientRect(of, &area);
        area.bottom = std::max(area.bottom - bar_height(of), 0L);
        return area;
    }
    static void repaint_bar(HWND of) {
        RECT area{};
        GetClientRect(of, &area);
        area.top = picture_area(of).bottom;
        InvalidateRect(of, &area, FALSE);
    }
    static std::optional<unsigned> button_at(HWND of, int x, int y) {
        if (!bar_height(of))
            return std::nullopt;
        const RECT area = picture_area(of);
        return button_bar::at(x, y, area.right, area.bottom, static_cast<int>(GetDpiForWindow(of)));
    }
    void let_go_of_button() {
        const std::lock_guard hold(lock);
        controls.buttons &= ~held;
        held = 0;
        letting_go = false;
    }
    // The left button went down; true if that was below the picture.
    bool press_button(HWND of, int x, int y) {
        if (y < picture_area(of).bottom || !bar_height(of))
            return false;
        let_go_of_button();
        pressed = button_at(of, x, y);
        if (pressed && button_bar::kItems[*pressed].what == button_bar::What::Console) {
            const std::lock_guard hold(lock);
            held = button_bar::kItems[*pressed].button;
            controls.buttons |= held;
            pressed_at = Clock::now();
        }
        repaint_bar(of);
        return true;
    }
    void release_button(HWND of, int x, int y) {
        if (!pressed)
            return;
        const unsigned which = *std::exchange(pressed, std::nullopt);
        letting_go = held != 0;
        if (button_at(of, x, y) == which) {
            if (button_bar::kItems[which].what == button_bar::What::Side) {
                turn_side(of);
            } else if (button_bar::kItems[which].what == button_bar::What::Picture) {
                keep_picture(of);
            }
        }
        repaint_bar(of);
    }
    void turn_side(HWND of) {
        const std::lock_guard hold(lock);
        on_the_back = mouse.turn();
        repaint_bar(of);
    }
    void keep_picture(HWND of) {
        std::vector<std::uint32_t> now;
        unsigned across;
        unsigned down;
        {
            const std::lock_guard hold(lock);
            now = fresh ? pixels : painted;
            across = width;
            down = height;
        }
        for (std::uint32_t& v : now)  // back to red in the low byte
            v = (v & 0xFF00) | (v & 0xFF) << 16 | (v >> 16 & 0xFF);
        PWSTR pictures = nullptr;
        says = "Not saved";
        if (SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pictures) == S_OK) {
            try {
                keep_screenshot(pictures, across, down, now);
                says = "Saved";
            } catch (const std::exception&) {  // the button says so
                says = "Not saved";
            }
        }
        CoTaskMemFree(pictures);
        said = Clock::now();
        repaint_bar(of);
    }
    void look_at_bar(HWND of) {  // every few milliseconds
        const auto now = Clock::now();
        if (letting_go && now - pressed_at >= std::chrono::milliseconds(button_bar::kLeastPress))
            let_go_of_button();
        if (says && now - said >= std::chrono::milliseconds(1500)) {
            says = nullptr;
            repaint_bar(of);
        }
    }
    void paint_bar(HDC to, HWND of) const {
        const int tall = bar_height(of);
        const int dpi = static_cast<int>(GetDpiForWindow(of));
        if (!tall)
            return;
        const RECT area = picture_area(of);
        const RECT all{0, area.bottom, area.right, area.bottom + tall};
        const auto fill = [&](const RECT& where, COLORREF colour) {
            auto* const brush = CreateSolidBrush(colour);
            FillRect(to, &where, brush);
            DeleteObject(brush);
        };
        fill(all, RGB(32, 32, 32));
        auto* const font =
            CreateFontA(-MulDiv(13, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, "Segoe UI");
        auto* const before = SelectObject(to, font);
        SetBkMode(to, TRANSPARENT);
        SetTextColor(to, RGB(240, 240, 240));
        for (unsigned n = 0; n < button_bar::kItems.size(); n++) {
            const auto& item = button_bar::kItems[n];
            const button_bar::Box box = button_bar::place(n, area.right, area.bottom, dpi);
            RECT where{box.left, box.top, box.right, box.bottom};
            const bool back = item.what == button_bar::What::Side && on_the_back;
            COLORREF colour = back ? RGB(0, 103, 192) : RGB(60, 60, 60);
            if (pressed == n)
                colour = RGB(104, 104, 104);
            fill(where, colour);
            const char* text = item.text;
            if (back) {
                text = button_bar::kBack;
            } else if (item.what == button_bar::What::Picture && says) {
                text = says;
            }
            DrawTextA(to, text, -1, &where, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
        SelectObject(to, before);
        DeleteObject(font);
    }
    // The picture's place in the window: as large as it fits, in its own proportions.
    RECT place(const RECT& area) const {
        const double scale = std::min(double(area.right) / width, double(area.bottom) / height);
        const int pw = static_cast<int>(width * scale);
        const int ph = static_cast<int>(height * scale);
        const int x = (area.right - pw) / 2;
        const int y = (area.bottom - ph) / 2;
        return {x, y, x + pw, y + ph};
    }
    // The left button is down; with `two` there is a second finger, opposite.
    void finger(HWND of, int x, int y, bool two) {
        const RECT area = picture_area(of);
        const std::lock_guard hold(lock);
        const RECT at = place(area);
        if (at.right <= at.left || at.bottom <= at.top)
            return;
        const auto part = [](int v, int from, int to, int points) {
            return static_cast<unsigned>(std::clamp((v - from) * points / (to - from), 0, points - 1));
        };
        mouse_x = part(x, at.left, at.right, 1920);
        mouse_y = part(y, at.top, at.bottom, 1088);
        mouse.move(controls, mouse_x, mouse_y, two);
    }
    // The right button pressed (`begins`) or moved with it held.
    void tilt(HWND of, int x, int y, bool begins) {
        const RECT area = picture_area(of);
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
            text = motion_keys::title(controls.motion, monitor, rates.text());
            if (typing)
                text += " - keyboard (Ctrl K)";
        }
        SetWindowTextA(of, text.c_str());
    }
    void let_go(bool everything) {
        const std::lock_guard hold(lock);
        if (everything) {
            const bool cable = controls.usb_cable;
            const bool adapter = controls.network_adapter;  // they stay in
            const vitaemu::Jack jack = controls.jack;
            auto motion = controls.motion;  // and it stays as it is held
            motion.shake = false;
            controls = {};
            controls.usb_cable = cable;
            controls.network_adapter = adapter;
            controls.jack = jack;
            controls.motion = motion;
            dragged.reset();
            xbox.reset();
            sony.reset();
        }
        mouse.lift(controls);
    }

    void paint(HDC to, const RECT& area) {
        BITMAPINFO info{};
        RECT at;
        {  // Not for longer: to paint takes milliseconds, and the machine asks for its buttons meanwhile.
            const std::lock_guard hold(lock);
            if (std::exchange(fresh, false))
                painted.swap(pixels);
            info.bmiHeader.biWidth = static_cast<LONG>(width);
            info.bmiHeader.biHeight = -static_cast<LONG>(height);
            at = place(area);
        }
        const int w = area.right;
        const int h = area.bottom;
        const int x = at.left;
        const int y = at.top;
        const int pw = at.right - at.left;
        const int ph = at.bottom - at.top;
        auto* const black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        for (const RECT& edge :
             {RECT{0, 0, w, y}, RECT{0, y + ph, w, h}, RECT{0, y, x, y + ph}, RECT{x + pw, y, w, y + ph}})
            FillRect(to, &edge, black);
        if (painted.empty()) {
            const RECT all{x, y, x + pw, y + ph};
            FillRect(to, &all, black);
            return;
        }
        info.bmiHeader.biSize = sizeof info.bmiHeader;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        SetStretchBltMode(to, HALFTONE);
        StretchDIBits(to, x, y, pw, ph, 0, 0, info.bmiHeader.biWidth, -info.bmiHeader.biHeight, painted.data(), &info,
                      DIB_RGB_COLORS, SRCCOPY);
    }

    static LRESULT CALLBACK handle(HWND window, UINT message, WPARAM w, LPARAM l) {
        auto* self = std::bit_cast<State*>(GetWindowLongPtrA(window, GWLP_USERDATA));
        switch (message) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            auto* const to = BeginPaint(window, &ps);
            if (self) {
                self->paint(to, picture_area(window));
                self->paint_bar(to, window);
            }
            EndPaint(window, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case kNewRates:
            if (self)
                self->retitle(window);
            return 0;
        case WM_SIZE:
        case WM_DPICHANGED:  // the buttons are elsewhere now; a new picture only draws over its own part
            InvalidateRect(window, nullptr, FALSE);
            return DefWindowProcA(window, message, w, l);
        case WM_GETMINMAXINFO: {
            const int dpi = static_cast<int>(GetDpiForWindow(window));
            RECT least{0, 0, MulDiv(button_bar::kLeastWidth, dpi, 96),
                       MulDiv(button_bar::kLeastHeight + button_bar::kHeight, dpi, 96)};
            AdjustWindowRect(&least, WS_OVERLAPPEDWINDOW, FALSE);
            std::bit_cast<MINMAXINFO*>(l)->ptMinTrackSize = {least.right - least.left, least.bottom - least.top};
            return 0;
        }
        case WM_SYSKEYDOWN:
            if (self && w == VK_RETURN && !(l & 1 << 30)) {
                self->whole_screen(window);
                return 0;
            }
            [[fallthrough]];
        case WM_SYSKEYUP:  // with Alt, which would open a menu
            if (self && w != VK_F4 && self->type(message == WM_SYSKEYDOWN, l))
                return 0;
            return DefWindowProcA(window, message, w, l);
        case WM_TIMER:
            if (self) {
                self->look_at_xbox(window);
                self->look_at_bar(window);
            }
            return 0;
        case WM_INPUT:
            if (self)
                self->look_at_sony(std::bit_cast<HRAWINPUT>(l));
            return DefWindowProcA(window, message, w, l);  // which frees it
        case WM_INPUT_DEVICE_CHANGE:
            if (self && w == GIDC_REMOVAL) {
                const std::lock_guard hold(self->lock);
                if (std::bit_cast<HANDLE>(l) == self->sony_device)
                    self->sony.reset();
            }
            return 0;
        case WM_KEYDOWN:
            if (self && !(l & 1 << 30) && (w == VK_F11 || (w == VK_ESCAPE && self->small_place))) {
                self->whole_screen(window);
                return 0;
            }
            if (self && self->has_keyboard && w == 'K' && GetKeyState(VK_CONTROL) < 0) {
                if (!(l & 1 << 30))
                    self->change_keys(window);
                return 0;
            }
            [[fallthrough]];
        case WM_KEYUP:
            if (self && !self->type(message == WM_KEYDOWN, l)) {
                if (message == WM_KEYDOWN && !(l & 1 << 30) && w == 'B')
                    self->turn_side(window);
                if (message == WM_KEYDOWN && !(l & 1 << 30) && w == 'F')
                    self->keep_picture(window);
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
            if (self && self->press_button(window, static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))))
                return 0;
            if (self) {
                const std::lock_guard hold(self->lock);
                self->mouse.press((w & MK_SHIFT) != 0);  // with Shift on the other side
            }
            [[fallthrough]];
        case WM_MOUSEMOVE:
            if (self && (w & MK_LBUTTON) && !self->monitor) {  // that is no touchscreen
                self->finger(window, static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l)),
                             (w & MK_CONTROL) != 0);
            }
            if (self && (w & MK_RBUTTON)) {
                self->tilt(window, static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l)), false);
                self->retitle(window);
            }
            return 0;
        case WM_LBUTTONUP:
            if (!(w & MK_RBUTTON))
                ReleaseCapture();
            if (self)
                self->release_button(window, static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l)));
            [[fallthrough]];
        case WM_KILLFOCUS:  // what is held then would stay held
            if (self)
                self->let_go(message == WM_KILLFOCUS);
            if (self && message == WM_KILLFOCUS) {
                self->pressed.reset();
                self->let_go_of_button();
                repaint_bar(window);
            }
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

Window::Window(bool has_monitor, bool monitor_first, bool has_keyboard) : state_(std::make_unique<State>()) {
    state_->has_monitor = has_monitor;
    state_->has_keyboard = has_keyboard;
    state_->monitor = monitor_first;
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
        s->window =
            CreateWindowExA(0, "VitaEMU", "VitaEMU", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                            area.right - area.left, area.bottom - area.top, nullptr, nullptr, kind.hInstance, nullptr);
        if (s->window) {
            area = {0, 0, 960, 544 + State::bar_height(s->window)};  // which its screen decides
            AdjustWindowRect(&area, WS_OVERLAPPEDWINDOW, FALSE);
            SetWindowPos(s->window, nullptr, 0, 0, area.right - area.left, area.bottom - area.top,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            SetWindowLongPtrA(s->window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(s));
            ShowWindow(s->window, SW_SHOWNORMAL);
            SetTimer(s->window, 1, 10, nullptr);
            s->retitle(s->window);
            const RAWINPUTDEVICE pads{1, 5, RIDEV_DEVNOTIFY, s->window};  // HID's generic desktop, game pads
            RegisterRawInputDevices(&pads, 1, sizeof pads);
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

void Window::show_later(std::function<void(vitaemu::Picture&)> draw) {
    {
        const std::lock_guard hold(state_->lock);
        state_->next = std::move(draw);
        state_->shown = Clock::now();
        if (!state_->artist.joinable())
            state_->artist = std::thread([s = state_.get()] { s->draw_all(); });
    }
    state_->changed.notify_all();
}

void Window::tell_time(vitaemu::Picoseconds machine) {
    {
        const std::lock_guard hold(state_->lock);
        if (!state_->rates.tell(machine, Clock::now().time_since_epoch()))
            return;
    }
    if (!state_->closed)
        PostMessageA(state_->window, kNewRates, 0, 0);  // its own thread writes the title, and nobody waits for it
}

vitaemu::Controls Window::controls() const {
    const std::lock_guard hold(state_->lock);
    vitaemu::Controls all = state_->controls;
    for (const auto& pad : {state_->xbox, state_->sony}) {
        if (pad)
            all = gamepads::with(all, *pad);
    }
    return all;
}
bool Window::wants_more() const {
    const std::lock_guard hold(state_->lock);
    return !state_->closed && !state_->next && !state_->drawing &&
           Clock::now() - state_->shown >= std::chrono::milliseconds(8);
}
bool Window::monitor() const { return state_->monitor; }
bool Window::threads_turned() const { return state_->threads_turned; }
bool Window::closed() const { return state_->closed; }

#else

struct Window::State {};
Window::Window(bool /*has_monitor*/, bool /*monitor_first*/, bool /*has_keyboard*/) {
    throw std::runtime_error("there is no window on this system yet; use --picture");
}
Window::~Window() = default;
void Window::show(const vitaemu::Picture& /*picture*/) {}
void Window::show_later(std::function<void(vitaemu::Picture&)> /*draw*/) {}
void Window::tell_time(vitaemu::Picoseconds /*machine*/) {}
vitaemu::Controls Window::controls() const { return {}; }
bool Window::wants_more() const { return false; }
bool Window::monitor() const { return false; }
bool Window::threads_turned() const { return false; }
bool Window::closed() const { return false; }

#endif

int beside_the_window(bool /*unused*/, const std::function<int()>& program) { return program(); }
