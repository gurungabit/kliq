// Kliq's whole contract with the operating system. macOS, Windows and Linux each implement it.
//
// Rules that keep it portable:
// - Pixels are tightly packed RGBA, 8 bits per channel, sRGB, straight alpha, top row first.
// - Desktop coordinates are logical points with a top-left origin; `panel_x`/`panel_y` is the same
//   corner in whatever coordinates the platform's window code expects.
// - Strings are UTF-8 with an explicit length. Text results return the full length even when it
//   does not fit, so the caller can retry with a larger buffer.
// - Calls are made on the UI thread. Results that arrive later come through kliq_next_event.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct KliqDisplay {
    uint32_t id;
    uint32_t flags;
    float x, y, w, h;
    float panel_x, panel_y;
    float scale;
    uint32_t px_w, px_h;
    uint32_t reserved;
} KliqDisplay;
#define KLIQ_DISPLAY_PRIMARY 1u
#define KLIQ_DISPLAY_POINTER 2u

typedef struct KliqWindow {
    uint64_t id;
    float x, y, w, h;
} KliqWindow;

typedef struct KliqFrame {
    uint32_t display;
    uint32_t px_w, px_h;
    uint32_t reserved;
} KliqFrame;

typedef struct KliqEvent {
    uint32_t kind;
    uint32_t id;
    uint64_t t_ns;
} KliqEvent;
#define KLIQ_EVENT_NONE 0u
#define KLIQ_EVENT_HOTKEY 1u    // id: the id given to kliq_hotkey_set
#define KLIQ_EVENT_MENU 2u      // id: the id given to kliq_tray_item
#define KLIQ_EVENT_DISPLAYS 3u  // displays were added, removed or rearranged
#define KLIQ_EVENT_LOOK 5u      // the system switched between light and dark
#define KLIQ_EVENT_OCR 4u       // id: the ticket kliq_ocr_start returned
#define KLIQ_EVENT_OPEN 6u      // the user started Kliq again while it was running

#define KLIQ_EVENT_RECORD 7u    // id: one of KLIQ_RECORD_STARTED to KLIQ_RECORD_FAILED

#define KLIQ_EVENT_CLIP 8u      // id: one of KLIQ_CLIP_OPENED to KLIQ_CLIP_CANCELLED

#define KLIQ_EVENT_UPDATE 9u    // id: one of KLIQ_UPDATE_FETCHED to KLIQ_UPDATE_REFUSED

#define KLIQ_MOD_CMD 1u
#define KLIQ_MOD_SHIFT 2u
#define KLIQ_MOD_ALT 4u
#define KLIQ_MOD_CTRL 8u

// Errors from the capture calls.
#define KLIQ_OK 0
#define KLIQ_ERR_PERMISSION (-1)
#define KLIQ_ERR_FAILED (-2)
#define KLIQ_ERR_TIMEOUT (-3)
#define KLIQ_ERR_UNSUPPORTED (-4)

// Lifecycle and events
int32_t kliq_start(void);
uint32_t kliq_next_event(KliqEvent *out);
int32_t kliq_wake_fd(void);  // readable when an event is queued; -1 where the UI loop wakes itself
void kliq_wake_drain(void);
uint64_t kliq_now_ns(void);  // the clock KliqEvent.t_ns uses

// Displays and windows
size_t kliq_displays(KliqDisplay *out, size_t cap);
size_t kliq_windows(KliqWindow *out, size_t cap);  // front to back, on the current desktops

// Permission to record the screen: 1 granted, 0 not granted
// Whether windows can be see-through now; some small Linux desktops draw them solid.
uint32_t kliq_see_through(void);
// Names a window of Kliq's own that kliq_capture leaves out. Does nothing where the system can't
// do that; the window then has to be closed first.
void kliq_leave_out(const uint8_t *titles, size_t len);  // one per line

uint32_t kliq_capture_allowed(void);
void kliq_capture_request(void);
void kliq_capture_open_settings(void);

// Capture. kliq_capture freezes every display at once and returns the number of frames.
int32_t kliq_capture(void);
uint32_t kliq_frame_info(uint32_t index, KliqFrame *out);
size_t kliq_frame_copy(uint32_t index, uint8_t *out, size_t cap);
void kliq_frames_release(void);
// One window without what covers it, into frame 0.
int32_t kliq_capture_window(uint64_t id);
// One area of a display in physical pixels, into `out`; used for scrolling capture.
int32_t kliq_capture_area(uint32_t display, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *out, size_t cap);

