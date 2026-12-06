// Cocoa implementation of the platform-neutral UI layer (ui/window.h).
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CAConstraintLayoutManager.h>
#include <mutex>
#include <deque>
#include <atomic>
#include <cstdint>
#include <set>
#include "ui/window.h"

static NSApplication* s_app = nil;
static NSWindow* s_window = nil;
static id s_delegate = nil;
static id s_appLaunchDelegate = nil;
static UiWindow s_uiWindow = {UI_NWH_DEFAULT, nullptr};
static std::atomic<bool> s_quit{false};
static std::mutex s_keyMutex;
// Key state changes: (logical key, 1 = pressed / 0 = released).
static std::deque<std::pair<int, int>> s_keys;
// Key codes currently held down: the system's key auto-repeat re-fires
// keyDown: while a key is down, but only the first press produces a
// "down" event (the game implements its own key repeater).
static std::set<unsigned short> s_heldKeys;
static std::atomic<uint32_t> s_pxW{0};
static std::atomic<uint32_t> s_pxH{0};
static UiFrameSyncCallback s_frameSyncCb = nullptr;
static void* s_frameSyncUser = nullptr;

static int mapKey(unsigned short code) {
    switch (code) {
        case 123: case 0:      return KEY_LEFT;    // left / a
        case 124: case 2:      return KEY_RIGHT;   // right / d
        case 125: case 1:      return KEY_DOWN;    // down / s
        case 126: case 13: case 7: return KEY_CW;  // up / w / x
        case 6:                return KEY_CCW;     // z
        case 49:               return KEY_DROP;    // space
        case 35:               return KEY_PAUSE;   // p
        case 15:               return KEY_RESTART; // r
        case 12: case 53:      return KEY_QUIT;    // q / esc
        default:               return KEY_NONE;
    }
}

static void updatePixelSize() {
    if (s_window == nil) return;
    NSView* cv = [s_window contentView];
    CGFloat scale = [s_window backingScaleFactor];
    NSRect b = [cv bounds];
    s_pxW = (uint32_t)(b.size.width * scale + 0.5f);
    s_pxH = (uint32_t)(b.size.height * scale + 0.5f);
}

@interface TetrisView : NSView
@end
@implementation TetrisView
- (BOOL)acceptsFirstResponder { return YES; }
- (void)keyDown:(NSEvent*)event {
    const unsigned short code = (unsigned short)[event keyCode];
    const int k = mapKey(code);
    if (k == KEY_NONE) return;
    std::lock_guard<std::mutex> lk(s_keyMutex);
    // insert() reports whether the code was new: the system's auto-repeat
    // re-fires keyDown: for a key that is already down — only the first
    // press becomes a "down" event.
    if (s_heldKeys.insert(code).second)
        s_keys.push_back({k, 1});
}
- (void)keyUp:(NSEvent*)event {
    const unsigned short code = (unsigned short)[event keyCode];
    const int k = mapKey(code);
    if (k == KEY_NONE) return;
    std::lock_guard<std::mutex> lk(s_keyMutex);
    if (s_heldKeys.erase(code) != 0)
        s_keys.push_back({k, 0});
}
- (void)resignKey {
    // The view stopped being the key view (window lost focus / the app
    // deactivated): the key-ups of still-held keys are not guaranteed to
    // arrive — flush them so the game's "held" state cannot go stale.
    [super resignKey];
    std::lock_guard<std::mutex> lk(s_keyMutex);
    for (unsigned short code : s_heldKeys) {
        const int k = mapKey(code);
        if (k != KEY_NONE) s_keys.push_back({k, 0});
    }
    s_heldKeys.clear();
}
@end

