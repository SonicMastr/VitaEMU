// The window on a Mac. AppKit wants the program's first thread for itself, so the program runs beside it, on another
// (beside_the_window). The keys are those of window.cpp. The game controllers are those that macOS knows.
#import <Cocoa/Cocoa.h>
#import <GameController/GameController.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#include <pthread.h>
#include <pthread/qos.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "button_bar.h"
#include "gamepads.h"
#include "mac_keys.h"
#include "motion_keys.h"
#include "mouse_fingers.h"
#include "run_rates.h"
#include "screenshot.h"
#include "typed_keys.h"
#include "window.h"

using Clock = std::chrono::steady_clock;

namespace {
namespace button = vitaemu::button;
constexpr struct {
    int key;
    std::uint32_t button;
} kKeys[] = {
    {NSUpArrowFunctionKey, button::up},
    {NSRightArrowFunctionKey, button::right},
    {NSDownArrowFunctionKey, button::down},
    {NSLeftArrowFunctionKey, button::left},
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
    {'\r', button::start},
    {0x7F, button::select},
    {'H', button::ps},
    {'P', button::power},
    {'+', button::volume_up},
    {'-', button::volume_down},
};
constexpr struct {
    int key;
    unsigned axis;
    std::uint8_t value;
} kSticks[] = {{'A', 0, 0}, {'D', 0, 255}, {'W', 1, 0}, {'S', 1, 255},
               {'J', 2, 0}, {'L', 2, 255}, {'I', 3, 0}, {'K', 3, 255}};

std::atomic<bool> has_main_thread = false;  // AppKit runs there

struct Place {
    double x, y, width, height;
};

// What the controller in use holds. button::on_handheld makes a handheld's buttons of it.
std::optional<gamepads::Pad> look_at_pad() {
    GCExtendedGamepad* const from = GCController.current.extendedGamepad;
    if (!from)
        return std::nullopt;
    gamepads::Pad pad;
    const auto take = [&](GCControllerButtonInput* input, std::uint32_t as) {
        if (input.isPressed)
            pad.buttons |= as;
    };
    take(from.dpad.up, button::up);
    take(from.dpad.right, button::right);
    take(from.dpad.down, button::down);
    take(from.dpad.left, button::left);
    take(from.buttonA, button::cross);
    take(from.buttonB, button::circle);
    take(from.buttonX, button::square);
    take(from.buttonY, button::triangle);
    take(from.leftShoulder, button::l);
    take(from.leftTrigger, button::l2);
    take(from.leftThumbstickButton, button::l3);
    take(from.rightThumbstickButton, button::r3);
    take(from.rightShoulder, button::r);
    take(from.rightTrigger, button::r2);
    take(from.buttonMenu, button::start);
    take(from.buttonOptions, button::select);
    take(from.buttonHome, button::ps);
    const auto whole = [](float v) { return static_cast<int>(std::clamp(v, -1.0f, 1.0f) * 32767); };
    pad.sticks = {whole(from.leftThumbstick.xAxis.value), whole(-from.leftThumbstick.yAxis.value),
                  whole(from.rightThumbstick.xAxis.value), whole(-from.rightThumbstick.yAxis.value)};
    return pad;
}

// What the window and the program share. The window's thread may still have it when the program is done with it.
struct Shared {
    std::atomic<bool> closed = false;
    bool has_monitor = false, has_keyboard = false;
    std::atomic<bool> monitor = false;  // its picture is shown
    std::atomic<bool> threads_turned = false;
    std::mutex lock;                    // for all below
    vitaemu::Controls controls;
    bool typing = false;  // the keys are the Bluetooth keyboard's
    unsigned width = 960, height = 544;
    std::vector<std::uint32_t> pixels;
    std::optional<std::pair<int, int>> dragged;  // the right button's last place, in points of the picture
    std::optional<gamepads::Pad> pad;            // what a controller holds, while the window is in front
    MouseFingers mouse;
    unsigned mouse_x = 0, mouse_y = 0;
    double wheeled = 0;
    RunRates rates;

