/* macOS status item, application menu and close-to-tray integration. */
#import <AppKit/AppKit.h>
#include "tray.h"

static int events, close_to_tray, use_chinese, icon_available;
static NSWindow *tray_window;
static id original_window_delegate;
static id previous_app_delegate;

@class XTunTrayController;

@interface XTunWindowDelegateProxy : NSObject <NSWindowDelegate>
@property(nonatomic, strong) id original;
@end

@implementation XTunWindowDelegateProxy
- (BOOL)windowShouldClose:(NSWindow *)sender {
    if (close_to_tray && icon_available) {
        [sender orderOut:nil];
        return NO;
    }
    return YES;
}
- (void)windowWillClose:(NSNotification *)notification {
    if ([self.original respondsToSelector:@selector(windowWillClose:)])
        [self.original windowWillClose:notification];
}
- (void)windowDidResize:(NSNotification *)notification {
    if ([self.original respondsToSelector:@selector(windowDidResize:)])
        [self.original windowDidResize:notification];
}
- (BOOL)respondsToSelector:(SEL)selector {
    return [super respondsToSelector:selector] || [self.original respondsToSelector:selector];
}
- (id)forwardingTargetForSelector:(SEL)selector {
    if ([self.original respondsToSelector:selector]) return self.original;
    return [super forwardingTargetForSelector:selector];
}
@end

@interface XTunTrayController : NSObject <NSApplicationDelegate>
@property(nonatomic, strong) NSStatusItem *statusItem;
@property(nonatomic, strong) XTunWindowDelegateProxy *proxy;
@property(nonatomic, strong) NSMenu *trayMenu;
@end

static XTunTrayController *controller;

@implementation XTunTrayController

+ (NSImage *)appIconImage {
    return [NSImage imageWithSize:NSMakeSize(128, 128) flipped:NO drawingHandler:^BOOL(NSRect bounds) {
        (void)bounds;
        NSBezierPath *background = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(8, 8, 112, 112)
            xRadius:24 yRadius:24];
        [[NSColor colorWithSRGBRed:12.0 / 255.0 green:105.0 / 255.0 blue:97.0 / 255.0 alpha:1] setFill];
        [background fill];
        [[NSColor colorWithSRGBRed:248.0 / 255.0 green:250.0 / 255.0 blue:250.0 / 255.0 alpha:1] setStroke];
        NSBezierPath *mark = [NSBezierPath bezierPath];
        mark.lineWidth = 12;
        mark.lineCapStyle = NSLineCapStyleRound;
        [mark moveToPoint:NSMakePoint(40, 40)];
        [mark lineToPoint:NSMakePoint(88, 88)];
        [mark moveToPoint:NSMakePoint(88, 40)];
        [mark lineToPoint:NSMakePoint(40, 88)];
        [mark stroke];
        return YES;
    }];
}

+ (NSImage *)statusImage {
    NSImage *image = [NSImage imageWithSize:NSMakeSize(18, 18) flipped:NO drawingHandler:^BOOL(NSRect bounds) {
        (void)bounds;
        NSBezierPath *frame = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(2.5, 2.5, 13, 13)
            xRadius:4 yRadius:4];
        frame.lineWidth = 1.5;
        [[NSColor blackColor] setStroke];
        [frame stroke];
        NSBezierPath *mark = [NSBezierPath bezierPath];
        mark.lineWidth = 1.8;
        mark.lineCapStyle = NSLineCapStyleRound;
        [mark moveToPoint:NSMakePoint(6, 6)];
        [mark lineToPoint:NSMakePoint(12, 12)];
        [mark moveToPoint:NSMakePoint(12, 6)];
        [mark lineToPoint:NSMakePoint(6, 12)];
        [mark stroke];
        return YES;
    }];
    image.template = YES;
    return image;
}

- (NSMenuItem *)menuItem:(NSString *)title action:(SEL)action key:(NSString *)key target:(id)target {
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:key];
    item.target = target;
    return item;
}