@interface TetrisWinDelegate : NSObject
@end
@implementation TetrisWinDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender {
    (void)sender;
    s_quit = true; // block the raw close; the main loop performs a clean shutdown
    return NO;
}
- (void)windowDidResize:(NSNotification*)note {
    (void)note;
    updatePixelSize();
    // Continuous resizing: repaint the new size synchronously, right inside the
    // resize notification, instead of waiting for the pump loop's next
    // iteration to catch up (docs/design/macos_metal_window_resizing.md).
    // cb() blocks until the frame is presented, so the canvas lands in step
    // with each drag increment.
    if (s_frameSyncCb) s_frameSyncCb(s_pxW.load(), s_pxH.load(), s_frameSyncUser);
}
@end

void uiInit(void) {
    s_app = [NSApplication sharedApplication];
    [s_app setActivationPolicy:NSApplicationActivationPolicyRegular];

    NSMenu* mainMenu = [[NSMenu alloc] init];
    NSMenuItem* appItem = [[NSMenuItem alloc] init];
    [mainMenu addItem:appItem];
    NSMenu* appMenu = [[NSMenu alloc] initWithTitle:@"Tetris"];
    [appMenu addItemWithTitle:@"Quit Tetris" action:@selector(terminate:) keyEquivalent:@"q"];
    [appItem setSubmenu:appMenu];
    [s_app setMainMenu:mainMenu];

    // We pump events manually (nextEventMatchingMask, see uiPumpEvents)
    // instead of [NSApp run] — so finish the launch explicitly, exactly what
    // [NSApp run] does first (the app must be fully launched before it starts
    // processing events).
    //
    // [NSApp run] itself is NOT usable here: the sk_app pattern (a delegate
    // calling [NSApp stop:nil] in applicationDidFinishLaunching:) does not
    // reliably return on this OS/session — verified with diag/runprobe: the
    // notification fires, stop: is called, yet [NSApp run] never returns. A
    // hang in uiInit would leave the game without a window and without a way
    // to quit.
    [s_app finishLaunching];
}

