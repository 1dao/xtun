/* macOS AppKit presentation for the shared client controller. */
#import <AppKit/AppKit.h>

extern unsigned char xtun_layout_json[];
extern unsigned int xtun_layout_json_len;

static xui_form_style form_style;

static bool mac_dark_mode(void) {
    NSString *match = [[NSApp effectiveAppearance]
        bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
    return [match isEqualToString:NSAppearanceNameDarkAqua];
}

static NSModalResponse mac_alert(NSString *title, NSString *message, NSString *accept,
                                 NSString *cancel, BOOL show_cancel) {
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = title ? title : @"XTun";
    alert.informativeText = message ? message : @"";
    alert.alertStyle = NSAlertStyleWarning;
    [alert addButtonWithTitle:accept ? accept : @"OK"];
    if (show_cancel) {
        NSButton *cancelButton = [alert addButtonWithTitle:cancel ? cancel : @"Cancel"];
        alert.buttons.firstObject.keyEquivalent = @"";
        cancelButton.keyEquivalent = @"\r";
        alert.window.defaultButtonCell = cancelButton.cell;
    }
    NSWindow *ns_window = (__bridge NSWindow *)owner;
    if (ns_window) alert.window.appearance = ns_window.effectiveAppearance;
    return [alert runModal];
}