    // The picture's place in the window: as large as it fits, in its own proportions.
    Place place(NSSize area) const {
        const double scale = std::min(area.width / width, area.height / height);
        return {(area.width - width * scale) / 2, (area.height - height * scale) / 2, width * scale, height * scale};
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
    void finger(NSPoint at, NSSize area, bool two) {
        const std::lock_guard hold(lock);
        const Place p = place(area);
        if (p.width <= 0 || p.height <= 0)
            return;
        mouse_x = static_cast<unsigned>(std::clamp((at.x - p.x) * 1920 / p.width, 0.0, 1919.0));
        mouse_y = static_cast<unsigned>(std::clamp((at.y - p.y) * 1088 / p.height, 0.0, 1087.0));
        if (!monitor)  // that is no touchscreen
            mouse.move(controls, mouse_x, mouse_y, two);
    }
    void tilt(NSPoint at, NSSize area, bool begins) {
        const std::lock_guard hold(lock);
        const Place p = place(area);
        if (p.width <= 0 || p.height <= 0 || (!begins && !dragged))
            return;
        const std::pair to{static_cast<int>((at.x - p.x) * 960 / p.width),
                           static_cast<int>((at.y - p.y) * 544 / p.height)};
        if (!begins)
            motion_keys::drag(controls.motion, dragged->first, dragged->second, to.first, to.second);
        dragged = to;
    }
    void let_go_of_everything() {
        const std::lock_guard hold(lock);
        controls.keys = {};
        controls.buttons = 0;
        controls.sticks = vitaemu::Controls{}.sticks;
        controls.motion.shake = false;
        dragged.reset();
        mouse.lift(controls);
    }
};

// What the Mac's GPU shows of the pictures: it turns their colours into the screen's and makes them as large as the
// window.
class Surfaces {
public:
    // nullptr if there is no picture. The caller does not release it.
    IOSurfaceRef take(const std::vector<std::uint32_t>& pixels, unsigned width, unsigned height) {
        if (!width || !height || pixels.size() < std::size_t{width} * height)
            return nullptr;
        // Not the one on the screen
        IOSurfaceRef& to = *std::find_if(all_.begin(), all_.end() - 1, [&](IOSurfaceRef one) {
            return one != last_ && (!one || !IOSurfaceIsInUse(one));
        });
        if (!to || IOSurfaceGetWidth(to) != width || IOSurfaceGetHeight(to) != height) {
            if (to)
                CFRelease(to);
            to = IOSurfaceCreate((__bridge CFDictionaryRef) @{
                (__bridge id)kIOSurfaceWidth : @(width),
                (__bridge id)kIOSurfaceHeight : @(height),
                (__bridge id)kIOSurfaceBytesPerElement : @4,
                (__bridge id)kIOSurfacePixelFormat : @(std::uint32_t{'BGRA'})
            });
            if (!to)
                return nullptr;
            const CGColorSpaceRef colours = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            const CFPropertyListRef named = CGColorSpaceCopyPropertyList(colours);
            IOSurfaceSetValue(to, kIOSurfaceColorSpace, named);
            CFRelease(named);
            CGColorSpaceRelease(colours);
        }
        IOSurfaceLock(to, 0, nullptr);
        for (unsigned y = 0; y < height; y++) {
            const std::uint32_t* const from = pixels.data() + std::size_t{y} * width;
            auto* const line = reinterpret_cast<std::uint32_t*>(
                static_cast<std::uint8_t*>(IOSurfaceGetBaseAddress(to)) + y * IOSurfaceGetBytesPerRow(to));
            for (unsigned x = 0; x < width; x++)  // red is the picture's low byte; the fourth one is not looked at
                line[x] = 0xFF00'0000 | (from[x] & 0xFF00) | (from[x] >> 16 & 0xFF) | (from[x] & 0xFF) << 16;
        }
        IOSurfaceUnlock(to, 0, nullptr);
        return last_ = to;
    }
    Surfaces() = default;
    Surfaces(const Surfaces&) = delete;
    Surfaces& operator=(const Surfaces&) = delete;
    ~Surfaces() {
        for (IOSurfaceRef one : all_) {
            if (one)
                CFRelease(one);
        }
    }

private:
    std::array<IOSurfaceRef, 4> all_{};
    IOSurfaceRef last_ = nullptr;
};

// The key an event is about, as kKeys has it; 0 for one that means nothing here.
int key_of(NSEvent* event) {
    NSString* const text = event.charactersIgnoringModifiers.uppercaseString;
    if ((event.modifierFlags & NSEventModifierFlagCommand) || text.length == 0)
        return 0;
    const unichar c = [text characterAtIndex:0];
    if (c == '=')
        return '+';  // the same keys, with Shift and without
    return c == '_' ? '-' : c;
}
}  // namespace

// A button of the console: down for as long as the mouse holds it, and long enough for the console to see it.
@interface VitaButton : NSButton
@end

@implementation VitaButton {
    std::shared_ptr<Shared> _shared;
    std::uint32_t _button;
    unsigned _presses;
}
- (instancetype)initWithTitle:(NSString*)title button:(std::uint32_t)which shared:(std::shared_ptr<Shared>)shared {
    if ((self = [super initWithFrame:NSZeroRect])) {
        _shared = std::move(shared);
        _button = which;
        self.title = title;
    }
    return self;
}
- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    return YES;
}
- (void)hold:(BOOL)down {
    const std::lock_guard hold(_shared->lock);
    _shared->controls.buttons = down ? _shared->controls.buttons | _button : _shared->controls.buttons & ~_button;
}
- (void)mouseDown:(NSEvent*)event {
    const unsigned press = ++_presses;
    const Clock::time_point least = Clock::now() + std::chrono::milliseconds(button_bar::kLeastPress);
    [self hold:YES];
    [super mouseDown:event];  // comes back when the mouse lets go
    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(least - Clock::now()).count();
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, std::max<std::int64_t>(left, 0)), dispatch_get_main_queue(), ^{
        if (press == self->_presses)  // not pressed again since
            [self hold:NO];
    });
}
@end