// Hotkeys. `key` is a platform-neutral code: 'A'..'Z', '0'..'9', or 0x100 + n for Fn.
uint32_t kliq_hotkey_set(uint32_t id, uint32_t key, uint32_t mods);
// 1 when the hotkeys do nothing until the user gives them keys in the desktop's own settings.
uint32_t kliq_hotkeys_elsewhere(void);
void kliq_hotkey_clear(uint32_t id);

// Tray menu. An empty label is a separator; a label with id 0 is shown but can't be picked.
uint32_t kliq_tray_show(void);
void kliq_tray_reset(void);
void kliq_tray_item(uint32_t id, const uint8_t *label, size_t label_len, uint32_t key, uint32_t mods, uint32_t checked);
// Puts a small picture in front of the item added last.
void kliq_tray_picture(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h);
// Items between these two go into a submenu called `label`.
void kliq_tray_group(const uint8_t *label, size_t label_len);
void kliq_tray_group_end(void);
// Turns the icon red with the running time next to it, or back to normal for -1.
void kliq_tray_recording(int64_t seconds, uint32_t paused);

// Clipboard, files and login
uint32_t kliq_clipboard_png(const uint8_t *png, size_t len);
uint32_t kliq_clipboard_text(const uint8_t *text, size_t len);
// Copies a file as Finder or Explorer would, to be pasted into a folder or a message.
uint32_t kliq_clipboard_file(const uint8_t *path, size_t len);
// Shows the save dialog. Returns the chosen path's length, or 0 when cancelled.
size_t kliq_save_dialog(const uint8_t *name, size_t name_len, const uint8_t *dir, size_t dir_len, uint8_t *out, size_t cap);
size_t kliq_folder_dialog(const uint8_t *dir, size_t dir_len, uint8_t *out, size_t cap);
void kliq_reveal(const uint8_t *path, size_t len);  // opens a folder, or shows a file in its folder
// Shuts everyone but this user and the system out of a folder and all in it. Only Windows needs it:
// there a folder takes over the rights of the one it is in. 0 when it failed.
uint32_t kliq_lock_folder(const uint8_t *path, size_t len);
size_t kliq_config_dir(uint8_t *out, size_t cap);
size_t kliq_pictures_dir(uint8_t *out, size_t cap);
size_t kliq_file_stamp(uint8_t *out, size_t cap);  // local time as 2026-01-31 at 14.05.09
// A moment, in milliseconds since 1970, as the user's system writes it: a time for today, else with the day.
size_t kliq_time_text(uint64_t ms, uint8_t *out, size_t cap);
size_t kliq_day_text(uint64_t ms, uint8_t *out, size_t cap);    // “Today”, “Yesterday”, or the day in a short form
size_t kliq_clock_text(uint64_t ms, uint8_t *out, size_t cap);  // only the time of day
uint32_t kliq_login_item(void);
uint32_t kliq_login_item_set(uint32_t on);

// Recording to an MP4, one at a time. Everything happens on other threads: KLIQ_EVENT_RECORD says
// when it runs and when the file is complete. The file is readable up to its last few seconds even
// when the program dies.
#define KLIQ_CAN_RECORD 1u
#define KLIQ_CAN_RECORD_SOUND 2u  // what the computer plays
#define KLIQ_CAN_HIDE_OWN 4u      // Kliq's own windows stay out of the picture
#define KLIQ_CAN_RECORD_MIC 8u
uint32_t kliq_record_can(void);
typedef struct KliqRecord {
    uint64_t window;    // follows this window, or 0 for part of a display
    uint32_t display;
    uint32_t x, y, w, h;  // physical pixels of the display, with even sides
    uint32_t sound;       // what the computer plays
    uint32_t microphone;  // both end up in one track
} KliqRecord;
#define KLIQ_RECORD_STARTED 1u
#define KLIQ_RECORD_DONE 2u    // after kliq_record_stop
#define KLIQ_RECORD_CUT 3u     // ended by itself, such as when the window closed; the file is complete
#define KLIQ_RECORD_FAILED 4u  // there is no usable file
#define KLIQ_RECORD_PAUSED 5u
#define KLIQ_RECORD_RESUMED 6u
int32_t kliq_record_start(const KliqRecord *what, const uint8_t *path, size_t len);
// Leaves out what happens from now on, or goes on. The event says when that is so.
void kliq_record_pause(uint32_t on);
void kliq_record_stop(void);
void kliq_record_wait(void);  // until the file is complete, for a program about to end
#define KLIQ_MIC_NONE 0u  // there is no microphone
#define KLIQ_MIC_ASK 1u   // the user has to allow it first
#define KLIQ_MIC_READY 2u
uint32_t kliq_mic_access(void);
// Shows the system's question, or its settings when the answer was no.
void kliq_mic_ask(void);
uint64_t kliq_free_space(const uint8_t *path, size_t len);  // bytes free where `path` is