const UiWindow* uiCreateWindow(uint32_t w, uint32_t h, const char* title) {
    NSRect rect = NSMakeRect(0, 0, w, h);
    NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                       NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    s_window = [[NSWindow alloc] initWithContentRect:rect
                                           styleMask:style
                                             backing:NSBackingStoreBuffered
                                               defer:NO];
    [s_window setTitle:[NSString stringWithUTF8String:title]];
    [s_window center];

    TetrisView* view = [[TetrisView alloc] initWithFrame:rect];
    [view setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
    // While a resize is in flight (the new Metal frame has not been presented
    // yet), pin the backing store to the top-left instead of letting Core
    // Animation stretch the last presented frame to fill the window. The
    // synchronous repaint in windowDidResize: replaces it within a frame.
    view.layerContentsPlacement = NSViewLayerContentsPlacementTopLeft;
    [s_window setContentView:view];
    // Where the pinned old frame no longer covers a grown window, the window
    // background shows through. Match the renderer's clear color (0x101018 in
    // frontend/renderer.cpp) so the gap during a resize is seamless.
    [s_window setBackgroundColor:[NSColor colorWithSRGBRed:16.0/255.0 green:16.0/255.0 blue:24.0/255.0 alpha:1.0]];

    s_delegate = [[TetrisWinDelegate alloc] init];
    [s_window setDelegate:s_delegate];

    // --- The Metal presentation layer, created and installed HERE, on the
    // MAIN thread, BEFORE the window is shown.
    // diag/metaltest3 (a per-variable bisection against a known-green
    // control window) proved that a CAMetalLayer which is (a) created off
    // the main thread, or (b) installed from a dispatch_async main-queue
    // block (with or without an explicit CATransaction commit), is NEVER
    // composited into the window: every presented frame is skipped
    // (presentedTime 0) and the window stays black, even though the
    // drawable textures fill up fine. The control's pattern — layer created
    // and attached by direct calls on the main thread — presents. The
    // renderer (game thread) picks the layer up from the content view in
    // platformInit; it only draws into it and presents.
    // Layer properties mirror the old platformInit (the 'props' bisection
    // phase proved them harmless): backing-scale contents, drawableSize in
    // device pixels, vsync, constraint layout, TopLeft contents gravity,
    // the window's colorspace. framebufferOnly stays NO (the default): the
    // screenshot readback blits the drawable texture into a buffer, and
    // Metal forbids blit SOURCES that are framebuffer-only.
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (device != nil) {
        CAMetalLayer* layer = [CAMetalLayer layer];
        [layer setDevice:device];
        [layer setPixelFormat:MTLPixelFormatBGRA8Unorm];
        [layer setContentsScale:[s_window backingScaleFactor]];
        [layer setDrawableSize:CGSizeMake(w * [s_window backingScaleFactor],
                                          h * [s_window backingScaleFactor])];
        [layer setDisplaySyncEnabled:YES];
        [layer setLayoutManager:[CAConstraintLayoutManager layoutManager]];
        [layer setAutoresizingMask:kCALayerWidthSizable | kCALayerHeightSizable];
        [layer setContentsGravity:kCAGravityTopLeft];
        if (s_window.colorSpace)
            [layer setColorspace:s_window.colorSpace.CGColorSpace];
        // Opt the content view into layer-backing: this makes its
        // layerContentsPlacement = TopLeft (set above) take effect.
        [view setWantsLayer:YES];
        [view setLayer:layer];
        layer.frame = view.bounds;
    }

    [s_window makeKeyAndOrderFront:s_app];
    [s_window makeFirstResponder:view];
    [s_app activateIgnoringOtherApps:YES];

    updatePixelSize();
    s_uiWindow.nwhType = UI_NWH_DEFAULT;
    s_uiWindow.nwh = s_window;
    return &s_uiWindow;
}

void uiPumpEvents(double timeoutSec) {
    // One autorelease pool per pump turn (the reference drains per
    // iteration; main() has no pool of its own under MRC).
    @autoreleasepool {
        NSDate* deadline = [NSDate dateWithTimeIntervalSinceNow:timeoutSec];
        NSEvent* e;
        while ((e = [NSApp nextEventMatchingMask:NSEventMaskAny
                                       untilDate:deadline
                                          inMode:NSDefaultRunLoopMode
                                        dequeue:YES]) != nil) {
            [NSApp sendEvent:e];
        }
    }
}

int uiShouldQuit(void) {
    return s_quit ? 1 : 0;
}

int uiPopKey(int* down) {
    std::lock_guard<std::mutex> lk(s_keyMutex);
    if (s_keys.empty()) {
        if (down) *down = 0;
        return KEY_NONE;
    }
    std::pair<int, int> e = s_keys.front();
    s_keys.pop_front();
    if (down) *down = e.second;
    return e.first;
}

void uiWindowSize(uint32_t* w, uint32_t* h) {
    if (w) *w = s_pxW;
    if (h) *h = s_pxH;
}

// macOS commits through the normal CALayer/Metal presentation path; nothing to
// do here.
void uiCommitFrame(void) {}

// Frame-sync hook: windowDidResize: calls cb() with the new content pixel size
// so the renderer repaints synchronously inside the resize notification
// (continuous resizing while dragging the window edge).
void uiSetFrameSyncCallback(UiFrameSyncCallback cb, void* userData) {
    s_frameSyncCb = cb;
    s_frameSyncUser = userData;
}

// GL-area frame driver: unused on macOS (the renderer presents to the window
// directly from its own thread).
void uiSetFrameDriver(UiFrameDriver cb, void* userData) {
    (void)cb; (void)userData;
}

// Windows composition path only; never called on macOS.
void* uiWindowResize(uint32_t w, uint32_t h) {
    (void)w; (void)h;
    return nullptr;
}

int uiWindowReadBackbuffer(uint32_t w, uint32_t h, void* out, uint32_t outSize) {
    (void)w; (void)h; (void)out; (void)outSize;
    return -1;
}

void uiShutdown(void) {
    if (s_app) [s_app terminate:nil];
}
