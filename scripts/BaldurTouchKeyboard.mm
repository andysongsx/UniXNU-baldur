// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurTouchKeyboard — Native macOS 27.3 Manual-Summon Full Mac ANSI Virtual Keyboard
// for Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur).
//
// Features:
//  - Pure manual summon & instant 1-tap dismiss (ZERO unwanted auto-popup on wallpaper/focus).
//  - Works on BOTH Lock Screen / LoginWindow (via SkyLight level-400 overlay space) AND Desktop,
//    injecting real kernel HID keystrokes via BaldurVirtualKeyboard -> BaldurKeyboardHid/BaldurMediaHid.
//  - Floating frosted-glass "⌨ 键盘" summon pill (always available on Lock Screen, toggleable on Desktop,
//    freely draggable) + menu bar toggle + S/M/L/Full presets + bottom-right resize handle.
//  - Full 79-key Mac ANSI layout (Esc, F1-F12/Media, Numbers, QWERTY, Tab, Caps, L/R Shift,
//    Delete/FwdDel, Return, Fn/Ctrl/Opt/Cmd with tap-sticky & double-tap lock, inverted-T arrows).

#import <AppKit/AppKit.h>
#import <CoreGraphics/CGSession.h>
#import <IOKit/IOKitLib.h>
#import <QuartzCore/QuartzCore.h>

#include <dlfcn.h>
#include <mach/mach_time.h>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

static constexpr uint32_t kVkbOpenType   = 0x564B4231u; /* 'VKB1' */
static constexpr uint32_t kVkbSelInfo    = 0u;
static constexpr uint32_t kVkbSelTapKey  = 1u;
static constexpr uint32_t kVkbSelMedia   = 2u;
static constexpr uint32_t kVkbSelRelease = 3u;

/* Canonical 79-key Mac ANSI layout (6 rows x 60 quarter-units) */
static const char *kBaseLabels[6][14] = {
    {"Esc","F1","F2","F3","F4","F5","F6","F7","F8","F9","F10","F11","F12","⌦"},
    {"`","1","2","3","4","5","6","7","8","9","0","-","=","⌫"},
    {"⇥","q","w","e","r","t","y","u","i","o","p","[","]","\\"},
    {"⇪","a","s","d","f","g","h","j","k","l",";","'","↩",""},
    {"⇧","z","x","c","v","b","n","m",",",".","/","⇧","",""},
    {"fn","⌃","⌥","⌘","Space","⌘","⌥","⌃","◀","▲","▼","▶","",""}
};

static const char *kShiftLabels[6][14] = {
    {"Esc","F1","F2","F3","F4","F5","F6","F7","F8","F9","F10","F11","F12","⌦"},
    {"~","!","@","#","$","%","^","&","*","(",")","_","+","⌫"},
    {"⇥","Q","W","E","R","T","Y","U","I","O","P","{","}","|"},
    {"⇪","A","S","D","F","G","H","J","K","L",":","\"","↩",""},
    {"⇧","Z","X","C","V","B","N","M","<",">","?","⇧","",""},
    {"fn","⌃","⌥","⌘","Space","⌘","⌥","⌃","◀","▲","▼","▶","",""}
};

static const char *kFnRow0Labels[14] = {
    "Esc","☀︎-","☀︎+","⏹","▶","⏪","⏩","⏮","⏯","⏭","🔇","🔉","🔊","⌦"
};

static const uint16_t kFnRow0Media[14] = {
    0, 0x70, 0x6F, 0xB7, 0xB0, 0xB4, 0xB3, 0xB6, 0xCD, 0xB5, 0xE2, 0xEA, 0xE9, 0
};

static const int kQuarter[6][14] = {
    {6,4,4,4,4,4,4,4,4,4,4,4,4,6},
    {4,4,4,4,4,4,4,4,4,4,4,4,4,8},
    {6,4,4,4,4,4,4,4,4,4,4,4,4,6},
    {7,4,4,4,4,4,4,4,4,4,4,4,9,0},
    {9,4,4,4,4,4,4,4,4,4,4,11,0,0},
    {4,4,4,5,18,5,4,4,4,4,4,4,0,0}
};

static const int kHidCode[6][14] = {
    {0x29,58,59,60,61,62,63,64,65,66,67,68,69,0x4C},
    {0x35,30,31,32,33,34,35,36,37,38,39,45,46,42},
    {43,20,26,8,21,23,28,24,12,18,19,47,48,49},
    {57,4,22,7,9,10,11,13,14,15,51,52,40,0},
    {225,29,27,6,25,5,17,16,54,55,56,229,0,0},
    {256,224,226,227,44,231,230,228,80,82,81,79,0,0}
};

static const int kRowCount[6] = {14, 14, 14, 13, 12, 12};

static uint64_t uptimeMs()
{
    static mach_timebase_info_data_t tb = {};
    static dispatch_once_t once;
    dispatch_once(&once, ^{ mach_timebase_info(&tb); });
    const __uint128_t ns = (__uint128_t)mach_absolute_time() * tb.numer / tb.denom;
    return (uint64_t)(ns / 1000000ULL);
}

