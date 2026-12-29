// The menu bar item and its menu.
#import "kliq_mac.h"

@interface KliqTray : NSObject
@property (nonatomic, strong) NSStatusItem *item;
@property (nonatomic, strong) NSMenu *menu;
@end

@implementation KliqTray
- (void)pick:(NSMenuItem *)sender { kliq_mac_push(KLIQ_EVENT_MENU, (uint32_t)sender.tag, kliq_now_ns()); }
@end

static KliqTray *g_tray;

uint32_t kliq_tray_show(void) {
    @autoreleasepool {
        if (g_tray) return 1;
        g_tray = [KliqTray new];
        g_tray.item = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
        NSImage *icon = [NSImage imageWithSystemSymbolName:@"viewfinder" accessibilityDescription:@"Kliq"];
        icon.template = YES;
        g_tray.item.button.image = icon;
        g_tray.item.button.toolTip = @"Kliq";
        g_tray.menu = [NSMenu new];
        g_tray.menu.autoenablesItems = NO;
        g_tray.item.menu = g_tray.menu;
        return g_tray.item.button ? 1u : 0u;
    }
}

void kliq_tray_reset(void) { [g_tray.menu removeAllItems]; }

void kliq_tray_item(uint32_t id, const uint8_t *label, size_t label_len, uint32_t key, uint32_t mods, uint32_t checked) {
    @autoreleasepool {
        if (!g_tray) return;
        if (label_len == 0) { [g_tray.menu addItem:NSMenuItem.separatorItem]; return; }
        // Function keys use AppKit's private-use characters; letters show in lower case.
        NSString *equiv = @"";
        if (key > 0x100u) equiv = [NSString stringWithFormat:@"%C", (unichar)(NSF1FunctionKey + key - 0x101u)];
        else if (key > 0u) equiv = [NSString stringWithFormat:@"%c", (char)key].lowercaseString;
        NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:kliq_mac_text(label, label_len) action:@selector(pick:) keyEquivalent:equiv];
        NSEventModifierFlags flags = 0;
        if (mods & KLIQ_MOD_CMD) flags |= NSEventModifierFlagCommand;
        if (mods & KLIQ_MOD_SHIFT) flags |= NSEventModifierFlagShift;
        if (mods & KLIQ_MOD_ALT) flags |= NSEventModifierFlagOption;
        if (mods & KLIQ_MOD_CTRL) flags |= NSEventModifierFlagControl;
        it.keyEquivalentModifierMask = flags;
        it.target = g_tray;
        it.tag = (NSInteger)id;
        it.state = checked ? NSControlStateValueOn : NSControlStateValueOff;
        [g_tray.menu addItem:it];
    }
}