@interface VitaScreen : NSView <NSWindowDelegate>
- (void)retitle;
@property(nonatomic, strong) NSView* bar;              // the row of buttons
@property(nonatomic, strong) NSButton* sideButton;     // which side the mouse touches
@property(nonatomic, strong) NSButton* pictureButton;  // keeps the picture
@end

@implementation VitaScreen {
    std::shared_ptr<Shared> _shared;
    Surfaces _surfaces;
}
- (instancetype)initWithFrame:(NSRect)frame shared:(std::shared_ptr<Shared>)shared {
    if ((self = [super initWithFrame:frame])) {
        _shared = std::move(shared);
        self.wantsLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawOnSetNeedsDisplay;
        self.layer.contentsGravity = kCAGravityResizeAspect;
        self.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    }
    return self;
}
- (BOOL)isFlipped {
    return YES;
}
- (BOOL)isOpaque {
    return YES;
}
- (BOOL)acceptsFirstResponder {
    return YES;
}
- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    return YES;
}

- (BOOL)wantsUpdateLayer {
    return YES;
}
- (void)updateLayer {
    IOSurfaceRef surface;
    {
        const std::lock_guard hold(_shared->lock);
        surface = _surfaces.take(_shared->pixels, _shared->width, _shared->height);
    }
    [CATransaction begin];
    CATransaction.disableActions = YES;  // at once, not faded in
    self.layer.contents = (__bridge id)surface;
    [CATransaction commit];
}
- (void)retitle {
    std::string text;
    {
        const std::lock_guard hold(_shared->lock);
        text = motion_keys::title(_shared->controls.motion, _shared->monitor, _shared->rates.text());
        if (_shared->typing)
            text += " - keyboard (Cmd K)";
    }
    self.window.title = @(text.c_str());
}
- (void)turnSide:(id)sender {
    bool back;
    {
        const std::lock_guard hold(_shared->lock);
        back = _shared->mouse.turn();
    }
    self.sideButton.title = @(back ? button_bar::kBack : button_bar::kFront);
    self.sideButton.state = back ? NSControlStateValueOn : NSControlStateValueOff;
}
- (void)keepPicture:(id)sender {
    std::vector<std::uint32_t> pixels;
    unsigned width, height;
    {
        const std::lock_guard hold(_shared->lock);
        width = _shared->width;
        height = _shared->height;
        pixels = _shared->pixels;
    }
    NSButton* const says = self.pictureButton;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        bool kept = false;
        try {
            NSString* const pictures =
                NSSearchPathForDirectoriesInDomains(NSPicturesDirectory, NSUserDomainMask, YES).firstObject;
            keep_screenshot(pictures.fileSystemRepresentation, width, height, pixels);
            kept = true;
        } catch (const std::exception&) {  // the button says so
        }
        dispatch_async(dispatch_get_main_queue(), ^{ says.title = kept ? @"Saved" : @"Not saved"; });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_main_queue(),
                       ^{ says.title = @(button_bar::kScreenshot); });
    });
}
- (NSPoint)placeOf:(NSEvent*)event {
    return [self convertPoint:event.locationInWindow fromView:nil];
}