static NSScreen *builtinScreen()
{
    NSScreen *onlineFallback = nil;
    for (NSScreen *screen in NSScreen.screens) {
        CGDirectDisplayID did = [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
        if (did && CGDisplayIsBuiltin(did)) {
            if (CGDisplayIsOnline(did) && !CGDisplayIsAsleep(did)) {
                return screen;
            }
            if (!onlineFallback) onlineFallback = screen;
        }
    }
    return onlineFallback ?: (NSScreen.mainScreen ?: NSScreen.screens.firstObject);
}

static bool isScreenLockedOrLogin()
{
    NSDictionary *s = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    if (!s) return true;
    id locked = s[@"CGSSessionScreenIsLocked"];
    if ([locked respondsToSelector:@selector(boolValue)] && [locked boolValue]) {
        return true;
    }
    id done = s[(__bridge NSString *)kCGSessionLoginDoneKey];
    if (done && [done respondsToSelector:@selector(boolValue)] && ![done boolValue]) {
        return true;
    }
    io_registry_entry_t root = IORegistryGetRootEntry(kIOMainPortDefault);
    if (root) {
        CFTypeRef v = IORegistryEntryCreateCFProperty(root, CFSTR("IOConsoleLocked"), kCFAllocatorDefault, 0);
        IOObjectRelease(root);
        if (v) {
            bool isLocked = (CFGetTypeID(v) == CFBooleanGetTypeID()) && CFBooleanGetValue((CFBooleanRef)v);
            CFRelease(v);
            if (isLocked) return true;
        }
    }
    return false;
}

/* --- SkyLight Lock-Screen Space Helper (places keyboard & pill above Lock Screen level 200 & SecurityAgent 300) --- */
struct SkyLightLockSpace {
    using MainCidFn      = int (*)(void);
    using SpaceCreateFn  = uint64_t (*)(int, int, CFDictionaryRef);
    using SpaceDestroyFn = int (*)(int, uint64_t);
    using SpaceSetLvlFn  = int (*)(int, uint64_t, int);
    using AddWinsFn      = void (*)(int, CFArrayRef, CFArrayRef);
    using ShowSpacesFn   = void (*)(int, CFArrayRef);
    using HideSpacesFn   = void (*)(int, CFArrayRef);

    MainCidFn      mainCid   = nullptr;
    SpaceCreateFn  createSp  = nullptr;
    SpaceDestroyFn destroySp = nullptr;
    SpaceSetLvlFn  setLvl    = nullptr;
    AddWinsFn      addWins   = nullptr;
    ShowSpacesFn   showSp    = nullptr;
    HideSpacesFn   hideSp    = nullptr;
    int            cid       = 0;
    uint64_t       spaceId   = 0;
    bool           inited    = false;
    bool           shown     = false;

    void ensureLoaded()
    {
        if (inited) return;
        inited = true;
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (!h) return;
        mainCid   = (MainCidFn)dlsym(h, "SLSMainConnectionID");
        createSp  = (SpaceCreateFn)dlsym(h, "SLSSpaceCreate");
        destroySp = (SpaceDestroyFn)dlsym(h, "SLSSpaceDestroy");
        setLvl    = (SpaceSetLvlFn)dlsym(h, "SLSSpaceSetAbsoluteLevel");
        addWins   = (AddWinsFn)dlsym(h, "SLSAddWindowsToSpaces");
        showSp    = (ShowSpacesFn)dlsym(h, "SLSShowSpaces");
        hideSp    = (HideSpacesFn)dlsym(h, "SLSHideSpaces");
        if (mainCid) cid = mainCid();
    }

    void attachAndShow(NSWindow *win)
    {
        ensureLoaded();
        if (!win || !cid || !createSp || !setLvl || !addWins || !showSp) return;
        const NSInteger wn = win.windowNumber;
        if (wn <= 0) return;
        if (!spaceId) {
            spaceId = createSp(cid, 1, NULL);
            if (spaceId) (void)setLvl(cid, spaceId, 400);
        }
        if (!spaceId) return;
        NSArray *wids = @[@((uint32_t)wn)];
        NSArray *sids = @[@(spaceId)];
        addWins(cid, (__bridge CFArrayRef)wids, (__bridge CFArrayRef)sids);
        showSp(cid, (__bridge CFArrayRef)sids);
        shown = true;
    }

    void hide()
    {
        if (!shown || !cid || !spaceId || !hideSp) return;
        NSArray *sids = @[@(spaceId)];
        hideSp(cid, (__bridge CFArrayRef)sids);
        shown = false;
    }

    void cleanup()
    {
        hide();
        if (cid && spaceId && destroySp) {
            destroySp(cid, spaceId);
        }
        spaceId = 0;
    }
};

/* --- Kernel BaldurVirtualKeyboard IOKit client --- */
class VkbClient {
public:
    ~VkbClient() { close(); }

    bool ensureOpen()
    {
        if (conn_ != IO_OBJECT_NULL) return true;
        CFMutableDictionaryRef match = IOServiceMatching("BaldurVirtualKeyboard");
        if (!match) return false;
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
        if (svc == IO_OBJECT_NULL) return false;
        io_connect_t c = IO_OBJECT_NULL;
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), kVkbOpenType, &c);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS) return false;
        conn_ = c;
        return true;
    }

    void close()
    {
        if (conn_ != IO_OBJECT_NULL) {
            IOServiceClose(conn_);
            conn_ = IO_OBJECT_NULL;
        }
    }

    bool getInfo(uint64_t out[4])
    {
        if (!ensureOpen()) return false;
        uint32_t cnt = 4;
        kern_return_t kr = IOConnectCallScalarMethod(conn_, kVkbSelInfo, nullptr, 0, out, &cnt);
        if (kr != KERN_SUCCESS) {
            close();
            return false;
        }
        return cnt >= 4;
    }

    bool tapKey(uint8_t modifiers, uint8_t usage, uint32_t holdMs = 15u)
    {
        if (!ensureOpen()) return false;
        const uint64_t in[3] = {modifiers, usage, holdMs};
        kern_return_t kr = IOConnectCallScalarMethod(conn_, kVkbSelTapKey, in, 3, nullptr, nullptr);
        if (kr != KERN_SUCCESS) {
            close();
            return false;
        }
        return true;
    }

    bool tapMedia(uint16_t usage, uint32_t holdMs = 20u)
    {
        if (!ensureOpen()) return false;
        const uint64_t in[2] = {usage, holdMs};
        kern_return_t kr = IOConnectCallScalarMethod(conn_, kVkbSelMedia, in, 2, nullptr, nullptr);
        if (kr != KERN_SUCCESS) {
            close();
            return false;
        }
        return true;
    }

    void releaseAll()
    {
        if (conn_ == IO_OBJECT_NULL) return;
        (void)IOConnectCallScalarMethod(conn_, kVkbSelRelease, nullptr, 0, nullptr, nullptr);
    }

private:
    io_connect_t conn_ = IO_OBJECT_NULL;
};

/* --- Modifier Sticky + Double-Tap Lock State Machine --- */
struct ModifierState {
    uint16_t armed = 0;
    uint16_t locked = 0;
    uint64_t lastTap[9] = {};

    static constexpr uint16_t kFnBit = 1u << 8;

    void tap(unsigned index, uint64_t now)
    {
        if (index >= 9) return;
        const uint16_t bit = (uint16_t)(1u << index);
        if (locked & bit) {
            locked &= ~bit;
            armed &= ~bit;
        } else if (armed & bit) {
            if (now >= lastTap[index] && (now - lastTap[index]) <= 320ULL) {
                locked |= bit;
            }
            armed &= ~bit;
        } else {
            armed |= bit;
        }
        lastTap[index] = now;
    }

    uint16_t active() const { return armed | locked; }
    uint8_t hidModifiers() const { return (uint8_t)(active() & 0xFFu); }
    bool shiftActive() const { return (active() & 0x22u) != 0; }
    bool fnActive() const { return (active() & kFnBit) != 0; }
    void consume() { armed = 0; }
    void clear() { *this = {}; }
};

static int modifierIndex(int usage)
{
    if (usage == 256) return 8;
    if (usage >= 224 && usage <= 231) return usage - 224;
    return -1;
}

static NSRect keyRectEx(NSRect bounds, int row, int col, BOOL showFnRow)
{
    CGFloat x = 0;
    for (int i = 0; i < col; ++i) x += kQuarter[row][i];
    if (row == 5 && col >= 10) x -= 4;
    const int totalRows  = showFnRow ? 6 : 5;
    const int visualRow  = showFnRow ? row : (row - 1);
    if (visualRow < 0) return NSZeroRect;
    const CGFloat width  = NSWidth(bounds) - 20;
    const CGFloat height = NSHeight(bounds) - 64;
    const CGFloat unitX  = width / 60.0;
    const CGFloat unitY  = height / (CGFloat)totalRows;
    CGFloat top = 50 + visualRow * unitY;
    CGFloat h   = unitY;
    if (row == 5 && col >= 8) {
        h = unitY * 0.5;
        if (col != 9) top += h;
    }
    return NSMakeRect(10 + x * unitX, top, kQuarter[row][col] * unitX, h);
}

