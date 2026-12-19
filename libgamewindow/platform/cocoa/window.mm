// Cocoa implementation of the platform-neutral UI layer (ui/window.h).
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CAConstraintLayoutManager.h>
#include <mutex>
#include <deque>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <set>
#include "ui/window.h"
#include "fs_transition.h"  // g_fsPhase (defined below, used by renderer.mm)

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

// Test hook: TETRIS_RESIZE_TEST="w1 h1 w2 h2 ..." (sizes in POINTS) resizes
// the window to each size one second after the previous (starting 1 s after
// launch) — driving the synchronous-resize path (windowDidResize: -> frame-
// sync callback) headlessly, exactly like a user drag/zoom. Lets the smoke
// test exercise the resize handshake without a display.
static uint32_t s_resizeTestW[8], s_resizeTestH[8];
static int s_resizeTestCount = 0;
static int s_resizeTestStep = 0;
static double s_resizeTestT0 = -1.0;  // reference time of the first step

// Test hook: TETRIS_FS_TEST="t1 t2 ..." (seconds after launch) toggles the
// window's full-screen state at each time — the programmatic twin of the
// green button (NSWindow's toggleFullScreen: drives the same custom
// transition: windowWillEnter/Exit + customWindowsTo* + startCustomAnimation
// *). Lets the transition be exercised headlessly with fs.log.
static double s_fsTestT[8];
static int s_fsTestCount = 0;
static int s_fsTestStep = 0;
static double s_fsTestT0 = -1.0;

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

// --- Full-screen transition (the green button) ------------------------------
// AppKit's DEFAULT transition animates a static snapshot of the window, which
// mismatches the live Metal drawable. So the transition is CUSTOM
// (NSWindowDelegate's customWindowsTo(Enter|Exit)FullScreenForWindow: +
// window:startCustomAnimationTo(Enter|Exit)FullScreenWithDuration:): AppKit
// still performs the state/space switch, but WE animate the visual.
//
// (a) THE LIVE WINDOW IS THE TRANSITION WINDOW, AND IT STAYS ON SCREEN.
//     customWindowsTo* returns the live window itself and never orders it
//     out. When the passed duration elapses, AppKit moves the windows it was
//     given into the destination space. A window that is ordered out at that
//     moment, or a stand-in returned in its place, is NOT carried along:
//     the stand-in lands on the full-screen space (headless, menu bar still
//     visible: it is not a full-screen window) and the real window stays on
//     the desktop (titled, black: the render loop is frozen). That was the
//     "split across two Spaces" of the earlier snapshot-window design.
//
// (b) THE STYLE MASK IS THE WINDOW'S FULL-SCREEN STATE. AppKit's own
//     transition switches it; a custom one must do it itself:
//     startCustomAnimationToEnter SETS NSWindowStyleMaskFullScreen before
//     animating, startCustomAnimationToExit CLEARS it before animating.
//
// (c) TIMING. AppKit starts the space switch when the duration it passed
//     elapses, whatever our animation is doing, so the animation runs for
//     exactly that duration, linearly (an ease-in-out tail would park the
//     window). The transition FINISHES at windowDidEnter/DidExitFullScreen:
//     (the space switch), not in the animation's completion: the two race at
//     ~duration. constrainFrameRect:toScreen: is bypassed while a transition
//     is in flight (TetrisWindow), so the enter animation lands exactly on the
//     full screen frame instead of 32 pt short under the menu bar.
//
// (d) PRESENTATION. The content TRACKS the window in BOTH directions:
//     uiPumpEvents polls the animating content size into s_pxW/s_pxH while
//     g_fsPhase != 0, and the main loop's per-pump repaintSynchronous
//     (main.cpp) renders the scene at the size the window has RIGHT NOW. The
//     synchronous repaint path is NOT gated by g_fsPhase (the freeze gate in
//     renderer.mm covers only the free-running frames), so the enter AND the
//     exit render through the whole animation. Every rendered frame then has
//     the aspect of the bounds it fills (ResizeAspect fits it 1:1, no bars),
//     the picture's aspect changes GRADUALLY with the window (windowed <->
//     full screen), and the last animation frame is already the final one —
//     no rescale jump when the space switch lands (the old behavior: the
//     frozen pre-transition frame, letterboxed, was swapped for the first
//     post-transition render only AFTER the switch — a visible scale jump).
//     Every present is UNTIED from the CATransaction for the whole transition
//     (fsBeginTransition: presentsWithTransaction = NO,
//     allowsNextDrawableTimeout = NO), because the WindowServer holds
//     transactions for ~500 ms during the space switch; the latter also makes
//     nextDrawable return nil instead of blocking if the pool starves during
//     the switch (that frame is skipped, the layer keeps its last one).
//     The windowDidResize: synchronous repaint stays suppressed in BOTH
//     phases: the pump loop drives the repaints instead (the same handshake,
//     the same cadence as a drag resize).
//
// (e) EXIT TARGET. The saved windowed FRAME (fsExitFrameTarget): translated
//     onto the current screen if the display changed, clamped to its visible
//     area. The window is titled again when it lands (the mask was cleared at
//     the exit animation's start), so the round trip restores the exact
//     pre-click frame.
std::atomic<int> g_fsPhase{0};  // 0 none, 1 entering, 2 exiting (main thread)
static NSRect s_savedFrame = NSZeroRect;   // windowed frame at the click
static NSRect s_enterTarget = NSZeroRect;  // the screen frame for the enter animation
// Watchdogs (checked by uiPumpEvents). If the space switch never arrives
// within duration + 1.5 s of startCustomAnimation*, or AppKit goes quiet for
// 4 s after the transition began, the transition is aborted and the window is
// restored to a usable state. Otherwise g_fsPhase would stay nonzero and the
// game thread's freeze gate would drop every frame.
static double s_fsAnimStartT = -1.0;
static double s_fsAnimDuration = 0.0;
static double s_fsBeginT = -1.0;