- (BOOL)performKeyEquivalent:(NSEvent*)event {  // Cmd and K
    if ((event.modifierFlags & NSEventModifierFlagCommand) && _shared->has_keyboard &&
        [event.charactersIgnoringModifiers.lowercaseString isEqualToString:@"k"]) {
        if (!event.isARepeat) {
            const std::lock_guard hold(_shared->lock);
            _shared->typing = !_shared->typing;
            _shared->controls.keys = {};
            _shared->controls.buttons = 0;
            _shared->controls.sticks = vitaemu::Controls{}.sticks;
        }
        [self retitle];
        return YES;
    }
    return [super performKeyEquivalent:event];
}
// Whether the event was for the Bluetooth keyboard
- (bool)type:(NSEvent*)event down:(bool)down {
    const std::lock_guard hold(_shared->lock);
    if (!_shared->typing)
        return false;
    if (!(event.modifierFlags & NSEventModifierFlagCommand) || !down)
        typed_keys::press(_shared->controls.keys, mac_keys::usage(event.keyCode), down);
    return true;
}
- (void)keyDown:(NSEvent*)event {
    if ([self type:event down:true])
        return;
    const int key = key_of(event);
    if (key == 'B' && !event.isARepeat)
        [self turnSide:nil];
    if (key == 'F' && !event.isARepeat)
        [self keepPicture:nil];
    _shared->key(key, true, event.isARepeat);
    [self retitle];
}
- (void)keyUp:(NSEvent*)event {
    if ([self type:event down:false])
        return;
    _shared->key(key_of(event), false, false);
}
- (void)flagsChanged:(NSEvent*)event {  // with Control a second finger comes or goes where the first one is
    const std::lock_guard hold(_shared->lock);
    if (_shared->typing) {
        const NSEventModifierFlags flags = event.modifierFlags;
        _shared->controls.keys.held = typed_keys::held(
            flags & NSEventModifierFlagControl, flags & NSEventModifierFlagShift, flags & NSEventModifierFlagOption);
        return;
    }
    _shared->mouse.move(_shared->controls, _shared->mouse_x, _shared->mouse_y,
                        (event.modifierFlags & NSEventModifierFlagControl) != 0);
}
- (void)mouseDown:(NSEvent*)event {
    {
        const std::lock_guard hold(_shared->lock);
        _shared->mouse.press((event.modifierFlags & NSEventModifierFlagShift) != 0);  // with Shift on the other side
    }
    [self mouseDragged:event];
}
- (void)mouseDragged:(NSEvent*)event {
    _shared->finger([self placeOf:event], self.bounds.size, (event.modifierFlags & NSEventModifierFlagControl) != 0);
}
- (void)mouseUp:(NSEvent*)event {
    const std::lock_guard hold(_shared->lock);
    _shared->mouse.lift(_shared->controls);
}
- (void)rightMouseDown:(NSEvent*)event {
    _shared->tilt([self placeOf:event], self.bounds.size, true);
}
- (void)rightMouseDragged:(NSEvent*)event {
    _shared->tilt([self placeOf:event], self.bounds.size, false);
    [self retitle];
}
- (void)rightMouseUp:(NSEvent*)event {
    const std::lock_guard hold(_shared->lock);
    _shared->dragged.reset();
}
- (void)scrollWheel:(NSEvent*)event {
    const std::lock_guard hold(_shared->lock);
    _shared->wheeled += event.hasPreciseScrollingDeltas ? event.scrollingDeltaY / 20 : event.scrollingDeltaY;
    const int steps = static_cast<int>(_shared->wheeled);
    motion_keys::turn(_shared->controls.motion, steps);
    _shared->wheeled -= steps;
}
- (void)windowWillEnterFullScreen:(NSNotification*)note {
    [self bar:NO];  // the picture has all of it
}
- (void)windowDidExitFullScreen:(NSNotification*)note {
    [self bar:YES];
}
- (void)bar:(BOOL)there {
    self.bar.hidden = !there;
    NSRect all = self.superview.bounds;
    if (there) {
        all.size.height -= button_bar::kHeight;
        all.origin.y = button_bar::kHeight;
    }
    self.frame = all;
}
- (void)windowDidResignKey:(NSNotification*)note {
    _shared->let_go_of_everything();  // what is held then would stay held
}
- (void)windowWillClose:(NSNotification*)note {
    _shared->closed = true;
}
@end