static NSRect keyRect(NSRect bounds, int row, int col)
{
    return keyRectEx(bounds, row, col, YES);
}

static NSRect presetRect(int index) { return NSMakeRect(10 + index * 38, 8, 34, 30); }
static NSRect toolBtnRect(int index) { return NSMakeRect(170 + index * 58, 8, 52, 30); }
static NSRect dismissRect(NSRect bounds) { return NSMakeRect(NSWidth(bounds) - 82, 8, 72, 30); }

static bool isDarkAppearance(NSView *view)
{
    NSAppearance *app = view ? view.effectiveAppearance : NSApp.effectiveAppearance;
    NSAppearanceName best = [app bestMatchFromAppearancesWithNames:@[
        NSAppearanceNameDarkAqua, NSAppearanceNameAqua
    ]];
    return [best isEqualToString:NSAppearanceNameDarkAqua];
}

static bool isRepeatableUsage(int usage)
{
    return usage == 42 || usage == 0x4C || usage == 44 ||
           usage == 79 || usage == 80 || usage == 81 || usage == 82;
}

static void drawCentered(NSString *text, NSRect rect, NSColor *color, CGFloat size, NSFontWeight weight = NSFontWeightMedium)
{
    NSDictionary *style = @{
        NSFontAttributeName: [NSFont systemFontOfSize:size weight:weight],
        NSForegroundColorAttributeName: color
    };
    NSSize s = [text sizeWithAttributes:style];
    [text drawAtPoint:NSMakePoint(NSMidX(rect) - s.width / 2.0, NSMidY(rect) - s.height / 2.0)
       withAttributes:style];
}

/* --- Non-Activating Floating Panel --- */
@interface KeyboardPanel : NSPanel
@end
@implementation KeyboardPanel
- (BOOL)canBecomeKeyWindow  { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

/* --- Floating Summon Pill ("⌨ 键盘") --- */
@interface SummonPillView : NSView {
    NSPoint _downScreen;
    NSRect  _downFrame;
    BOOL    _dragged;
    BOOL    _pressed;
}
@property(nonatomic, copy) void (^tapHandler)(void);
@property(nonatomic, copy) void (^moveHandler)(NSRect, BOOL);
@end

@implementation SummonPillView
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return NO; }
- (BOOL)needsPanelToBecomeKey { return NO; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (void)drawRect:(NSRect)dirty
{
    (void)dirty;
    const bool dark = isDarkAppearance(self);
    NSRect r = NSInsetRect(self.bounds, 1.5, 1.5);
    NSColor *bg = _pressed
        ? [NSColor.controlAccentColor colorWithAlphaComponent:0.95]
        : (dark ? [NSColor colorWithSRGBRed:0.14 green:0.15 blue:0.18 alpha:0.94]
                : [NSColor colorWithSRGBRed:0.95 green:0.96 blue:0.98 alpha:0.95]);
    NSColor *fg = _pressed ? NSColor.whiteColor : (dark ? NSColor.whiteColor : NSColor.blackColor);
    NSColor *bd = dark ? [NSColor colorWithWhite:1.0 alpha:0.24] : [NSColor colorWithWhite:0.0 alpha:0.20];
    [bg setFill];
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:r xRadius:19 yRadius:19];
    [p fill];
    [bd setStroke];
    p.lineWidth = 1.2;
    [p stroke];
    drawCentered(@"⌨ 键盘", r, fg, 14, NSFontWeightSemibold);
}

- (void)mouseDown:(NSEvent *)event
{
    _downScreen = [self.window convertPointToScreen:event.locationInWindow];
    _downFrame  = self.window.frame;
    _dragged    = NO;
    _pressed    = YES;
    [self setNeedsDisplay:YES];
}

- (void)mouseDragged:(NSEvent *)event
{
    NSPoint cur = [self.window convertPointToScreen:event.locationInWindow];
    CGFloat dx = cur.x - _downScreen.x;
    CGFloat dy = cur.y - _downScreen.y;
    if (!_dragged && (fabs(dx) > 8.0 || fabs(dy) > 8.0)) {
        _dragged = YES;
        _pressed = NO;
        [self setNeedsDisplay:YES];
    }
    if (_dragged && self.moveHandler) {
        NSRect f = _downFrame;
        f.origin.x += dx;
        f.origin.y += dy;
        self.moveHandler(f, NO);
    }
}

- (void)mouseUp:(NSEvent *)event
{
    (void)event;
    _pressed = NO;
    [self setNeedsDisplay:YES];
    if (_dragged) {
        if (self.moveHandler) self.moveHandler(self.window.frame, YES);
    } else {
        if (self.tapHandler) self.tapHandler();
    }
    _dragged = NO;
}
@end

/* --- 79-Key Mac ANSI Keyboard View (High-Contrast Self-Drawn Deck, Zero NSVisualEffectView Blanking) --- */
@interface KeyboardView : NSView {
    ModifierState _mods;
    int _highlightRow;
    int _highlightCol;
    int _repeatRow;
    int _repeatCol;
    int _repeatUsage;
    uint16_t _repeatMods;
    NSTimer *_repeatDelayTimer;
    NSTimer *_repeatFireTimer;
    NSUInteger _flashGen;
    NSRect _dragInitFrame;
    NSPoint _dragInitScreen;
    NSInteger _dragMode; /* 0=none, 1=move */
    BOOL _capsVisual;
    BOOL _showFnRow;
}
@property(nonatomic, copy) void (^presetHandler)(NSInteger);
@property(nonatomic, copy) void (^dismissHandler)(void);
@property(nonatomic, copy) void (^geometryHandler)(NSRect, BOOL);
@property(nonatomic, copy) void (^keyHandler)(int row, int col, int usage, uint16_t mods);
@property(nonatomic, copy) void (^quickActionHandler)(NSInteger action); /* 0=Esc, 1=CN/EN, 2=Copy, 3=Paste */
- (void)clearState;
- (void)activatePoint:(NSPoint)localPt;
@end

@implementation KeyboardView

- (instancetype)initWithFrame:(NSRect)frame
{
    if ((self = [super initWithFrame:frame])) {
        _highlightRow = -1;
        _highlightCol = -1;
        _repeatRow = -1;
        _repeatCol = -1;
        _showFnRow = NO; /* 5 big comfortable rows by default; 1-tap F区 toggles 6-row mode */
        self.wantsLayer = YES;
        self.layer.cornerRadius = 18.0;
        self.layer.masksToBounds = YES;
    }
    return self;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return NO; }