static void fsLog(const char* what);  // defined below

static CAMetalLayer* fsLayer() {
    return s_window ? (CAMetalLayer*)[[s_window contentView] layer] : nil;
}
// Enter/exit in flight: untie every present from the CATransaction (block
// comment (d)). Idempotent: windowWill(Enter|Exit)FullScreen: and
// customWindowsTo(Enter|Exit)FullScreenForWindow: both call it.
static void fsBeginTransition(int phase) {
    g_fsPhase = phase;
    s_fsAnimStartT = -1.0;              // no animation running yet (watchdog disarmed)
    s_fsBeginT = CACurrentMediaTime();  // arm the "AppKit went quiet" guard
    CAMetalLayer* l = fsLayer();
    if (l) {
        l.presentsWithTransaction = NO;
        l.allowsNextDrawableTimeout = NO;
    }
}
// Back to the normal state. Deliberately does NOT repaint: the synchronous
// repaint is a blocking main<->game handshake, and the main loop's next pump
// repaints the final size ~16 ms later anyway. Idempotent.
static void fsFinishTransition(void) {
    if (g_fsPhase == 0) return;
    fsLog("transition finished");
    updatePixelSize();
    g_fsPhase = 0;
    s_fsAnimStartT = -1.0;  // disarm the watchdogs
    s_fsBeginT = -1.0;
    CAMetalLayer* l = fsLayer();
    if (l) l.allowsNextDrawableTimeout = YES;
}
// The space switch happened (windowDidEnter/DidExitFullScreen:): the window
// is now in the space it belongs to. Idempotent.
static void fsSpaceSwitched(void) {
    if (g_fsPhase == 0) return;
    [s_window makeKeyAndOrderFront:nil];
    fsFinishTransition();
}
// The transition failed (windowDidFailTo*) or a watchdog fired: put the live
// window back where the user can see and use it.
static void fsAbortTransition(void) {
    if (g_fsPhase == 1) {
        // The enter failed: the window is still in the windowed space. Clear
        // the full-screen style (set at the animation's start) and restore
        // the frame.
        [s_window setStyleMask:[s_window styleMask] & ~NSWindowStyleMaskFullScreen];
        [s_window setFrame:s_savedFrame display:YES];
    } else if (g_fsPhase == 2) {
        // The exit failed: the window is still in the full-screen space.
        // Leave it a proper full-screen window; AppKit's fallback exit, which
        // follows didFailToExitFullScreen:, expects exactly that state.
        [s_window setStyleMask:[s_window styleMask] | NSWindowStyleMaskFullScreen];
        NSScreen* s = [s_window screen] ? [s_window screen] : [NSScreen mainScreen];
        [s_window setFrame:[s frame] display:YES];
    }
    [s_window makeKeyAndOrderFront:nil];
    // The transition size tracker (block comment (d)) may have left s_pxW/
    // s_pxH at an intermediate animation size: resync them with the restored
    // frame — from the next pump on, the game renders at whatever these say.
    updatePixelSize();
    g_fsPhase = 0;
    s_fsAnimStartT = -1.0;  // disarm the watchdogs
    s_fsBeginT = -1.0;
    CAMetalLayer* l = fsLayer();
    if (l) {
        l.presentsWithTransaction = NO;
        l.allowsNextDrawableTimeout = YES;
    }
}
// The exit's target (block comment (e)).
static NSRect fsExitFrameTarget(void) {
    NSRect frame = s_savedFrame;
    if (NSIsEmptyRect(frame))
        frame = s_window ? [s_window frame] : NSMakeRect(0, 0, 640, 640);
    NSScreen* current = (s_window && [s_window screen]) ? [s_window screen]
        : [NSScreen mainScreen];
    NSScreen* original = nil;
    for (NSScreen* s in [NSScreen screens])
        if (NSIntersectsRect([s frame], frame)) { original = s; break; }
    if (original != nil && original != current) {
        frame.origin.x += NSMinX([current frame]) - NSMinX([original frame]);
        frame.origin.y += NSMinY([current frame]) - NSMinY([original frame]);
    }
    NSRect visible = [current visibleFrame];
    frame.size.width  = MIN(frame.size.width,  visible.size.width);
    frame.size.height = MIN(frame.size.height, visible.size.height);
    frame.origin.x = MAX(NSMinX(visible),
                         MIN(frame.origin.x, NSMaxX(visible) - frame.size.width));
    frame.origin.y = MAX(NSMinY(visible),
                         MIN(frame.origin.y, NSMaxY(visible) - frame.size.height));
    return frame;
}