namespace {
constexpr CGFloat kBar = button_bar::kHeight;

NSView* bar_of(VitaScreen* screen, const std::shared_ptr<Shared>& shared, CGFloat width) {
    NSMutableArray<NSButton*>* const all = [NSMutableArray array];
    NSButton* last_of_console = nil;
    for (const auto& item : button_bar::kItems) {
        NSButton* b;
        if (item.what == button_bar::What::Console)
            b = [[VitaButton alloc] initWithTitle:@(item.text) button:item.button shared:shared];
        else
            b = [NSButton
                buttonWithTitle:@(item.text)
                         target:screen
                         action:item.what == button_bar::What::Side ? @selector(turnSide:) : @selector(keepPicture:)];
        b.bezelStyle = NSBezelStyleRounded;
        b.refusesFirstResponder = YES;  // the keys stay the console's
        b.toolTip = @(item.hint);
        [b.widthAnchor constraintEqualToConstant:item.width].active = YES;
        if (item.what == button_bar::What::Console) {
            last_of_console = b;
        } else if (item.what == button_bar::What::Side) {
            b.buttonType = NSButtonTypePushOnPushOff;
            screen.sideButton = b;
        } else {
            screen.pictureButton = b;
        }
        [all addObject:b];
    }
    NSStackView* const row = [NSStackView stackViewWithViews:all];
    row.spacing = button_bar::kBetween;
    [row setCustomSpacing:button_bar::kApart afterView:last_of_console];
    row.translatesAutoresizingMaskIntoConstraints = NO;
    NSView* const bar = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, width, kBar)];
    bar.autoresizingMask = NSViewWidthSizable | NSViewMaxYMargin;
    [bar addSubview:row];
    [row.centerXAnchor constraintEqualToAnchor:bar.centerXAnchor].active = YES;
    [row.centerYAnchor constraintEqualToAnchor:bar.centerYAnchor].active = YES;
    return bar;
}
}  // namespace

struct Window::State {
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
    NSWindow* window = nil;
    VitaScreen* screen = nil;
    dispatch_source_t looks = nil;  // at the controller, every few milliseconds
    std::mutex lock;                // for what is below
    Clock::time_point shown{};
    std::function<void(vitaemu::Picture&)> next;  // for `artist`
    bool drawing = false, ending = false;
    std::condition_variable changed;  // of these three
    std::thread artist;               // there once it had something to draw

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
        {
            const std::lock_guard hold(shared->lock);
            shared->rates.add_picture();
            shared->width = picture.width;
            shared->height = picture.height;
            shared->pixels = picture.pixels;
        }
        VitaScreen* const on = screen;
        dispatch_async(dispatch_get_main_queue(), ^{ on.needsDisplay = YES; });
    }
};