- (BOOL)needsPanelToBecomeKey { return NO; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (void)setFrameSize:(NSSize)newSize
{
    [super setFrameSize:newSize];
    [self setNeedsDisplay:YES];
}

- (void)viewDidChangeEffectiveAppearance
{
    [super viewDidChangeEffectiveAppearance];
    [self setNeedsDisplay:YES];
}

- (void)stopRepeat
{
    if (_repeatDelayTimer) { [_repeatDelayTimer invalidate]; _repeatDelayTimer = nil; }
    if (_repeatFireTimer)  { [_repeatFireTimer invalidate];  _repeatFireTimer  = nil; }
    _repeatRow = -1;
    _repeatCol = -1;
}

- (void)clearState
{
    [self stopRepeat];
    _mods.clear();
    _highlightRow = -1;
    _highlightCol = -1;
    ++_flashGen;
    [self setNeedsDisplay:YES];
}

- (void)drawRect:(NSRect)dirty
{
    (void)dirty;
    const NSRect b = self.bounds;
    const bool dark = isDarkAppearance(self);

    /* Solid high-contrast rounded deck (no NSVisualEffectView backdrop Z-fighting!) */
    NSColor *deckBg = dark
        ? [NSColor colorWithSRGBRed:0.11 green:0.12 blue:0.14 alpha:0.96]
        : [NSColor colorWithSRGBRed:0.86 green:0.88 blue:0.91 alpha:0.97];
    NSColor *deckBorder = dark
        ? [NSColor colorWithWhite:1.0 alpha:0.18]
        : [NSColor colorWithWhite:0.0 alpha:0.16];
    NSColor *keyBg = dark
        ? [NSColor colorWithSRGBRed:0.27 green:0.28 blue:0.32 alpha:0.99]
        : [NSColor colorWithSRGBRed:1.00 green:1.00 blue:1.00 alpha:0.99];
    NSColor *modBg = dark
        ? [NSColor colorWithSRGBRed:0.18 green:0.19 blue:0.23 alpha:0.99]
        : [NSColor colorWithSRGBRed:0.75 green:0.78 blue:0.83 alpha:0.99];
    NSColor *keyBorder = dark
        ? [NSColor colorWithWhite:1.0 alpha:0.12]
        : [NSColor colorWithWhite:0.0 alpha:0.14];
    NSColor *fg = dark ? NSColor.whiteColor : [NSColor colorWithWhite:0.08 alpha:1.0];

    NSBezierPath *deckPath = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(b, 0.5, 0.5)
                                                             xRadius:18 yRadius:18];
    [deckBg setFill];
    [deckPath fill];
    [deckBorder setStroke];
    deckPath.lineWidth = 1.0;
    [deckPath stroke];

    /* Top chrome: size presets, quick tablet actions (Esc, F区, 中/英, 复制, 粘贴), drag grip, close */
    NSArray<NSString *> *presets = @[@"S", @"M", @"L", @"满"];
    for (int i = 0; i < 4; ++i) {
        NSRect p = presetRect(i);
        [modBg setFill];
        NSBezierPath *bp = [NSBezierPath bezierPathWithRoundedRect:p xRadius:8 yRadius:8];
        [bp fill];
        [keyBorder setStroke];
        bp.lineWidth = 0.75;
        [bp stroke];
        drawCentered(presets[i], p, fg, 12.5, NSFontWeightSemibold);
    }

    NSArray<NSString *> *tools = @[@"Esc", @"F区", @"中/英", @"复制", @"粘贴"];
    for (int i = 0; i < 5; ++i) {
        NSRect tr = toolBtnRect(i);
        if (NSMaxX(tr) > NSMinX(dismissRect(b)) - 12) break;
        const bool activeBtn = (i == 1 && _showFnRow);
        [(activeBtn ? NSColor.controlAccentColor : modBg) setFill];
        NSBezierPath *bp = [NSBezierPath bezierPathWithRoundedRect:tr xRadius:8 yRadius:8];
        [bp fill];
        [keyBorder setStroke];
        bp.lineWidth = 0.75;
        [bp stroke];
        drawCentered(tools[i], tr, activeBtn ? NSColor.whiteColor : fg, 12.5, NSFontWeightSemibold);
    }

    NSRect closeR = dismissRect(b);
    [[NSColor.systemRedColor colorWithAlphaComponent:0.90] setFill];
    [[NSBezierPath bezierPathWithRoundedRect:closeR xRadius:9 yRadius:9] fill];
    drawCentered(@"收起 ×", closeR, NSColor.whiteColor, 13, NSFontWeightSemibold);

    [deckBorder setFill];
    NSRectFillUsingOperation(NSMakeRect(10, 44, NSWidth(b) - 20, 1), NSCompositingOperationSourceOver);

    const bool shift = _mods.shiftActive();
    const bool fn    = _mods.fnActive();
    const int startRow = _showFnRow ? 0 : 1;

    for (int r = startRow; r < 6; ++r) {
        for (int c = 0; c < kRowCount[r]; ++c) {
            const int usage = kHidCode[r][c];
            const int midx  = modifierIndex(usage);
            NSRect cell = keyRectEx(b, r, c, _showFnRow);
            NSRect k = NSInsetRect(cell, 2.5, 2.5);
            if (NSWidth(k) <= 0 || NSHeight(k) <= 0) continue;

            const bool armed  = (midx >= 0) && ((_mods.active() & (1u << midx)) != 0);
            const bool locked = (midx >= 0) && ((_mods.locked & (1u << midx)) != 0);
            const bool hi     = (_highlightRow == r && _highlightCol == c);
            const bool capsOn = (usage == 57 && _capsVisual);
            const bool isSpec = (midx >= 0 || usage == 40 || usage == 42 || usage == 43 ||
                                 usage == 57 || usage == 0x29 || usage == 0x4C ||
                                 (r == 0 && c >= 1 && c <= 12) || (r == 5 && c >= 8));

            NSColor *fill = isSpec ? modBg : keyBg;
            NSColor *textColor = fg;
            if (armed || hi || capsOn) {
                fill = NSColor.controlAccentColor;
                textColor = NSColor.whiteColor;
            }

            [fill setFill];
            NSBezierPath *kp = [NSBezierPath bezierPathWithRoundedRect:k xRadius:9 yRadius:9];
            [kp fill];
            [keyBorder setStroke];
            kp.lineWidth = 0.85;
            [kp stroke];

            const char *raw = (r == 0 && fn) ? kFnRow0Labels[c]
                            : (shift || (_capsVisual && r >= 2 && r <= 4 && kBaseLabels[r][c][0] >= 'a' && kBaseLabels[r][c][0] <= 'z'))
                                ? kShiftLabels[r][c]
                                : kBaseLabels[r][c];
            NSString *legend = [NSString stringWithUTF8String:raw];
            if (locked) legend = [legend stringByAppendingString:@"•"];

            CGFloat fs = std::clamp<CGFloat>(NSHeight(k) * 0.36, 12, 22);
            if (legend.length > 3) fs = std::min<CGFloat>(fs, 14.0);
            drawCentered(legend, k, textColor, fs, NSFontWeightMedium);
        }
    }
}