static void fsLog(const char* what) {
    NSRect f = s_window ? [s_window frame] : NSZeroRect;
    NSView* cv = s_window ? [s_window contentView] : nil;
    NSRect b = cv ? [cv bounds] : NSZeroRect;
    CAMetalLayer* l = cv ? (CAMetalLayer*)[cv layer] : nil;
    const int vis = s_window ? (int)[s_window isVisible] : -1;
    // The full-screen style bit: must be 1 from startCustomAnimationToEnter
    // until startCustomAnimationToExit.
    const int fsm = s_window
        ? (int)(((NSUInteger)[s_window styleMask] & NSWindowStyleMaskFullScreen) != 0) : -1;
    // Whether the window is on the active space (the split shows up as 0
    // after didEnterFullScreen).
    const int onSpace = s_window ? (int)[s_window isOnActiveSpace] : -1;
    NSString* g = l ? l.contentsGravity : nil;
    fprintf(stderr, "[tetris][fs] %s t=%.4f frame=%gx%g content=%gx%g "
            "layer=%gx%g drawable=%lux%lu px=%ux%u gravity=%s vis=%d fs=%d space=%d\n",
            what, CACurrentMediaTime(),
            f.size.width, f.size.height, b.size.width, b.size.height,
            l ? l.bounds.size.width : 0.0, l ? l.bounds.size.height : 0.0,
            l ? (unsigned long)l.drawableSize.width : 0UL,
            l ? (unsigned long)l.drawableSize.height : 0UL,
            s_pxW.load(), s_pxH.load(),
            g ? g.UTF8String : "(nil)", vis, fsm, onSpace);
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
@end

// The window stopped being key (focus lost to another app / a Space switch):
// the key-ups of still-held keys are NOT guaranteed to arrive — flush them so
// the game's "held" state cannot go stale. Called from the delegate's
// windowDidResignKey: (NSView has no resignKey hook — the old -resignKey
// override here never fired).
static void flushHeldKeys() {
    std::lock_guard<std::mutex> lk(s_keyMutex);
    for (unsigned short code : s_heldKeys) {
        const int k = mapKey(code);
        if (k != KEY_NONE) s_keys.push_back({k, 0});
    }
    s_heldKeys.clear();
}

// The window, with one override: the standard constrainFrameRect:toScreen:
// keeps a window's title bar reachable on screen, which would clamp the
// custom full-screen animation's target (the full screen frame, including
// the menu-bar area) to the visible area — the window would land 32 pt
// short, under the menu bar, and the space switch would have to finish the
// move. While a transition is in flight the constraint is bypassed so the
// animation lands exactly on the true full-screen frame (verified in
// fs.log; see the block comment).
@interface TetrisWindow : NSWindow
@end
@implementation TetrisWindow
    - (NSRect)constrainFrameRect:(NSRect)frameRect toScreen:(NSScreen*)screen {
    if (g_fsPhase != 0)
        return frameRect;
    return [super constrainFrameRect:frameRect toScreen:screen];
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
- (void)windowDidResignKey:(NSNotification*)note {
    (void)note;
    flushHeldKeys();
}
- (void)windowWillEnterFullScreen:(NSNotification*)note {
    (void)note;
    fsBeginTransition(1);
    fsLog("willEnterFullScreen");
}
- (void)windowWillExitFullScreen:(NSNotification*)note {
    (void)note;
    fsBeginTransition(2);
    fsLog("willExitFullScreen");
}
// --- Custom transition (see the block comment above) ----------------------
- (NSArray*)customWindowsToEnterFullScreenForWindow:(NSWindow*)window {
    s_savedFrame = [window frame];
    NSScreen* screen = [window screen] ? [window screen] : [NSScreen mainScreen];
    s_enterTarget = [screen frame];
    fsBeginTransition(1);  // idempotent (windowWillEnterFullScreen: too)
    fsLog("customWindowsToEnterFullScreen");
    // The LIVE window, left on screen (block comment (a)).
    return [NSArray arrayWithObject:window];
}
- (NSArray*)customWindowsToExitFullScreenForWindow:(NSWindow*)window {
    fsBeginTransition(2);  // idempotent (windowWillExitFullScreen: too)
    fsLog("customWindowsToExitFullScreen");
    return [NSArray arrayWithObject:window];
}
- (void)window:(NSWindow*)window startCustomAnimationToEnterFullScreenWithDuration:(NSTimeInterval)duration {
    fsLog("startCustomAnimationToEnterFullScreen");
    // REQUIRED (block comment (b)): full-screen style BEFORE animating.
    [window setStyleMask:[window styleMask] | NSWindowStyleMaskFullScreen];
    s_fsAnimStartT = CACurrentMediaTime();  // arm the watchdog
    s_fsAnimDuration = duration;
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext* ctx) {
        ctx.duration = duration;
        ctx.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionLinear];
        [[s_window animator] setFrame:s_enterTarget display:YES];
    } completionHandler:^{
        // Finishing happens at the space switch (block comment (c)).
        fsLog("enter animation done");
    }];
}
- (void)window:(NSWindow*)window startCustomAnimationToExitFullScreenWithDuration:(NSTimeInterval)duration {
    const NSRect target = fsExitFrameTarget();
    fsLog("startCustomAnimationToExitFullScreen");
    // REQUIRED (block comment (b)): leave the full-screen style BEFORE
    // animating, so the window is titled again when the switch moves it back.
    [window setStyleMask:[window styleMask] & ~NSWindowStyleMaskFullScreen];
    s_fsAnimStartT = CACurrentMediaTime();  // arm the watchdog
    s_fsAnimDuration = duration;
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext* ctx) {
        ctx.duration = duration;
        ctx.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionLinear];
        [[s_window animator] setFrame:target display:YES];
    } completionHandler:^{
        fsLog("exit animation done");
    }];
}
- (void)windowDidEnterFullScreen:(NSNotification*)note {
    (void)note;
    fsLog("didEnterFullScreen");
    fsSpaceSwitched();
}
- (void)windowDidExitFullScreen:(NSNotification*)note {
    (void)note;
    fsLog("didExitFullScreen");
    fsSpaceSwitched();
}
- (void)windowDidFailToEnterFullScreen:(NSWindow*)window {
    (void)window;
    fsLog("didFailToEnterFullScreen");
    fsAbortTransition();
}
- (void)windowDidFailToExitFullScreen:(NSWindow*)window {
    (void)window;
    fsLog("didFailToExitFullScreen");
    fsAbortTransition();
}
- (void)windowDidResize:(NSNotification*)note {
    (void)note;
    if (g_fsPhase != 0) {
        // A full-screen transition is in flight (block comment (d)): no
        // new-size present here. uiPumpEvents tracks the animating size
        // into s_pxW/s_pxH and the main loop drives the repaints —
        // deliberately not from this notification.
        fsLog("windowDidResize (suppressed: full-screen transition)");
        return;
    }
    updatePixelSize();
    fsLog("windowDidResize");
    // Continuous resizing: repaint the new size synchronously, right inside
    // the resize notification. cb() presents the new-size frame from here
    // inside this resize CATransaction (presentsWithTransaction — see
    // uiPresentFrame in renderer.mm), so the content and the window's new
    // bounds commit in the same refresh.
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

    if (const char* e = ::getenv("TETRIS_RESIZE_TEST")) {
        const char* p = e;
        while (s_resizeTestCount < 8) {
            char* end = nullptr;
            const long w = ::strtol(p, &end, 10);
            if (end == p || w < 32) break;
            p = end;
            const long h = ::strtol(p, &end, 10);
            if (end == p || h < 32) break;
            s_resizeTestW[s_resizeTestCount] = (uint32_t)w;
            s_resizeTestH[s_resizeTestCount] = (uint32_t)h;
            ++s_resizeTestCount;
            p = end;
        }
        if (s_resizeTestCount)
            fprintf(stderr, "[tetris] resize test: %d size(s)\n", s_resizeTestCount);
        else
            fprintf(stderr, "[tetris] bad TETRIS_RESIZE_TEST '%s' (want 'w h ...')\n", e);
    }
    if (const char* e = ::getenv("TETRIS_FS_TEST")) {
        const char* p = e;
        while (s_fsTestCount < 8) {
            char* end = nullptr;
            const double t = ::strtod(p, &end);
            if (end == p || t < 0.5) break;
            s_fsTestT[s_fsTestCount++] = t;
            p = end;
        }
        if (s_fsTestCount)
            fprintf(stderr, "[tetris] fs test: %d toggle(s)\n", s_fsTestCount);
        else
            fprintf(stderr, "[tetris] bad TETRIS_FS_TEST '%s' (want 't1 t2 ...' seconds)\n", e);
    }
}