// Trimming a finished recording, one at a time. All calls return at once; the work happens on other
// threads and KLIQ_EVENT_CLIP says when something is ready. The original file is never changed.
#define KLIQ_CAN_TRIM 1u  // save part of a recording as an MP4
#define KLIQ_CAN_GIF 2u
#define KLIQ_CAN_PLAY 4u
uint32_t kliq_clip_can(void);
#define KLIQ_CLIP_OPENED 1u     // kliq_clip_info has the facts
#define KLIQ_CLIP_BROKEN 2u     // the file can't be read
#define KLIQ_CLIP_PICTURE 3u    // kliq_clip_picture_info has a picture to take
#define KLIQ_CLIP_SAVED 4u      // the file asked for is complete
#define KLIQ_CLIP_UNSAVED 5u    // saving failed; nothing is left behind
#define KLIQ_CLIP_CANCELLED 6u  // after kliq_clip_cancel; nothing is left behind
#define KLIQ_CLIP_PLAYED 7u     // kliq_clip_play came to the end of the part
// Opens a recording and closes the one before. After this, no event of the earlier one arrives.
void kliq_clip_open(const uint8_t *path, size_t len);
typedef struct KliqClip {
    uint64_t ms;     // how long it is
    uint32_t w, h;   // pixels, as shown
    uint32_t sound;  // 1 when it has a sound track
    uint32_t reserved;
} KliqClip;
uint32_t kliq_clip_info(KliqClip *out);  // 0 while nothing is open
// Asks for the picture shown at `ms`, shrunk to fit `max_w` by `max_h`, never enlarged, in its own
// proportions. Slot 0 is the large picture: a new request replaces one that hasn't begun, so that
// dragging stays quick, and it goes before the others. Slots from 1 are the film strip; there the
// nearest picture that is quick to reach will do. Each request is answered at most once.
void kliq_clip_want(uint32_t slot, uint64_t ms, uint32_t max_w, uint32_t max_h);
typedef struct KliqClipPicture {
    uint64_t ms;  // as asked for
    uint32_t slot, w, h, reserved;
} KliqClipPicture;
uint32_t kliq_clip_picture_info(KliqClipPicture *out);  // the oldest one waiting; 0 when there is none
// Copies its pixels and removes it from the queue. Returns its size in bytes; when `cap` is too
// small nothing is copied or removed.
size_t kliq_clip_picture(uint8_t *out, size_t cap);
// Plays from `from_ms` up to `to_ms` with its sound, at its own speed. The pictures come like those
// asked for in slot 0, each with the moment it shows; one that nobody took in time is replaced.
// Returns 0 when it can't. A new call starts again from its own moment.
uint32_t kliq_clip_play(uint64_t from_ms, uint64_t to_ms, uint32_t max_w, uint32_t max_h);
void kliq_clip_pause(void);  // silent at once; no picture of it arrives after this
#define KLIQ_CLIP_MP4 0u
#define KLIQ_CLIP_GIF 1u
typedef struct KliqClipSave {
    uint64_t from_ms, to_ms;  // the part that stays, to the nearest picture
    uint32_t kind;
    uint32_t fps;       // GIF: pictures a second at most
    uint32_t max_side;  // GIF: the longer side is shrunk to this many pixels
    uint32_t reserved;
} KliqClipSave;
// Writes the part to `path`, which appears only once it is complete. Pictures and sound outside the
// part must not be in the new file at all, not even hidden behind an edit list: people cut off what
// others shouldn't see. The MP4 keeps size, speed, sound and quality. Returns 0 when a save runs.
uint32_t kliq_clip_save(const KliqClipSave *what, const uint8_t *path, size_t len);
uint32_t kliq_clip_progress(void);  // of the running save, 0 to 1000
void kliq_clip_cancel(void);
void kliq_clip_close(void);  // also cancels a save, and returns once its unfinished file is gone