- (void)startRepeatForRow:(int)r col:(int)c usage:(int)usage mods:(uint16_t)mods
{
    [self stopRepeat];
    if (!isRepeatableUsage(usage)) return;
    _repeatRow = r;
    _repeatCol = c;
    _repeatUsage = usage;
    _repeatMods = mods;
    __weak KeyboardView *weakSelf = self;
    _repeatDelayTimer = [NSTimer scheduledTimerWithTimeInterval:0.35 repeats:NO block:^(NSTimer * _Nonnull t) {
        (void)t;
        KeyboardView *strongSelf = weakSelf;
        if (!strongSelf || strongSelf->_repeatRow != r || strongSelf->_repeatCol != c) return;
        strongSelf->_repeatFireTimer = [NSTimer scheduledTimerWithTimeInterval:0.065 repeats:YES block:^(NSTimer * _Nonnull t2) {
            (void)t2;
            KeyboardView *s2 = weakSelf;
            if (!s2 || s2->_repeatRow != r || s2->_repeatCol != c) return;
            if (s2.keyHandler) s2.keyHandler(r, c, s2->_repeatUsage, s2->_repeatMods);
        }];
    }];
}

- (void)activatePoint:(NSPoint)p
{
    for (int i = 0; i < 4; ++i) {
        if (NSPointInRect(p, presetRect(i))) {
            if (self.presetHandler) self.presetHandler(i);
            return;
        }
    }
    if (NSPointInRect(p, NSInsetRect(dismissRect(self.bounds), -6, -6))) {
        if (self.dismissHandler) self.dismissHandler();
        return;
    }
    for (int i = 0; i < 5; ++i) {
        NSRect tr = toolBtnRect(i);
        if (NSMaxX(tr) > NSMinX(dismissRect(self.bounds)) - 12) break;
        if (NSPointInRect(p, tr)) {
            if (i == 1) {
                _showFnRow = !_showFnRow;
                [self setNeedsDisplay:YES];
            } else if (self.quickActionHandler) {
                const NSInteger act = (i == 0) ? 0 : (i - 1); /* 0=Esc, 1=CN/EN, 2=Copy, 3=Paste */
                self.quickActionHandler(act);
            }
            return;
        }
    }
    const int startRow = _showFnRow ? 0 : 1;
    for (int r = startRow; r < 6; ++r) {
        for (int c = 0; c < kRowCount[r]; ++c) {
            if (!NSPointInRect(p, keyRectEx(self.bounds, r, c, _showFnRow))) continue;
            const int usage = kHidCode[r][c];
            const int midx = modifierIndex(usage);
            if (midx >= 0) {
                _mods.tap((unsigned)midx, uptimeMs());
                [self setNeedsDisplay:YES];
                return;
            }
            if (usage == 57) {
                _capsVisual = !_capsVisual;
            }
            const uint16_t activeMods = _mods.active();
            if (self.keyHandler) {
                self.keyHandler(r, c, usage, activeMods);
            }
            _mods.consume();
            _highlightRow = r;
            _highlightCol = c;
            ++_flashGen;
            [self setNeedsDisplay:YES];
            [self startRepeatForRow:r col:c usage:usage mods:activeMods];
            return;
        }
    }
}

- (void)mouseDown:(NSEvent *)event
{
    NSPoint p = [self convertPoint:event.locationInWindow fromView:nil];
    _dragMode = 0;
    if (NSPointInRect(p, NSInsetRect(dismissRect(self.bounds), -6, -6))) {
        if (self.dismissHandler) self.dismissHandler();
        return;
    }
    for (int i = 0; i < 4; ++i) {
        if (NSPointInRect(p, presetRect(i))) {
            if (self.presetHandler) self.presetHandler(i);
            return;
        }
    }
    for (int i = 0; i < 5; ++i) {
        NSRect tr = toolBtnRect(i);
        if (NSMaxX(tr) > NSMinX(dismissRect(self.bounds)) - 12) break;
        if (NSPointInRect(p, tr)) {
            [self activatePoint:p];
            return;
        }
    }
    if (p.y < 44) {
        _dragMode = 1;
        _dragInitFrame = self.window.frame;
        _dragInitScreen = [self.window convertPointToScreen:event.locationInWindow];
        return;
    }
    [self activatePoint:p];
}

- (void)mouseDragged:(NSEvent *)event
{
    if (!_dragMode) return;
    NSPoint cur = [self.window convertPointToScreen:event.locationInWindow];
    const CGFloat dx = cur.x - _dragInitScreen.x;
    const CGFloat dy = cur.y - _dragInitScreen.y;
    NSRect f = _dragInitFrame;
    f.origin.x += dx;
    f.origin.y += dy;
    if (self.geometryHandler) self.geometryHandler(f, NO);
}

- (void)mouseUp:(NSEvent *)event
{
    (void)event;
    [self stopRepeat];
    if (_highlightRow >= 0) {
        const NSUInteger ticket = ++_flashGen;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 70 * NSEC_PER_MSEC),
                       dispatch_get_main_queue(), ^{
                           if (self->_flashGen == ticket) {
                               self->_highlightRow = -1;
                               self->_highlightCol = -1;
                               [self setNeedsDisplay:YES];
                           }
                       });
    }
    if (_dragMode && self.geometryHandler) {
        self.geometryHandler(self.window.frame, YES);
    }
    _dragMode = 0;
}

@end

/* --- Main Controller (Pure Manual Summon, Zero Auto-Popup) --- */
@interface KeyboardController : NSObject <NSApplicationDelegate, NSMenuDelegate> {
    KeyboardPanel  *_panel;
    KeyboardView   *_view;
    KeyboardPanel  *_pillPanel;
    SummonPillView *_pillView;
    NSStatusItem   *_status;
    NSMenuItem     *_toggleItem;
    NSMenuItem     *_pillDesktopItem;
    NSMenuItem     *_stateItem;
    dispatch_queue_t _hidQueue;
    NSTimer *_lockWatchTimer;
    VkbClient _vkb;
    SkyLightLockSpace _lockSpace;

    BOOL _showDesktopPill;
    BOOL _preview;
    BOOL _asleep;
    BOOL _vkbReady;
    BOOL _lastLocked;
}
@end

@implementation KeyboardController

- (NSScreen *)screen { return builtinScreen(); }

- (NSString *)frameKey
{
    NSScreen *s = [self screen];
    return (s && NSWidth(s.frame) >= NSHeight(s.frame)) ? @"FrameLandscape" : @"FramePortrait";
}