Window::Window(bool has_monitor, bool monitor_first, bool has_keyboard) : state_(std::make_unique<State>()) {
    if (!has_main_thread)
        throw std::runtime_error("no window could be opened");
    State* const s = state_.get();
    s->shared->has_monitor = has_monitor;
    s->shared->has_keyboard = has_keyboard;
    s->shared->monitor = monitor_first;
    dispatch_sync(dispatch_get_main_queue(), ^{
        const NSRect area = NSMakeRect(0, 0, 960, 544 + kBar);
        s->window = [[NSWindow alloc] initWithContentRect:area
                                                styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                          NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
        s->window.releasedWhenClosed = NO;
        s->window.title = @"VitaEMU";
        s->window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
        s->window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
        s->window.contentMinSize = NSMakeSize(button_bar::kLeastWidth, button_bar::kLeastHeight + kBar);
        s->screen = [[VitaScreen alloc] initWithFrame:NSMakeRect(0, kBar, 960, 544) shared:s->shared];
        s->screen.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        NSView* const all = [[NSView alloc] initWithFrame:area];
        [all addSubview:s->screen];
        s->screen.bar = bar_of(s->screen, s->shared, 960);
        [all addSubview:s->screen.bar];
        s->window.contentView = all;
        s->window.delegate = s->screen;
        [s->window makeFirstResponder:s->screen];
        [s->screen retitle];
        [s->window center];
        [s->window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        constexpr std::int64_t kEvery = 8 * NSEC_PER_MSEC;
        s->looks = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(s->looks, DISPATCH_TIME_NOW, kEvery, kEvery / 8);
        NSWindow* const window = s->window;
        const std::shared_ptr<Shared> shared = s->shared;
        dispatch_source_set_event_handler(s->looks, ^{
            const auto pad = window.keyWindow ? look_at_pad() : std::nullopt;
            const std::lock_guard hold(shared->lock);
            shared->pad = pad;
        });
        dispatch_resume(s->looks);
    });
}

Window::~Window() {
    if (state_->artist.joinable()) {
        {
            const std::lock_guard hold(state_->lock);
            state_->ending = true;
        }
        state_->changed.notify_all();
        state_->artist.join();
    }
    NSWindow* const window = state_->window;
    const dispatch_source_t looks = state_->looks;
    dispatch_sync(dispatch_get_main_queue(), ^{
        dispatch_source_cancel(looks);
        window.delegate = nil;
        [window close];
    });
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
        const std::lock_guard hold(state_->shared->lock);
        if (!state_->shared->rates.tell(machine, Clock::now().time_since_epoch()))
            return;
    }
    VitaScreen* const on = state_->screen;
    dispatch_async(dispatch_get_main_queue(), ^{ [on retitle]; });
}

vitaemu::Controls Window::controls() const {
    const std::lock_guard hold(state_->shared->lock);
    return state_->shared->pad ? gamepads::with(state_->shared->controls, *state_->shared->pad)
                               : state_->shared->controls;
}
bool Window::wants_more() const {
    const std::lock_guard hold(state_->lock);
    return !state_->shared->closed && !state_->next && !state_->drawing &&
           Clock::now() - state_->shown >= std::chrono::milliseconds(8);
}
bool Window::monitor() const { return state_->shared->monitor; }
bool Window::threads_turned() const { return state_->shared->threads_turned; }
bool Window::closed() const { return state_->shared->closed; }

int beside_the_window(bool wanted, const std::function<int()>& program) {
    if (!wanted)
        return program();
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        struct Run {
            const std::function<int()>& program;
            int status = 1;
        } run{program};
        has_main_thread = true;
        pthread_attr_t kind;
        pthread_attr_init(&kind);
        pthread_attr_setstacksize(&kind, 8 << 20);  // what a first thread has; others get 512 KiB
        pthread_attr_set_qos_class_np(&kind, QOS_CLASS_USER_INTERACTIVE, 0);  // and so it is not put behind others
        pthread_t thread;
        const int failed = pthread_create(
            &thread, &kind,
            [](void* of) -> void* {
                Run& it = *static_cast<Run*>(of);
                @autoreleasepool {
                    it.status = it.program();
                }
                dispatch_async(dispatch_get_main_queue(), ^{
                    [NSApp stop:nil];  // which it looks at after the next event
                    [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                                        location:NSZeroPoint
                                                   modifierFlags:0
                                                       timestamp:0
                                                    windowNumber:0
                                                         context:nil
                                                         subtype:0
                                                           data1:0
                                                           data2:0]
                             atStart:YES];
                });
                return nullptr;
            },
            &run);
        pthread_attr_destroy(&kind);
        if (failed)
            throw std::runtime_error("no thread for the program");
        [NSApp run];
        pthread_join(thread, nullptr);
        has_main_thread = false;
        return run.status;
    }
}