// Newer versions of Kliq. One thing at a time; the work happens on another thread and
// KLIQ_EVENT_UPDATE says when it is over.
#define KLIQ_UPDATE_FETCHED 1u  // the file is complete
#define KLIQ_UPDATE_LOST 2u     // it could not be fetched; nothing is left behind
#define KLIQ_UPDATE_PLACED 3u   // the new version is where this one was
#define KLIQ_UPDATE_REFUSED 4u  // this one is still in place
// How the name of this system's file ends, such as "-windows.zip". Empty when this copy can't be
// replaced: it runs from a disk image or Kliq's own source folder, or its folder is read-only.
size_t kliq_update_ending(uint8_t *out, size_t cap);
// Fetches `url` into the file `path` with the system's own HTTPS. Plain HTTP only works for
// 127.0.0.1. Fails when the file is larger than `most`. Returns 0 when it can't begin.
uint32_t kliq_fetch(const uint8_t *url, size_t url_len, const uint8_t *path, size_t path_len, uint64_t most);
// Puts the version in a downloaded file, which the caller has checked, in the place of this one.
// On macOS a copy signed with a certificate only gives way to one signed with the same.
uint32_t kliq_update_place(const uint8_t *file, size_t len);
// Has the version now in place start as soon as this program has ended.
uint32_t kliq_update_restart(void);
void kliq_open_page(const uint8_t *url, size_t len);  // in the browser

// Text recognition runs in the background; KLIQ_EVENT_OCR says when the text is ready.
// `exact` reads letter by letter without correcting towards words of a language, for numbers, keys
// and addresses.
uint32_t kliq_ocr_start(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h, uint32_t exact);
size_t kliq_ocr_text(uint8_t *out, size_t cap);
// The same result word by word with places: one word per row as "LINE X Y W H WORD\n". LINE counts
// lines of text from 0; the rest are whole pixels of the picture given to kliq_ocr_start, rounded
// outwards and inside the picture. Words come in reading order, and a word holds no white space.
size_t kliq_ocr_words(uint8_t *out, size_t cap);
// The content of every QR code in the picture, one per line. Shared by all platforms (qr.c).
size_t kliq_qr_read(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h, uint8_t *out, size_t cap);

// Scrolling other apps. Amounts and places are in a display's pixels; positive is onwards, which is
// down and to the right.
#define KLIQ_SCROLL_NEVER 0u  // this system can't
#define KLIQ_SCROLL_ASK 1u    // the user has to allow it first
#define KLIQ_SCROLL_READY 2u
uint32_t kliq_scroll_access(void);
// Shows the system's question, or its settings when it was asked before.
void kliq_scroll_ask(void);
// Puts the pointer at a place, since the system scrolls what is under it.
void kliq_scroll_begin(uint32_t display, uint32_t x, uint32_t y);
// Returns 0, and does nothing, when the pointer was moved away from that place.
uint32_t kliq_scroll(int32_t dx, int32_t dy);

// Window touches the UI toolkit has no call for. `title` names one of this app's windows.
uint32_t kliq_window_overlay(const uint8_t *title, size_t len);
// The same for one that is not as large as the display: above the Dock, and it gets the keyboard.
uint32_t kliq_window_panel(const uint8_t *title, size_t len);
uint32_t kliq_window_keyboard(const uint8_t *title, size_t len);  // 1 when it gets what is typed
void kliq_app_activate(void);
// Drags a file out of the app's front window, for the mouse button that is already down. Returns 0
// when the button is up or the system refuses. The drop itself may end after this returns.
uint32_t kliq_drag_file(const uint8_t *path, size_t len);
// Shows or hides the app among the running ones, where that is separate from its windows (the Dock).
void kliq_app_listed(uint32_t on);
uint32_t kliq_dark(void);  // 1 when the system uses a dark appearance