const UiWindow* uiCreateWindow(uint32_t w, uint32_t h, const char* title) {
    NSRect rect = NSMakeRect(0, 0, w, h);
    NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    s_window = [[TetrisWindow alloc] initWithContentRect:rect
                styleMask:style
                backing:NSBackingStoreBuffered
                defer:NO];
    [s_window setTitle:[NSString stringWithUTF8String:title]];
    // The green button (full screen) is part of this window's contract; the
    // custom transition hooks below (customWindowsTo*FullScreenForWindow:)
    // animate it.
    [s_window setCollectionBehavior:NSWindowCollectionBehaviorFullScreenPrimary];
    [s_window center];

    TetrisView* view = [[TetrisView alloc] initWithFrame:rect];
    [view setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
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
    // device pixels, vsync, constraint layout, ResizeAspect contents gravity
    // (PERMANENT — see the set below and the full-screen block comment),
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
        // PERMANENT: the layer scales its contents to fit the bounds (aspect
        // preserved, centered) whenever contents and bounds disagree — a
        // mid-flight resize, or a full-screen transition in which the model
        // size is final while the visible bounds still animate. Any such
        // mismatch shows a centered, letterboxed frame (the window's
        // background fills the bars — it matches the clear color), never a
        // corner-pinned stale one; the normal in-flight-resize look.
        // Steady state has contents == bounds, so the fit is exactly 1:1.
        [layer setContentsGravity:kCAGravityResizeAspect];
        if (s_window.colorSpace)
            [layer setColorspace:s_window.colorSpace.CGColorSpace];
        // No implicit animations on the geometry keys: on a resize/zoom the
        // layer's bounds/position must snap with the window frame (the Metal
        // content is re-rendered at the new size, not animated) — with the
        // default actions the CA animation would lag the window server's
        // frame for large jumps and show a stale, mis-sized frame.
        [layer setActions:@{@"bounds": [NSNull null],
                            @"position": [NSNull null],
                            @"contentsScale": [NSNull null]}];
        // Opt the content view into layer-backing and install the layer.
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
    // Transition watchdog (see s_fsAnimStartT): if the space switch
    // (didEnter/didExit) never arrives within duration + 1.5 s of
    // startCustomAnimation*, the transition is stuck: abort it and restore the
    // window to a usable state.
    if (g_fsPhase != 0 && s_fsAnimStartT > 0 &&
        CACurrentMediaTime() - s_fsAnimStartT > s_fsAnimDuration + 1.5) {
        fsLog("watchdog: space switch never came, aborting transition");
        s_fsAnimStartT = -1.0;
        fsAbortTransition();
    }
    // Second watchdog: AppKit went quiet — no startCustomAnimation* (which
    // would arm the guard above) and no did*/didFailTo* ever arrived, so the
    // transition is neither completing nor failing: g_fsPhase stays nonzero
    // and the freeze gate drops every game frame. A healthy transition is
    // done ~1.2 s after windowWill(Enter|Exit)FullScreen:; at 4 s force the
    // abort path, which restores the window to a usable windowed state
    // (idempotent with a late AppKit callback).
    if (g_fsPhase != 0 && s_fsBeginT > 0 &&
        CACurrentMediaTime() - s_fsBeginT > 4.0) {
        fsLog("watchdog: no AppKit callbacks, aborting transition");
        s_fsBeginT = -1.0;
        fsAbortTransition();
    }
    // Zoom-out AND zoom-in: make the content TRACK the animating window
    // (block comment (d)). Poll the window's CURRENT content size into
    // s_pxW/s_pxH every pump, so the main loop's repaintSynchronous renders
    // the scene at the size the window has right now: every presented frame's
    // aspect equals the animating bounds' aspect (ResizeAspect fits it 1:1,
    // no letterbox), the picture's aspect changes gradually with the window
    // (windowed <-> full screen), and the last animation frame is already the
    // final one — no rescale jump when the space switch lands.
    if (g_fsPhase != 0 && s_window != nil) updatePixelSize();
    // Test hook (see s_resizeTestW): one setContentSize per elapsed second —
    // each triggers windowWillResize:/windowDidResize: like a real resize.
    if (s_resizeTestCount > 0 && s_window != nil) {
        const double now = [NSDate timeIntervalSinceReferenceDate];
        if (s_resizeTestT0 < 0) s_resizeTestT0 = now + 1.0;  // first step after 1 s
        const double elapsed = now - s_resizeTestT0;
        if (elapsed >= 0) {
            const int due = (int)(elapsed / 1.0);
            while (s_resizeTestStep < s_resizeTestCount && s_resizeTestStep <= due) {
                [s_window setContentSize:NSMakeSize(s_resizeTestW[s_resizeTestStep],
                                                    s_resizeTestH[s_resizeTestStep])];
                ++s_resizeTestStep;
            }
        }
    }
    // Test hook (see s_fsTestT): toggleFullScreen: at each scheduled time —
    // the programmatic twin of the green button (the same custom transition).
    // Deferred while a transition is still in flight (g_fsPhase != 0), so a
    // pending toggle can never race the one in progress.
    if (s_fsTestCount > 0 && s_window != nil) {
        const double now = [NSDate timeIntervalSinceReferenceDate];
        if (s_fsTestT0 < 0) s_fsTestT0 = now;
        if (s_fsTestStep < s_fsTestCount &&
            now - s_fsTestT0 >= s_fsTestT[s_fsTestStep] && g_fsPhase == 0) {
            fsLog("fs test: toggle");
            [s_window toggleFullScreen:nil];
            ++s_fsTestStep;
        }
        // 1 Hz heartbeat while the fs test is armed: proves the main thread
        // (and this pump) is still alive between transition events — if a
        // log gap has heartbeats in it, the main thread was free and the
        // missing event was never delivered; without them, the main thread
        // was wedged.
        static double s_fsBeat = 0.0;
        if (now - s_fsBeat >= 1.0) {
            s_fsBeat = now;
            fsLog("fs test: heartbeat");
        }
    }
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