- (void)installMainMenu {
    NSString *hide = use_chinese ? @"隐藏 XTun" : @"Hide XTun";
    NSString *hideOthers = use_chinese ? @"隐藏其他" : @"Hide Others";
    NSString *showAll = use_chinese ? @"全部显示" : @"Show All";
    NSString *quit = use_chinese ? @"退出 XTun" : @"Quit XTun";

    NSMenu *mainMenu = [[NSMenu alloc] initWithTitle:@"Main"];
    NSMenuItem *appItem = [[NSMenuItem alloc] initWithTitle:@"XTun" action:nil keyEquivalent:@""];
    [mainMenu addItem:appItem];
    NSMenu *appMenu = [[NSMenu alloc] initWithTitle:@"XTun"];
    NSMenuItem *hideItem = [self menuItem:hide action:@selector(hide:) key:@"h" target:NSApp];
    [appMenu addItem:hideItem];
    NSMenuItem *hideOthersItem = [self menuItem:hideOthers action:@selector(hideOtherApplications:)
        key:@"h" target:NSApp];
    hideOthersItem.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagOption;
    [appMenu addItem:hideOthersItem];
    [appMenu addItem:[self menuItem:showAll action:@selector(unhideAllApplications:) key:@"" target:NSApp]];
    [appMenu addItem:NSMenuItem.separatorItem];
    [appMenu addItem:[self menuItem:quit action:@selector(exitAction:) key:@"q" target:self]];
    appItem.submenu = appMenu;

    NSMenuItem *editItem = [[NSMenuItem alloc] initWithTitle:(use_chinese ? @"编辑" : @"Edit")
        action:nil keyEquivalent:@""];
    [mainMenu addItem:editItem];
    NSMenu *editMenu = [[NSMenu alloc] initWithTitle:(use_chinese ? @"编辑" : @"Edit")];
    [editMenu addItemWithTitle:(use_chinese ? @"撤销" : @"Undo") action:@selector(undo:) keyEquivalent:@"z"];
    NSMenuItem *redo = [editMenu addItemWithTitle:(use_chinese ? @"重做" : @"Redo")
        action:@selector(redo:) keyEquivalent:@"z"];
    redo.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagShift;
    [editMenu addItem:NSMenuItem.separatorItem];
    [editMenu addItemWithTitle:(use_chinese ? @"剪切" : @"Cut") action:@selector(cut:) keyEquivalent:@"x"];
    [editMenu addItemWithTitle:(use_chinese ? @"复制" : @"Copy") action:@selector(copy:) keyEquivalent:@"c"];
    [editMenu addItemWithTitle:(use_chinese ? @"粘贴" : @"Paste") action:@selector(paste:) keyEquivalent:@"v"];
    [editMenu addItemWithTitle:(use_chinese ? @"全选" : @"Select All") action:@selector(selectAll:) keyEquivalent:@"a"];
    editItem.submenu = editMenu;

    NSMenuItem *windowItem = [[NSMenuItem alloc] initWithTitle:(use_chinese ? @"窗口" : @"Window")
        action:nil keyEquivalent:@""];
    [mainMenu addItem:windowItem];
    NSMenu *windowMenu = [[NSMenu alloc] initWithTitle:(use_chinese ? @"窗口" : @"Window")];
    [windowMenu addItemWithTitle:(use_chinese ? @"最小化" : @"Minimize")
        action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [windowMenu addItemWithTitle:(use_chinese ? @"缩放" : @"Zoom")
        action:@selector(performZoom:) keyEquivalent:@""];
    [windowMenu addItem:NSMenuItem.separatorItem];
    [windowMenu addItemWithTitle:(use_chinese ? @"前置全部窗口" : @"Bring All to Front")
        action:@selector(arrangeInFront:) keyEquivalent:@""];
    windowItem.submenu = windowMenu;

    NSApp.mainMenu = mainMenu;
    NSApp.windowsMenu = windowMenu;
}

- (BOOL)installStatusItem {
    NSStatusItem *item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    if (!item) return NO;
    NSStatusBarButton *button = item.button;
    if (!button) {
        [[NSStatusBar systemStatusBar] removeStatusItem:item];
        return NO;
    }
    button.image = [XTunTrayController statusImage];
    button.image.template = YES;
    button.toolTip = @"XTun";
    button.target = self;
    button.action = @selector(statusItemClicked:);
    [button sendActionOn:NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp];
    self.statusItem = item;
    return YES;
}

- (void)statusItemClicked:(id)sender {
    (void)sender;
    NSEvent *event = NSApp.currentEvent;
    BOOL right = event.type == NSEventTypeRightMouseUp || event.type == NSEventTypeRightMouseDown ||
        ((event.modifierFlags & NSEventModifierFlagControl) && event.type == NSEventTypeLeftMouseUp);
    if (!right) {
        events |= UI_TRAY_SHOW;
        return;
    }
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@""];
    menu.autoenablesItems = NO;
    [menu addItem:[self menuItem:(use_chinese ? @"显示窗口" : @"Show window")
        action:@selector(showAction:) key:@"" target:self]];
    [menu addItem:NSMenuItem.separatorItem];
    [menu addItem:[self menuItem:(use_chinese ? @"退出" : @"Exit")
        action:@selector(exitAction:) key:@"" target:self]];
    NSStatusBarButton *button = self.statusItem.button;
    if (!button) return;
    [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(0, 0) inView:button];
}

