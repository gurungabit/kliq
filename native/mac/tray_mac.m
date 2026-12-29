// The menu bar item and its menu.
#import "kliq_mac.h"

@interface KliqTray : NSObject
@property (nonatomic, strong) NSStatusItem *item;
@property (nonatomic, strong) NSMenu *menu;
@property (nonatomic, strong) NSMenu *group;  // where items go while a submenu is being filled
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

void kliq_tray_reset(void) {
    [g_tray.menu removeAllItems];
    g_tray.group = nil;
}

void kliq_tray_group(const uint8_t *label, size_t label_len) {
    @autoreleasepool {
        if (!g_tray) return;
        NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:kliq_mac_text(label, label_len) action:nil keyEquivalent:@""];
        [g_tray.menu addItem:it];
        g_tray.group = [NSMenu new];
        g_tray.group.autoenablesItems = NO;
        it.submenu = g_tray.group;
    }
}
void kliq_tray_group_end(void) { g_tray.group = nil; }

static NSMenu *open_menu(void) { return g_tray.group ?: g_tray.menu; }

void kliq_tray_picture(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h) {
    @autoreleasepool {
        NSMenuItem *it = open_menu().itemArray.lastObject;
        if (!it || !rgba || w == 0 || h == 0 || len < (size_t)w * h * 4) return;
        NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:w pixelsHigh:h bitsPerSample:8
            samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bitmapFormat:NSBitmapFormatAlphaNonpremultiplied
            bytesPerRow:(NSInteger)w * 4 bitsPerPixel:32];
        if (!rep) return;
        memcpy(rep.bitmapData, rgba, (size_t)w * h * 4);
        // Two pixels per point, so it is sharp on a Retina display.
        NSImage *image = [[NSImage alloc] initWithSize:NSMakeSize(w / 2.0, h / 2.0)];
        [image addRepresentation:[rep bitmapImageRepByRetaggingWithColorSpace:NSColorSpace.sRGBColorSpace] ?: rep];
        it.image = image;
    }
}

void kliq_tray_item(uint32_t id, const uint8_t *label, size_t label_len, uint32_t key, uint32_t mods, uint32_t checked) {
    @autoreleasepool {
        if (!g_tray) return;
        if (label_len == 0) { [open_menu() addItem:NSMenuItem.separatorItem]; return; }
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
        it.enabled = id != 0;
        [open_menu() addItem:it];
    }
}