- (NSRect)constrain:(NSRect)r
{
    NSScreen *s = [self screen];
    if (!s) return NSZeroRect;
    NSRect b = NSInsetRect(s.visibleFrame, 8, 8);
    if (NSWidth(b) <= 0 || NSHeight(b) <= 0) b = NSInsetRect(s.frame, 8, 8);
    const CGFloat maxW = NSWidth(b);
    const CGFloat maxH = NSHeight(b) * 0.72;
    r.size.width  = std::clamp<CGFloat>(r.size.width,  std::min<CGFloat>(600, maxW), maxW);
    r.size.height = std::clamp<CGFloat>(r.size.height, std::min<CGFloat>(250, maxH), maxH);
    r.origin.x    = std::clamp<CGFloat>(r.origin.x, NSMinX(b), NSMaxX(b) - NSWidth(r));
    r.origin.y    = std::clamp<CGFloat>(r.origin.y, NSMinY(b), NSMaxY(b) - NSHeight(r));
    return r;
}

- (NSRect)constrainPill:(NSRect)r
{
    NSScreen *s = [self screen];
    if (!s) return r;
    NSRect b = NSInsetRect(s.frame, 10, 10);
    r.size = NSMakeSize(96, 40);
    r.origin.x = std::clamp<CGFloat>(r.origin.x, NSMinX(b), NSMaxX(b) - NSWidth(r));
    r.origin.y = std::clamp<CGFloat>(r.origin.y, NSMinY(b), NSMaxY(b) - NSHeight(r));
    return r;
}

- (void)applyFrame:(NSRect)r save:(BOOL)save
{
    NSRect f = [self constrain:r];
    if (NSIsEmptyRect(f)) return;
    [_panel setFrame:f display:YES];
    if (save && [self screen]) {
        NSRect b = [self screen].visibleFrame;
        if (NSWidth(b) > 0 && NSHeight(b) > 0) {
            NSArray *v = @[
                @((NSMinX(f) - NSMinX(b)) / NSWidth(b)),
                @((NSMinY(f) - NSMinY(b)) / NSHeight(b)),
                @(NSWidth(f) / NSWidth(b)),
                @(NSHeight(f) / NSHeight(b))
            ];
            [NSUserDefaults.standardUserDefaults setObject:v forKey:[self frameKey]];
        }
    }
}

- (void)applyPillFrame:(NSRect)r save:(BOOL)save
{
    NSRect f = [self constrainPill:r];
    [_pillPanel setFrame:f display:YES];
    if (save && [self screen]) {
        NSRect b = [self screen].frame;
        if (NSWidth(b) > 0 && NSHeight(b) > 0) {
            NSArray *v = @[
                @((NSMinX(f) - NSMinX(b)) / NSWidth(b)),
                @((NSMinY(f) - NSMinY(b)) / NSHeight(b))
            ];
            [NSUserDefaults.standardUserDefaults setObject:v forKey:@"PillOrigin"];
        }
    }
}

- (void)restorePillFrame
{
    NSScreen *s = [self screen];
    if (!s) return;
    NSRect b = s.frame;
    NSArray *v = [NSUserDefaults.standardUserDefaults arrayForKey:@"PillOrigin"];
    NSRect f;
    if (v.count == 2) {
        f = NSMakeRect(NSMinX(b) + [v[0] doubleValue] * NSWidth(b),
                       NSMinY(b) + [v[1] doubleValue] * NSHeight(b),
                       96, 40);
    } else {
        /* Default bottom-right corner, well away from password field and Dock center */
        f = NSMakeRect(NSMaxX(b) - 116, NSMinY(b) + 24, 96, 40);
    }
    [self applyPillFrame:f save:NO];
}

- (void)preset:(NSInteger)index
{
    NSScreen *s = [self screen];
    if (!s || index < 0 || index > 3) return;
    const CGFloat fracs[] = {0.62, 0.76, 0.90, 1.0};
    NSRect b = s.visibleFrame;
    if (NSWidth(b) <= 0) b = s.frame;
    CGFloat w = NSWidth(b) * fracs[index];
    if (index == 3) w -= 16;
    CGFloat h = w * 0.37;
    NSRect r = NSMakeRect(NSMidX(b) - w / 2.0, NSMinY(b) + 12, w, h);
    [self applyFrame:r save:YES];
}

- (void)restoreFrame
{
    NSScreen *s = [self screen];
    if (!s) return;
    NSArray *v = [NSUserDefaults.standardUserDefaults arrayForKey:[self frameKey]];
    if (v.count != 4) {
        [self preset:1];
        return;
    }
    NSRect b = s.visibleFrame;
    if (NSWidth(b) <= 0) b = s.frame;
    NSRect f = NSMakeRect(NSMinX(b) + [v[0] doubleValue] * NSWidth(b),
                          NSMinY(b) + [v[1] doubleValue] * NSHeight(b),
                          [v[2] doubleValue] * NSWidth(b),
                          [v[3] doubleValue] * NSHeight(b));
    [self applyFrame:f save:NO];
}

- (void)syncPillVisibility
{
    if (_asleep || ![self screen]) {
        [_pillPanel orderOut:nil];
        return;
    }
    const bool locked = isScreenLockedOrLogin();
    const bool wantPill = (!_panel.visible) && (locked || _showDesktopPill);
    if (wantPill) {
        _pillPanel.level = locked ? (CGShieldingWindowLevel() + 1) : (NSFloatingWindowLevel + 1);
        [_pillPanel orderFrontRegardless];
        if (locked) {
            _lockSpace.attachAndShow(_pillPanel);
        } else if (!_panel.visible) {
            _lockSpace.hide();
        }
    } else {
        [_pillPanel orderOut:nil];
        if (!locked && !_panel.visible) {
            _lockSpace.hide();
        }
    }
}

- (void)showPanel
{
    if (![self screen]) return;
    const bool locked = isScreenLockedOrLogin();
    [_pillPanel orderOut:nil];
    _panel.level = locked ? (CGShieldingWindowLevel() + 1) : (NSFloatingWindowLevel + 1);
    [_view setNeedsDisplay:YES];
    [_panel orderFrontRegardless];
    if (locked) {
        _lockSpace.attachAndShow(_panel);
    } else {
        _lockSpace.hide();
    }
    [self refreshStatusItems];
}

- (void)hidePanel
{
    [_view clearState];
    [_panel orderOut:nil];
    dispatch_async(_hidQueue, ^{ self->_vkb.releaseAll(); });
    [self syncPillVisibility];
    [self refreshStatusItems];
}

- (void)togglePanelAction:(id)sender
{
    (void)sender;
    if (_panel.visible) [self hidePanel];
    else [self showPanel];
}

- (void)toggleDesktopPillAction:(id)sender
{
    (void)sender;
    _showDesktopPill = !_showDesktopPill;
    [NSUserDefaults.standardUserDefaults setBool:_showDesktopPill forKey:@"ShowDesktopPill"];
    [self syncPillVisibility];
    [self refreshStatusItems];
}

- (void)presetMenuAction:(NSMenuItem *)sender
{
    [self preset:sender.tag];
    [self showPanel];
}