- (void)showAction:(id)sender {
    (void)sender;
    events |= UI_TRAY_SHOW;
}
- (void)exitAction:(id)sender {
    (void)sender;
    events |= UI_TRAY_EXIT;
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    (void)sender;
    events |= UI_TRAY_EXIT;
    return NSTerminateCancel;
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    return NO;
}
- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)visible {
    (void)sender;
    if (!visible) events |= UI_TRAY_SHOW;
    return YES;
}
@end

int ui_tray_init(void *window, int chinese) {
    if (controller) return 1;
    if (!window) return 0;
    use_chinese = chinese != 0;
    events = close_to_tray = icon_available = 0;
    tray_window = (__bridge NSWindow *)window;
    controller = [[XTunTrayController alloc] init];
    [controller installMainMenu];
    NSApp.applicationIconImage = [XTunTrayController appIconImage];
    BOOL available = [controller installStatusItem];
    if (available) {
        icon_available = 1;
        original_window_delegate = tray_window.delegate;
        controller.proxy = [[XTunWindowDelegateProxy alloc] init];
        controller.proxy.original = original_window_delegate;
        tray_window.delegate = controller.proxy;
    }
    previous_app_delegate = NSApp.delegate;
    NSApp.delegate = controller;
    return available ? 1 : 0;
}

void ui_tray_remove(void) {
    if (controller) {
        if (icon_available && tray_window && original_window_delegate &&
            tray_window.delegate == controller.proxy)
            tray_window.delegate = original_window_delegate;
        if (NSApp.delegate == controller) NSApp.delegate = previous_app_delegate;
        if (controller.statusItem)
            [[NSStatusBar systemStatusBar] removeStatusItem:controller.statusItem];
        controller.proxy = nil;
        controller.statusItem = nil;
        controller = nil;
    }
    tray_window = nil;
    original_window_delegate = nil;
    previous_app_delegate = nil;
    events = close_to_tray = icon_available = 0;
}

int ui_tray_poll(void) {
    int result = events;
    events = 0;
    return result;
}

void ui_tray_close_to_tray(int enable) {
    close_to_tray = enable != 0;
}

void ui_tray_show(void) {
    if (!tray_window) return;
    [NSApp activateIgnoringOtherApps:YES];
    if (NSApp.isHidden) [NSApp unhide:nil];
    [tray_window deminiaturize:nil];
    [tray_window makeKeyAndOrderFront:nil];
}
