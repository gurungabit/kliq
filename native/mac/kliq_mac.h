// Shared by the macOS half of kliq_native.h.
#pragma once
#import <AppKit/AppKit.h>
#import "kliq_native.h"

// How well recordings are encoded, from 0 to 1; trimming uses the same.
#define KLIQ_MAC_QUALITY 0.7

// Queues an event from any thread and makes kliq_wake_fd readable.
void kliq_mac_push(uint32_t kind, uint32_t id, uint64_t t_ns);
// Takes the events of one kind that nobody has seen yet out of the queue.
void kliq_mac_forget(uint32_t kind);
// Copies `s` as UTF-8 into `out` when it fits and returns its full length.
size_t kliq_mac_copy_text(NSString *s, uint8_t *out, size_t cap);
NSString *kliq_mac_text(const uint8_t *bytes, size_t len);
// The Carbon key code that types neutral key `key` on the current layout, or UINT32_MAX.
uint32_t kliq_mac_key_code(uint32_t key);
// What can be captured now, or nil and an error.
@class SCShareableContent, SCRunningApplication;
SCShareableContent *kliq_mac_shareable(bool fresh, int32_t *err);
// Kliq itself, when it has a window on the screen.
NSArray<SCRunningApplication *> *kliq_mac_own_app(SCShareableContent *content);
// The windows that show the menu bar icon, one on each display. They belong to the system.
NSSet<NSNumber *> *kliq_mac_tray_windows(void);
// Lists the displays ahead of time, so that the first capture is as quick as the rest.
void kliq_mac_warm_up(void);