- (void)refreshStatusItems
{
    if (_toggleItem) {
        _toggleItem.title = _panel.visible ? @"隐藏虚拟键盘" : @"召唤虚拟键盘";
    }
    if (_pillDesktopItem) {
        _pillDesktopItem.state = _showDesktopPill ? NSControlStateValueOn : NSControlStateValueOff;
    }
    if (_stateItem) {
        _stateItem.title = _vkbReady ? @"内核 HID 键盘: 已就绪（纯手动召唤）" : @"内核 HID 键盘: 连接中...";
    }
}

- (void)menuWillOpen:(NSMenu *)menu
{
    (void)menu;
    [self refreshStatusItems];
}

- (void)handleKeyRow:(int)r col:(int)c usage:(int)usage mods:(uint16_t)activeMods
{
    const bool fn = (activeMods & ModifierState::kFnBit) != 0;
    const uint8_t hidMods = (uint8_t)(activeMods & 0xFFu);

    if (fn && r == 0 && c >= 1 && c <= 12 && kFnRow0Media[c] != 0) {
        const uint16_t mediaUsage = kFnRow0Media[c];
        dispatch_async(_hidQueue, ^{ (void)self->_vkb.tapMedia(mediaUsage, 20u); });
        return;
    }

    int effectiveUsage = usage;
    if (fn) {
        if (usage == 42) effectiveUsage = 0x4C;
        else if (usage == 80) effectiveUsage = 0x4A;
        else if (usage == 79) effectiveUsage = 0x4D;
        else if (usage == 82) effectiveUsage = 0x4B;
        else if (usage == 81) effectiveUsage = 0x4E;
    }
    if (effectiveUsage <= 0 || effectiveUsage > 0x65) return;

    const uint8_t u8 = (uint8_t)effectiveUsage;
    dispatch_async(_hidQueue, ^{
        (void)self->_vkb.tapKey(hidMods, u8, 15u);
    });
}

- (void)handleQuickAction:(NSInteger)act
{
    uint8_t mods = 0;
    uint8_t usage = 0;
    if (act == 0) { mods = 0x00u; usage = 0x29u; }      /* Esc */
    else if (act == 1) { mods = 0x01u; usage = 0x2Cu; } /* Ctrl+Space (CN/EN input source toggle) */
    else if (act == 2) { mods = 0x08u; usage = 0x06u; } /* Cmd+C */
    else if (act == 3) { mods = 0x08u; usage = 0x19u; } /* Cmd+V */
    if (!usage) return;
    dispatch_async(_hidQueue, ^{
        (void)self->_vkb.tapKey(mods, usage, 18u);
    });
}

- (void)pollLockState
{
    if (_asleep) return;
    const bool locked = isScreenLockedOrLogin();
    if (locked != _lastLocked) {
        _lastLocked = locked;
        if (!locked) {
            /* Automatically dismiss lock-screen keyboard once unlocked! */
            [self hidePanel];
        } else {
            [self syncPillVisibility];
        }
    } else if (locked && !_panel.visible && !_pillPanel.visible) {
        [self syncPillVisibility];
    }
}

- (void)startLockWatchTimer
{
    if (_lockWatchTimer) return;
    _lockWatchTimer = [NSTimer scheduledTimerWithTimeInterval:0.5
                                                       target:self
                                                     selector:@selector(pollLockState)
                                                     userInfo:nil
                                                      repeats:YES];
    _lockWatchTimer.tolerance = 0.2;
}

- (void)stopLockWatchTimer
{
    if (_lockWatchTimer) {
        [_lockWatchTimer invalidate];
        _lockWatchTimer = nil;
    }
}

- (void)onSleep:(NSNotification *)n
{
    (void)n;
    _asleep = YES;
    [self stopLockWatchTimer];
    [_pillPanel orderOut:nil];
    [self hidePanel];
}

- (void)onWake:(NSNotification *)n
{
    (void)n;
    _asleep = NO;
    [self startLockWatchTimer];
    [self restoreFrame];
    [self restorePillFrame];
    [self syncPillVisibility];
}

- (void)onScreenLocked:(NSNotification *)n
{
    (void)n;
    if (CGDisplayIsAsleep(CGMainDisplayID())) {
        _asleep = YES;
        [self stopLockWatchTimer];
        return;
    }
    _asleep = NO;
    _lastLocked = YES;
    [self startLockWatchTimer];
    [self syncPillVisibility];
}
- (void)onScreenUnlocked:(NSNotification *)n
{
    (void)n;
    _asleep = NO;
    _lastLocked = NO;
    [self hidePanel];
    [self restoreFrame];
    [self restorePillFrame];
}
- (void)onScreenChange:(NSNotification *)n
{
    (void)n;
    [self restoreFrame];
    [self restorePillFrame];
    [self syncPillVisibility];
}

- (void)applicationDidFinishLaunching:(NSNotification *)n
{
    (void)n;
    NSArray<NSString *> *args = NSProcessInfo.processInfo.arguments;
    _preview = [args containsObject:@"--preview"];

    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    [defaults registerDefaults:@{@"ShowDesktopPill": @YES}];
    _showDesktopPill = [defaults boolForKey:@"ShowDesktopPill"];
    _lastLocked = isScreenLockedOrLogin();

    _hidQueue = dispatch_queue_create("org.unixnu.baldur.vkb.hid", DISPATCH_QUEUE_SERIAL);

    /* Main 79-key keyboard panel */
    _panel = [[KeyboardPanel alloc]
        initWithContentRect:NSMakeRect(0, 0, 1100, 405)
                  styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                    backing:NSBackingStoreBuffered
                      defer:NO];
    _panel.releasedWhenClosed = NO;
    _panel.opaque = NO;
    _panel.backgroundColor = NSColor.clearColor;
    _panel.hasShadow = YES;
    _panel.hidesOnDeactivate = NO;
    _panel.ignoresMouseEvents = NO;
    _panel.becomesKeyOnlyIfNeeded = YES;
    _panel.canBecomeVisibleWithoutLogin = YES;
    _panel.collectionBehavior =
        NSWindowCollectionBehaviorCanJoinAllSpaces |
        NSWindowCollectionBehaviorFullScreenAuxiliary |
        NSWindowCollectionBehaviorIgnoresCycle;

    /* Direct layer-backed KeyboardView as contentView (ZERO NSVisualEffectView backdrop blanking!) */
    _view = [[KeyboardView alloc] initWithFrame:_panel.contentView.bounds];
    _view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    _panel.contentView = _view;

    __weak KeyboardController *weakSelf = self;
    _view.presetHandler      = ^(NSInteger idx) { [weakSelf preset:idx]; };
    _view.dismissHandler     = ^{ [weakSelf hidePanel]; };
    _view.geometryHandler    = ^(NSRect r, BOOL save) { [weakSelf applyFrame:r save:save]; };
    _view.keyHandler         = ^(int r, int c, int u, uint16_t m) {
        [weakSelf handleKeyRow:r col:c usage:u mods:m];
    };
    _view.quickActionHandler = ^(NSInteger act) { [weakSelf handleQuickAction:act]; };

    /* Floating summon pill ("⌨ 键盘") */
    _pillPanel = [[KeyboardPanel alloc]
        initWithContentRect:NSMakeRect(0, 0, 96, 40)
                  styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                    backing:NSBackingStoreBuffered
                      defer:NO];
    _pillPanel.releasedWhenClosed = NO;
    _pillPanel.opaque = NO;
    _pillPanel.backgroundColor = NSColor.clearColor;
    _pillPanel.hasShadow = YES;
    _pillPanel.hidesOnDeactivate = NO;
    _pillPanel.ignoresMouseEvents = NO;
    _pillPanel.becomesKeyOnlyIfNeeded = YES;
    _pillPanel.canBecomeVisibleWithoutLogin = YES;
    _pillPanel.collectionBehavior =
        NSWindowCollectionBehaviorCanJoinAllSpaces |
        NSWindowCollectionBehaviorFullScreenAuxiliary |
        NSWindowCollectionBehaviorIgnoresCycle;

    _pillView = [[SummonPillView alloc] initWithFrame:NSMakeRect(0, 0, 96, 40)];
    _pillView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    _pillView.tapHandler  = ^{ [weakSelf showPanel]; };
    _pillView.moveHandler = ^(NSRect r, BOOL save) { [weakSelf applyPillFrame:r save:save]; };
    _pillPanel.contentView = _pillView;

    [self restoreFrame];
    [self restorePillFrame];

    dispatch_async(_hidQueue, ^{
        uint64_t info[4] = {};
        const bool ok = self->_vkb.getInfo(info);
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_vkbReady = ok ? YES : NO;
            [self refreshStatusItems];
        });
    });

    if (getuid() != 0) {
        _status = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
        NSImage *img = [NSImage imageWithSystemSymbolName:@"keyboard" accessibilityDescription:@"Baldur Touch Keyboard"];
        if (img) _status.button.image = img;
        else _status.button.title = @"⌨";

        NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Baldur Touch Keyboard"];
        menu.delegate = self;

        _toggleItem = [menu addItemWithTitle:@"召唤虚拟键盘" action:@selector(togglePanelAction:) keyEquivalent:@""];
        _toggleItem.target = self;

        _pillDesktopItem = [menu addItemWithTitle:@"桌面显示悬浮召唤按钮（锁屏常驻）" action:@selector(toggleDesktopPillAction:) keyEquivalent:@""];
        _pillDesktopItem.target = self;
        _pillDesktopItem.state = _showDesktopPill ? NSControlStateValueOn : NSControlStateValueOff;

        _stateItem = [menu addItemWithTitle:@"内核 HID 键盘: 检测中..." action:nil keyEquivalent:@""];
        _stateItem.enabled = NO;

        [menu addItem:NSMenuItem.separatorItem];
        NSArray<NSString *> *pTitles = @[@"尺寸: 小 (S)", @"尺寸: 中 (M)", @"尺寸: 大 (L)", @"尺寸: 满宽 (Full)"];
        for (NSInteger i = 0; i < 4; ++i) {
            NSMenuItem *pi = [menu addItemWithTitle:pTitles[i] action:@selector(presetMenuAction:) keyEquivalent:@""];
            pi.target = self;
            pi.tag = i;
        }

        [menu addItem:NSMenuItem.separatorItem];
        [menu addItemWithTitle:@"退出 BaldurTouchKeyboard" action:@selector(terminate:) keyEquivalent:@""];
        _status.menu = menu;
    }

    NSNotificationCenter *ws = NSWorkspace.sharedWorkspace.notificationCenter;
    [ws addObserver:self selector:@selector(onSleep:) name:NSWorkspaceWillSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onSleep:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onWake:)  name:NSWorkspaceDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onWake:)  name:NSWorkspaceScreensDidWakeNotification object:nil];
    NSDistributedNotificationCenter *dc = NSDistributedNotificationCenter.defaultCenter;
    [dc addObserver:self selector:@selector(onScreenLocked:)   name:@"com.apple.screenIsLocked" object:nil];
    [dc addObserver:self selector:@selector(onScreenUnlocked:) name:@"com.apple.screenIsUnlocked" object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(onScreenChange:)
                                               name:NSApplicationDidChangeScreenParametersNotification object:nil];

    /* 2 Hz lightweight lock-state watcher only while display is awake. */
    [self startLockWatchTimer];

    if (_preview) [self showPanel];
    else [self syncPillVisibility];
}

- (void)applicationWillTerminate:(NSNotification *)n
{
    (void)n;
    [_lockWatchTimer invalidate];
    [_pillPanel orderOut:nil];
    [self hidePanel];
    _lockSpace.cleanup();
    _vkb.close();
}

@end

static int runSelfTest(bool testVkb)
{
    bool used[257] = {};
    int total = 0;
    const NSRect bounds = NSMakeRect(0, 0, 1220, 422);
    for (int r = 0; r < 6; ++r) {
        int q = 0;
        for (int c = 0; c < kRowCount[r]; ++c) {
            const int u = kHidCode[r][c];
            if (u < 0 || u > 256 || used[u]) return 2;
            used[u] = true;
            q += kQuarter[r][c];
            ++total;
            NSRect a = keyRect(bounds, r, c);
            if (NSIsEmptyRect(a)) return 3;
            for (int j = 0; j < c; ++j) {
                if (NSIntersectsRect(a, keyRect(bounds, r, j))) return 4;
            }
        }
        if (r == 5) q -= 4;
        if (q != 60) return 5;
    }
    if (total != 79) return 6;

    ModifierState m;
    m.tap(3, 1000);
    if (m.active() != 8) return 7;
    m.consume();
    if (m.active() != 0) return 8;
    m.tap(3, 2000);
    m.tap(3, 2200);
    if (m.locked != 8) return 9;
    m.consume();
    if (m.active() != 8) return 10;
    m.tap(3, 2400);
    if (m.active() != 0) return 11;

    printf("PASS: 79 keys, non-overlapping inverted-T geometry, sticky+locked modifiers\n");
    if (testVkb) {
        VkbClient c;
        uint64_t info[4] = {};
        if (!c.getInfo(info)) {
            printf("VKB_FAIL: BaldurVirtualKeyboard service unavailable\n");
            return 20;
        }
        printf("PASS: VKB kernel service kbd=%llu media=%llu keys_sent=%llu tap_seq=%llu\n",
               (unsigned long long)info[0], (unsigned long long)info[1],
               (unsigned long long)info[2], (unsigned long long)info[3]);
    }
    return 0;
}

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc > 1 && strcmp(argv[1], "--self-test") == 0) {
            return runSelfTest(false);
        }
        if (argc > 1 && strcmp(argv[1], "--test-vkb") == 0) {
            return runSelfTest(true);
        }
        NSApplication *app = NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        KeyboardController *ctrl = [[KeyboardController alloc] init];
        app.delegate = ctrl;
        [app run];
        (void)ctrl;
    }
    return 0;
}
