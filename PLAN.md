# Kliq plan

A fast screenshot and screen recording app like Shottr, for macOS, Windows and Linux. Written in Blood 0.0.26. Free, as a direct download.

## Status (30 December 2026, version 0.2.4)

| Platform | State |
|---|---|
| macOS | All of version 1 is built. Checked on one Mac with one display; see [Measured](#measured) |
| Windows | Runs on one Windows 11 Pro PC (build 26300, x86-64, one 3440 × 1440 display at 100%). The whole self-check passed there, with the capture history, scrolling, recording, playing, trimming and GIF, and so did all tests that are not for macOS only (157 in `core`, 151 in `app`, 31 in `native`). **Not tried there:** shortcuts, menus and dragging by hand, sound by ear, the microphone, a scaled or second display, ARM64, Windows 10 |
| Linux | The self-check, the test suites and recording by mouse passed on Omarchy 4.6.3 (Hyprland, Wayland, x86-64) in a virtual machine, and under X11 there and in a Debian 13 container on ARM64; all drawn in software. See [Measured](#measured). Version 0.2.0 passed the self-check with the history under X11 in a Debian 13 container on ARM64, and there the history and the new editor were also used with real key presses and clicks: arrows bent, copied and moved, text typed and changed, crop, background, saving, and in the history choosing, deleting, undo, copying and searching. It has not run on Omarchy. Sidebar removal, sideways capture, Auto-scroll, the circle and the spotlight have not run there. **Not run** on a real Linux computer or graphics card, with two displays, with a scaled display, or on GNOME, KDE or Sway; `vah264enc` neither. Playing was checked by recording it, not by ear |

Work is on `main`; a new number in `VERSION` makes a release. docs/BUILDING.md has the build steps and the self-check for each platform.

**New in 0.2.0:** the capture history and the reworked editor. On macOS they passed the tests and were looked at as rendered pictures. **Not tried there:** the history panel in the running app (keyboard, closing, dragging out, staying out of captures), copying a recording as a file, and the editor with a real mouse.

**Next:**
1. Use Kliq by hand on the Windows PC: shortcuts, the tray menu, dragging, sound, a display scaled to 150%. Run the self-check on a real Linux computer, and on GNOME or KDE.
2. On the Mac, try hiding on real screenshots and trimming on real recordings, with the mouse. Try by hand what else a program couldn't press here: shortcuts, Escape, menus, dialogs, dragging a picture into another app from the editor and from the card, Auto-scroll in apps other than Chrome (`--check DIR X,Y,W,H auto` runs it on whatever window is in front there), a second display, and starting and stopping a recording. Above all the microphone, which only the user can allow (`--check DIR X,Y,W,H mic`), and changing it in the middle, such as by unplugging a headset. Not tried yet: a recording of several hours, a disk that really fills up, and closing the lid in the middle.
3. Release work, under milestone 7.

## How it works for the user

1. Kliq sits in the menu bar or system tray.
2. A hotkey freezes the screen. You drag an area, click a window, or take the whole display.
3. The capture waits on a small card in the corner: copy it, save it, drag it into another app, or click it to mark it up in the editor.
4. A recording starts from a small bar and ends from there, the menu bar or the same hotkey.

## Version 1

| Feature | Details |
|---|---|
| Capture | Area, last area again, window, full display; an area after 3, 5 or 10 seconds; multiple displays and mixed scaling |
| Capture history | Captures and recordings in one panel, as a row or by days; search inside screenshots; delete and undo; reopened with their marks editable |
| Scrolling capture | You scroll, or Kliq does; it stitches the frames into one image, down, up or sideways, leaves out sidebars and shows how it grows |
| Preview card | Up to three new captures in the corner, for 10 seconds each |
| Screen recording | Area, window or display to MP4, with the computer's sound, the microphone or both; pause; made for hours, with a reminder that it still runs |
| Trimming | The start and end of a finished recording, saved as a new MP4 or as a GIF |
| Hiding | One button covers email addresses, card, phone and social security numbers, passwords and keys; each cover can be taken away |
| Annotate | Arrow, box, circle, line, text, numbered steps, freehand, highlight, spotlight, pixelate, blur, crop, undo/redo; every mark can be reshaped, restyled, copied and reordered |
| Background | Eleven gradients and plain colors, with padding, round corners and a shadow |
| OCR and QR | Select an area, text goes to the clipboard |
| Pin | Screenshot floats above other windows |
| Ruler | Arrow keys measure the gap between edges under the pointer |
| Color picker | Magnifier; copy the color as hex |
| Output | Copy, save to a chosen folder, PNG or JPEG, drag into another app; from the card, the editor, or straight away |
| Settings | Hotkeys, what happens after a capture, save folder, format, how long captures stay, launch at login |

**Not in version 1:** cloud upload, accounts, object removal, mobile.

## Where each piece comes from

- **Blood's own libraries**, v0.0.26 (MIT): windows, GPU drawing, text, PNG and JPEG.
- **`native/`**, written for Kliq: everything below.
- **[Switchblade](https://github.com/anomalyco/switchblade)** (MIT, commit `eb0dbc1`): part of the Windows text recognition is adapted from it, and the certificate script follows its own. The rest turned out shorter to write than to adapt.
- **[quirc](https://github.com/dlbeer/quirc)** (ISC, commit `92ebeb5`): QR codes on all three.

| Need | macOS | Windows | Linux |
|---|---|---|---|
| Screen capture | ScreenCaptureKit | GDI | X11; the Screenshot portal on Wayland, then wlroots' screencopy where there is one |
| Window without what covers it | ScreenCaptureKit | PrintWindow | X Composite; not on Wayland |
| Global hotkeys | Carbon | RegisterHotKey | X11 key grab; the GlobalShortcuts portal on Wayland |
| Screen recording | ScreenCaptureKit and AVAssetWriter | GDI, WASAPI and Media Foundation | GStreamer, installed by the user; the ScreenCast portal on Wayland |
| Tray | NSStatusItem | Shell_NotifyIcon | StatusNotifierItem with dbusmenu |
| Image clipboard | NSPasteboard | PNG and a bitmap | X11 selection, served by Kliq while it runs |
| Dialogs | NSSavePanel | IFileDialog | FileChooser portal |
| Text recognition | Vision | Windows.Media.Ocr | Tesseract, installed by the user |
| Trimming | AVFoundation and VideoToolbox | Media Foundation | GStreamer's commands, installed by the user |
| GIF | `native/gif.c` on all three | | |
| Launch at login | SMAppService | Run key in the registry | Autostart file |
| Package | DMG | Zip | tar.gz with an install script |

**Reuse rule:** Kliq is its own project, not a fork. Copy only the files we need into `native/`, keep Switchblade's MIT notice, and record the source commit.

## Architecture

```
kliq/
  core/     Pure Blood, no OS calls: document, undo, geometry, pixel effects,
            edge detection, stitching, color. Most tests live here.
  native/   One small C interface with a macOS, Windows and Linux version:
            capture, tray, OCR, and the gaps in the table above.
            Files adapted from Switchblade keep its license notice.
  app/      Windows, hotkeys, capture overlay, editor, pins, settings.
```

Decisions:

- **Freeze first, then select.** Capture every display, then show that image in a full-screen overlay. The magnifier, ruler and color picker all read the frozen pixels, so they behave the same on every OS.
- **OS features are Blood services.** `app` asks for `Capture`, `Desktop`, `Recorder` and `Ocr`, and tests provide fakes, so most of the app can be tested without a screen.
- **Edits don't change the original.** A document is the captured image plus a list of annotations, which makes undo simple.
- **One renderer.** Export draws the document through the same UI renderer as the editor, off screen, so the saved file matches what you saw.
- **Scrolling capture follows the screen.** Kliq grabs frames while the page moves and matches overlapping rows, whoever scrolls. Scrolling yourself needs no permission to control other apps; only Auto-scroll does, on macOS, and Kliq asks for it when that button is pressed for the first time.
- **Check the UI off screen.** Like Switchblade, Kliq gets a headless mode that renders any view to a PNG with demo data, for tests and review.
- **Pin the compiler** to 0.0.26 and upgrade on purpose, because Blood breaks compatibility between releases.

### Decided while building

**Look.** Minimal, in the manner of Apple's own apps: tools float over the picture, colors and widths sit behind one dot, windows follow the system's light or dark look, and everything drawn over a screenshot stays dark. macOS uses SF Symbols; elsewhere Kliq draws its icons.

**After a capture.** The default is the preview card. It takes no focus, goes after 10 seconds, or 4 seconds after the pointer leaves it, and never on its own when recent captures are off, because the picture would be lost. macOS leaves the card out of later captures by its window. Windows and Linux can't, so there the cards are closed 80 ms before a capture; Linux also hides them while scrolling or recording. A setting saved by an earlier version stays as it was.

**Capture**
- macOS delivers captures in the display's own colors and Kliq converts them to sRGB. Asking macOS for sRGB dithered and darkened plain greys.
- Shortcuts are ⇧⌘ (Ctrl+Shift elsewhere) with 2, 0, 6, 1, 7, 8, 9, because macOS keeps 3, 4 and 5, and H for the history, as in Snapzy. That key is "Home" in Finder and Safari, so the guide says so. A shortcut added by an update stays empty when the user already gave its keys to something else.
- Repeating the last area leaves Kliq's own windows out, because the editor with the last capture often covers the spot. Wayland can't do that. When the display is gone, it asks for an area.
- The timer is in the menu only and always ends in an area capture. The time runs before the screen freezes, so a menu opened meanwhile is in the picture. Its window closes 80 ms before that. Starting any other capture ends it.
- A QR code wins over text in the same area.
- Scrolling capture compares rows with a small tolerance, because real frames carry dithering noise. It stops at 60,000 rows, and its banner has buttons only.
- Frames are joined in the middle of the longest stretch two of them agree on, never at the edge: chats fade out at the bottom and float buttons there, and joining at the edge left a copy of both at every join. Scrolling up adds at the top. The right-most 4% of the area is not compared, since a scroll bar moves against the page.
- Feeds play videos, which change most of the rows. A solid block of matching text is enough to follow the page; with only a video in view the closest shift is taken if it is a clear winner; and a lost frame is looked for in the picture within two views of the last place, so the user can go on from any part already captured.
- The editor opens a picture much taller than the window at full width from its top, and scrolls only as far as the picture's edges. Blood limits a scale anchor to 0–1, so a picture's negative offset comes from a row aligned to its end.
- Sidebars: every column of the area counts how often it stood still and how often it moved with the page. Still columns on either side of the moving ones are not compared, so a whole window can be picked, and are cut off the finished picture. With no still columns the picture keeps its full width.
- A video that is fully in view at some moment is taken from that one frame. One taller than the area can't be, and may show a seam.
- Sideways: the same matching runs on frames turned on their side. Both directions are followed until the picture has grown by a quarter of a view one way. A flat strip is enough, down to a single line on an empty page; if it was only a carousel, it is forgotten once the page itself goes down.
- Auto-scroll puts the pointer in the middle of the area, because systems scroll what is under it, and sends about 800 points a second at most, so pictures on the page can load. Each step waits for the frame of the last one. It goes back when it loses its place, tries sideways when nothing moves down, then does both at other places with something on them, since the middle may be blank, ends the capture when the page has stood still for about 2 seconds, and pauses when the pointer is moved away. Linux uses the X test extension if its library is there.
- A scroll bar moves against the page and would leave pieces of itself all along the picture. Narrow columns in which nothing ever follows the page are filled from what is beside them.
- Pictures larger than 8,192 pixels are shown and exported in pieces in both directions, and a very wide one opens at its left at full height.
- The live preview sits beside the area, and inside its right edge when there is no room and the system leaves Kliq's windows out of captures. On Linux it is left out then.
- The ruler shows both gaps live, arrow keys move by one pixel, and a click copies the color.

**Editor**
- Highlight, blur, pixelate and spotlight change the exported pixels, not just what is drawn on top.
- Several spotlights share one dimming, laid over the other pixel effects; arrows, text and the like stay at full strength on top. A spotlight is picked by its edge, so marks inside it stay easy to reach.
- Copy keeps the editor open unless Settings says to close it, Pin closes it, and closing doesn't ask.
- Captures save to Kliq in the Pictures folder unless Settings says otherwise.
- Deleting a numbered step renumbers the ones after it, and undo brings back both.
- The handle that drags the picture out sits next to the tools, not in the title bar, where macOS moves the window instead. The dragged file stays in Kliq's own folder until the next start, because the other app may read it late.
- Without the editor, a capture that can't be copied or saved opens in it, so nothing is lost.
- The toolkit allows 16 windows, so Kliq asks you to close a screenshot when it runs out.

- A mark stays selected after it is drawn, so the handles are there at once. A step doesn't show its number in the palette then: that number always means the next step.
- `core/reshape.blood` turns a dragged handle into a new mark; `app/handles.blood` has the grips and keys.
- Crop keeps the whole picture, so it can be widened later.
- Backgrounds are computed on the CPU; the editor stretches a copy 640 pixels wide. The export takes 21 ms at 3456 × 2234. "Copy text" and the search read the picture without its background.
- Text is painted in a box higher than its line: the toolkit cuts off what hangs over, and the fonts of Windows and Linux lost the tails of y and p.
- Text: the app keeps the caret itself, because the toolkit's field doesn't report it. The frame around a text comes from a table of measured letter widths in `core/document.blood`, within 6% of what is drawn.
- "Hide private details" moved from ⇧⌘H to ⇧⌘P, because the history's shortcut works everywhere, also over the editor.

**Hiding**
- Covers are solid. Digits under a blur or coarse pixels can be worked out by trying them all, so text already under one gets a cover too. A cover replaces the pixels before any other effect runs.
- Whole words are covered, never parts, and each place read is first grown to the ink around it: Vision's own places cut up to 12 pixels off many words.
- Git hashes, checksums, UUIDs, file paths and random parts of web addresses stay visible unless a label such as "API key:" stands before them. So does an unlabelled number of ten digits. Cards need a right check digit or four groups of four.
- For this the picture is read in overlapping parts and small text twice, because Vision reads nothing in a very tall picture as a whole. "Copy text" still reads it whole. On Linux Tesseract first gets dark text on white, small text enlarged.
- The message counts what was hidden and always says to look again; it never says that this was all.
- One picture is read at a time. A cover the user took away comes back when the button is pressed again.

- Windows' reader leaves out words it isn't sure of without a word about it, often keys and odd numbers. So there `core/unread.blood` looks for ink that has the shape of a line of text and lies under no word, and covers it, with what it runs into and a key's next row. On 15 pictures of Kliq's own windows it marked the two secrets the reader had lost, a time it had lost too, and one line because the test used the reader's rough places. The reader also takes the zero of code fonts for an `e`; numbers allow for that. A card made only of 0, 1 and 5 in such a font can still be missed.

**Icons**
- One drawing, `assets/icon.m`. macOS takes `Kliq.icns` from the bundle; Windows takes `app/Kliq.ico`, which `app/package.blood` puts into the program for Explorer, the taskbar and the tray; on Linux `install.sh` installs the picture, and `StartupWMClass=kliq` ties the windows to the menu entry, because X11 names them after the program. Checked on macOS, on Windows and, with GTK's own lookup, in a Linux container.
- On Windows the window's own buttons lie over the top right 138 points, so the title bar ends before them. The toolkit also gives the top 36 points of the window to Windows for moving it, moves and clicks alike, so the buttons used to react only along their lowest 6 points. `app/title_bar.blood` reads where the groups of buttons were drawn and leaves them out of that (`blood_win_set_titlebar`); the space between them still moves the window. A test on Windows asks the system itself what is at each group, and so does the self-check. A new button has to go into one of those groups.
- Nothing on the overlay stays as it was until the user drags: the screen is dimmed to 58% of its brightness (the renderer mixes in linear light, so that takes 0.7 of black; the 0.38 before took off only a fifth), and the window a click would take is tinted blue instead of left bright. A window that fills the screen used to look as if no capture had started, with its thin white outline just past the edge. The outline is now 2 points in the accent colour, and inside the area where the screen ends. A drag clears its own pixels completely. The toolkit has no way to change the pointer to a crosshair.
- On Windows the overlay and pins are panels that come to the front (`PanelFocus.Activating`). The toolkit's usual panel never gets the keyboard there, not even after a click, so Escape did nothing until the user noticed. Kliq also asks for the front before it shows the overlay, because Windows refuses that to a program the user hasn't just touched. The self-check now asks each system whether the overlay has the keyboard. That step has passed on Windows, X11 and Hyprland. **To do:** run it on macOS.

**Trimming**
- Nothing cut off may be in the new file, not even behind an edit list. So on macOS the pictures from the start to the first key frame are encoded again and the rest copied, and the sound is always encoded again from exactly its samples. Windows and Linux encode everything again. On Linux Kliq reads the index of the MP4 itself and hands GStreamer's commands only the pieces they need; the part is encoded at constant quality, which makes it about 1.6 times larger than the same stretch of the recording. An edge within 20 ms of a picture there takes the nearest one.
- Save never touches the original and never overwrites: `… trimmed.mp4`, then `… trimmed 2.mp4`; a GIF is `….gif`. An unfinished file is called `.Kliq ….mp4.part`, also for a GIF, so that the clean-up before a recording finds what a crash left; it runs only while nothing is being saved.
- The shortest part is half a second. Save is dimmed until something is cut; a GIF can be made of the whole recording.
- Play, the space bar or a click on the picture plays the part with its sound, from the white line, and stops at the part's end. On macOS `AVPlayer` keeps the time and Kliq draws its pictures. A still screen is recorded as one picture a second, so the same one is handed over again 30 times a second to keep the line moving. On Windows Kliq plays the sound itself, through WASAPI, and shows each picture when its sound is heard; without a sound track or a sound device the computer's clock keeps the time. On Linux GStreamer's commands decode, and Kliq hands the sound to PulseAudio's simple interface, which PipeWire has too, because it says when a sound will be heard and GStreamer's command can't. That library is loaded only for playing; without it, or with no sound within 3 seconds, the part plays silently. The wait is that long because sleeping speakers can need a second or two.
- Clicking the film strip shows a moment. Dragging inside the part moves it as a whole, because the user expected that; its white line can be dragged by itself.
- GIFs: 15 pictures a second and 960 pixels at most, without options. `native/gif.c` writes only what changed, compares with what the viewer has on screen so that nothing smears, and keeps flat colours exact. Times are whole hundredths of a second, so 15 becomes 14.3. No size is promised, because it depends on how much moves; parts of 30 seconds or more get a hint.
- Clicks on Cancel in the first half second count for nothing: the second half of a double click on Save would land there.

**Capture history**
- A floating panel at the top of the current display, as the user asked, opened by its shortcut, the menu or `kliq --do history`. It has the keyboard and closes when another app gets it, unless it is pinned. A capture closes it too; a pinned one stays, but not in the picture.
- Snapzy gave the idea; none of its code is used.
- On macOS the toolkit puts a solid dark view behind a panel that can take the keyboard, which showed as a black box around the round corners. Kliq hides it. The self-check compares the screen beside the corners with and without the panel; it passed on Windows, and has not run on macOS since.
- Text is read one capture at a time, when nothing else is going on, and stays in the note file beside the picture.
- Recordings are the ones in the save folder. Their pictures and lengths are kept in `Recent/Recordings`; Kliq never deletes a recording. A GIF opens its folder.
- Deleted captures can come back until the panel closes; their files go then.
- Each is the untouched picture and a small file with its marks and crop, in a folder only the user can read. That includes what was blurred or cut off, so docs/GUIDE.md says so.
- On Windows a new folder takes over its parent's rights, and on the test PC another program's group could read AppData. So Kliq closes its folder there to all but the user and the system each time it starts.
- Up to 500 and 2 GB, oldest out first, for a week unless Settings says a day, a month or not at all. A shorter time deletes only when Settings closes, so a wrong click does no harm.
- The picture is written right after the editor opens, as QOI rather than PNG: 25 ms instead of several hundred for a full-screen photo.
- A capture is written down again when its editor closes or Kliq quits. A crash loses the marks of open editors, not the pictures.

**Screen recording**
- The file is written in pieces that each carry their own index, so a crash costs a few seconds and not the recording. At the end macOS and Linux turn it into an ordinary MP4; on Windows it stays in pieces.
- On macOS the pieces come from AVAssetWriter's segment output. `movieFragmentInterval` promises the same but failed at random with sound, with error -16341, after 10 to 90 seconds.
- Kliq's bar, frame and reminder stay out of the video. Since macOS 26 Control Center draws every app's menu bar icon, so Kliq finds that one window by its place and leaves it out by itself.
- The reminder comes after 10 minutes and then every half hour, and stays until it is answered. It never stops a recording by itself: losing the end of a talk is worse than a long file.
- There is no button to throw a recording away while it runs, because one wrong click could cost hours.
- On macOS the video has a constant quality, 0.7, instead of a fixed bitrate, because fast scrolling text was visibly smudged. On made-up text scrolling fast, likeness to the original (SSIM) rose from 0.989 to 0.9994 at 13.6 Mbit/s while it moves; slow scrolling takes about as much space as before. A limit on the bitrate made it worse, so there is none.
- Windows asks for constant quality too, 80 of 100, for recordings and trimmed parts, in `native/win/encode_win.h`; an encoder that doesn't know it gets the old bitrate. On fast text the likeness rose from 0.927 to 0.993 with NVIDIA's encoder, at 6.8 instead of 2.3 Mbit/s, and from 0.754 to 0.992 with Windows' own, at 52 instead of 17; slow scrolling grew by a tenth to a fifth. 90 gained almost nothing. Exactly 70 made NVIDIA's files four times as large and no better. Naming a QP instead made Windows switch to its own encoder without a word.
- Linux asks for constant quality with x264 (20, or 18 for a trimmed part) and OpenH264, in `native/linux/encode_linux.h`. The fixed rate was at its worst here: likeness 0.56 on fast text with x264. Quality alone gave 0.98 at 52 Mbit/s; looking 64 pixels away for movement instead of 16 gave 0.99 at 4.5. A limit of six times the old rate, with two seconds of room, is reached only by film over the whole screen, which would otherwise be too slow for 4 processor cores. OpenH264 in its mode for screens: from 0.930 at 27 Mbit/s to 0.995 at 5, but at 3440 × 1440 it just about manages 30 pictures a second on 4 cores. **To do:** `vah264enc`, used only when x264 is missing, still has a fixed rate, because which kinds of quality it knows depends on the graphics chip and there was none to try.
- A still screen gets one frame a second. Sound follows its own time stamps, so it can't drift.
- The computer's sound and the microphone are off at first, and both end up in one track, because many players play only the first one. `native/mix.c` adds them up on macOS and Windows by the time each packet was heard, so a missing or late device leaves silence and holds nothing up. A device whose clock runs differently is brought back by making its packets up to 0.4% longer or shorter. On Linux GStreamer's mixer does this.
- The microphone's switch shows what will happen: it stays off until the system allows it. On macOS it has a capture session of its own and follows the system's choice of microphone, so unplugging a headset doesn't end the recording.
- A pause takes time out of the recording's clock, for picture and sound alike. The picture that shows when it ends is the first one after it. The microphone keeps running, because starting it again would lose the first words. A forgotten pause brings up the same reminder.
- `gst-launch-1.0` can't be told to pause. On Linux each stretch is a file, `… part 2.mp4` and so on, and they are joined at the end without encoding again. If that fails, the parts stay.
- On Linux the computer's clock drives a recording. GStreamer prefers a sound device's clock, and then the picture lost up to 40% of its frames in some runs. The buffers between sound and picture hold 10 seconds, because with one second they once blocked each other for good.
- Windows uses GDI at 30 frames a second, because Windows.Graphics.Capture draws a yellow border on Windows 10.

**System**
- Kliq is in the Dock only while an editor or Settings is open; otherwise it lives in the menu bar.
- Starting Kliq while it runs opens Settings in the running one.
- On Linux every Kliq window is an X11 window, through XWayland on Wayland, because Wayland can't place a window. That settles the earlier open question: Wayland is included, with the limits in docs/GUIDE.md.
- The Screenshot portal packs each picture into a PNG file, which took 0.8 s for one 1920 × 1080 screen. So once the user has allowed Kliq there, `native/linux/wlr_linux.c` reads the screen from the compositor itself. Kliq looks up that permission before every capture, so taking it back stops both ways. Where the protocol is missing, a display is turned, displays differ in scale or its colors have more than 8 bits, the portal does it.
- Hyprland needed four things, all in `native/linux/system_linux.c`: the overlay says it is a dialog, or it would be tiled and move the user's windows; Kliq takes the keyboard itself once the overlay is there, because Hyprland hands it over too early and Escape went nowhere in 5 of 6 tries; bars and cards become dialogs a quarter of a second after they appear, because Hyprland sends clicks on notifications to another window; and Settings says that the desktop gives out the keys.
- PipeWire's clock for a sound stands still about 63 ms before its end, which once held up playing for 49 s. Kliq stops asking once everything is written and goes on by the computer's clock.
- On X11 without a compositor nothing can be see-through, so the outline around a recorded or scrolling area is left out there.
- The clipboard on Linux holds a copied picture only while Kliq runs, unless the desktop has a clipboard manager.

**Updates.** Modelled on Agentloft's: a check soon after the start and then hourly; off, notify or automatic; Update, Later (a day) and Skip on a card.

- `core/release.blood` reads GitHub's list and decides what to do, `app/updates.blood` runs the steps, and `native/*/update_*` fetches with the system's own HTTPS (`curl` on Linux) and swaps the program.
- A file counts only once its SHA-256 is the one GitHub lists, and it is checked again right before it goes in. On macOS the new app must also be signed with the certificate of the running one.
- Kliq restarts only when no editor, pin, card, recording or capture is open. An automatic update that was downloaded earlier goes in within 30 seconds of a start, or not until the next one. One that didn't take is only offered after that.
- Releases are signed with "Kliq Releases", a self-signed certificate made for this alone; the user agreed to its key being a secret of the GitHub repository. Local builds keep "Kliq Local Dev", so going from one to the other asks for the Screen Recording permission once.
- Tried for real with a stand-in list: 0.1.1 to 0.1.2 on the Mac and on the Windows PC, and a copy signed by someone else, which the Mac refused. On Linux `tests/update_linux.sh` runs the fetching, the swap and the restart without the window.

## Measured

On an Apple M5 Max with one built-in 3456 × 2234 display and macOS 26.7.3, 29 December 2026.

| What | Result |
|---|---|
| Start of a capture to a visible overlay | Middle of 10 rounds 35 to 48 ms, slowest 88 ms. Target: 200 ms |
| Overlay | Covers the whole display with the menu bar, and another app's full-screen window |
| Copied pixels, greys | 0 of 123,872 differ from the original |
| Copied pixels, colors | Off by at most 8 of 255 |
| Off-screen export at 3456 × 2234 | Every pixel exact |
| Scrolling capture | 600 rows grew to about 2,090; every row matched the real page. A chat-like page with a fade, a floating button and a fixed box, scrolled both ways at up to 2,850 points a second: 720 rows grew to 9,698, no place lost, no marks at the joins; 30 ms between frames. A feed page with four playing videos, one taller than the area, down and up again: the whole page, each post once; the place was lost for up to a second where only a wild video was in view, and found again. The same kind of page between two fixed sidebars: 720 rows grew to 4,792 in 5 seconds, both sidebars gone, each post once, the video from one frame. A board that moves sideways under a fixed bar: 1,200 columns grew to 5,164 in 5 seconds, every list once, the text of the bar cut off. 36 ms of work per 3000 × 1800 frame with sidebars, 17 ms without |
| Preview card | On the screen after a capture, and not in the next capture |
| Timer | Counts down on the screen and is not in the picture it takes. **Not tested** with another app's menu open, which needs a person |
| Writing a recent capture | 26 ms for a full-screen photo of 3456 × 2234, about 9.5 MB |
| Recording for 10 min 40 s, a moving and then still window of 1400 × 1000 with sound | The reminder came at 600 s; sound and picture end within 0.1 s of each other; 190 MB; memory level at 105 to 110 MB; 15% of one core |
| Kliq killed while recording | The file plays; at most the last 4 seconds or so are missing |
| Computer sound and a made-up voice, 75 s with dozens of quick pauses | Both in one track without holes. A flash and a beep stay 77 to 106 ms apart from the first second to the last, which is the test player's own delay: written at the same moment, they are 0 ms apart in the file |
| The microphone itself on macOS | **Not run.** It needs the user's permission. The voice above came in at the point where the microphone's packets do |
| Quitting, or closing the recorded window | The recording is complete |
| Colors in a recording | Off by at most 3 of 255 in 24 flat patches |
| Kliq's bar, reminder and menu bar timer in a recording of the whole display | Not there |
| Hiding | A made-up page with six private details, read by Vision in the running app: all covered, no ink left, 0.18 s. Over 3,000 made-up secrets in generated pictures of many fonts and sizes: 98 to 100% read well enough to be found. 2880 × 1800: about 0.5 s; a dense capture 20,000 rows tall: 20 s |
| False finds | About 38,000 lines of documentation and code: 5, before the last small changes to the rules |
| Trimming | A 4.5 s recording made by Kliq, cut to 2 s: exactly the pictures of that part and 2,000 ms long. On generated recordings the cut is exact to the picture, sound included |
| Trimming, speed | 58 s of 1440p in about 1 s; an hour in 32 s with memory level at 45 MB; a picture while dragging in 5 to 6 ms at 1440p, 35 ms in 4K |
| GIF | 10 s of a mostly still editor 0.6 MB, of full-screen video 20 MB: smaller than every ffmpeg setting tried, at about the same quality. 60 s of video take 14 s |
| Auto-scroll | On a real page in Chrome on which one line goes sideways: found by itself and followed to its end, 1,800 to 3,568 columns. On a long page with a fixed header and sidebar: to the end, 8,262 rows |
| Playing a part of 2 seconds | In step with the clock to 3 ms, every picture the right one; in a still stretch the line moves at least every 51 ms. In the app it took 2.2 s from the click to the end. Playing sound has not been listened to |
| Tests | 370 pass (157 in `core`, 181 in `app`, 32 in `native`), and the programs in `tests/` for the mixer, the GIF writer, trimming, playing (all three systems) and reading words; `blood check` and `blood lint` are clean. On Linux 113, 85 and 24 pass; the rest draw, or are for macOS only |
| Disk image | 2.3 MB |

- One later run opened its first overlay in 119 ms, with a video playing and right after a new build; the middle was 47 ms.
- The time starts when Kliq gets the request, not when the key goes down: pressing keys from a program needs a permission this work didn't have. `Kliq --timing` prints the time for real key presses.
- The recording rows come from a copy of the app with a test driver, on made-up pictures and a quiet tone.
- One early run took 186 ms with a macOS dialog open, before Kliq prepared the capture system at start.
- The color difference comes from the display: a wide-gamut screen holds sRGB colors rounded to 8 bits in its own color space, and converting back can't undo that. On an sRGB display there should be none.

**Windows 11** (24 threads, RTX 3070, 3440 × 1440): overlay up in 70 to 83 ms in the middle, 102 to 173 ms the first time; captured colours exact; hiding six details 0.15 s; a part of 2,000 ms saved as 2,005 ms. Playing, on recordings made by `tests/clip_win_test.c`: every picture the right one and within 13 ms of its time up to 3440 × 1440, first picture after 0.05 to 0.24 s, and the sound on its way to the speakers 4 to 13 ms after its picture. The test passes with AddressSanitizer too. Text scrolling at 1,100 pixels a second is easy to read in a recording made by the app.

**Linux, in the container** (1600 × 1000, Openbox, GStreamer 1.26, no graphics card):

| What | Result |
|---|---|
| Self-check | Everything passes with a compositor. Without one, X11 can't give out single windows, so those two steps are skipped |
| Start of a capture to a visible overlay | Middle 28 to 31 ms, slowest 51 ms |
| Copied pixels | Greys and colors all exact |
| Recording with real key presses and clicks | Dragged area, clicked window and whole screen; the sound switch, Record and Stop buttons, the shortcut and Escape all work; the size, picture and sound are right |
| Tray (Xfce panel) | The icon turns red while recording, and its tooltip has the time |
| Kliq killed while recording | The file is complete, and each stretch between pauses is a file |
| Computer sound, microphone and pause | Switches and buttons by mouse; both sounds there from the first 50 ms; picture and sound equally long to 0.02 s, and to 0.08 s with all processors busy, which also leaves short holes in the sound |

| Playing | On recordings made by `tests/clip_linux_test.c`, with either encoder, also at 3440 × 1440: every picture the right one, in step with the clock to 3 ms, first picture after 0.05 to 0.33 s, the sound within 8 ms of its picture. Clean with the address and thread sanitizers. Against a make-believe sound device only |
| Text scrolling at 1,100 pixels a second | Easy to read in a recording made by the app, and in a part cut from it |
| Hiding | The same page as on macOS: all six details covered, no ink left, 0.53 s. Of 1,400 made-up secrets in generated pictures about 99% found, 76% with the settings for ordinary text |
| Trimming | 40 random parts begin and end at the nearest picture, sound in step within 0.1 ms, and nothing else in the files. A picture while dragging in 33 ms at 1080p; 58 minutes of 720p in 105 s |

**Omarchy 4.6.3** in a virtual machine (1920 × 1080, 8 cores, Hyprland 0.57, PipeWire 1.6, GStreamer 1.28, no graphics card): overlay up in 105 to 135 ms in the middle, slowest 160 to 205 ms, against 810 ms through the portal alone; copied colors exact, except where the virtual machine draws its pointer into the screen; Escape 7 of 7 times with another app in front; a part of 2,000 ms saved as 2,000 ms.

The container found four faults that compiling could not: the build script stopped on Blood's own compiler flags, killing Kliq cut the last seconds off a recording, the outline was a solid black box without a compositor, and a label in the recording bar wrapped with Linux's font. All are fixed.

## Milestones

| | Milestone | State |
|---|---|---|
| 0 | Prove the risky parts | macOS done, except Escape and the time from a real key press, which need a person. Windows done by the self-check |
| 1 | Everyday capture on macOS | Done |
| 2 | Editor | Done |
| 3 | Designer tools | Done |
| 4 | Scrolling capture | Done. Sticky headers are tested with generated images only; long repeated content is not tested, and Facebook itself only by the user |
| 5 | Windows | Runs on one PC; the row at the top says what was not tried |
| 6 | Linux | Runs under X11 and on Omarchy in a virtual machine; the row at the top says what was not tried |
| 7 | Release | GitHub builds and releases all three, without paid certificates, and Kliq updates itself; the rest below |

### 7. Release
- macOS: Developer ID signing, notarization, DMG. Needs the $99/year Apple Developer account. Until then other Macs refuse to open Kliq without an override.
- Windows: signed installer. Unsigned apps trigger SmartScreen warnings.
- Linux: the tar.gz carries `wgpu-native`; an AppImage is still to do.
- Website, trademark and domain check for "Kliq".
- Blood builds for processors from about 2013 on; set `BLOOD_CPU` for older ones.

## Is Blood the right choice?

**Yes, keep it.** The parts that could have ruled it out all work on macOS: the overlay, its speed, exact export and floating windows. The app is small and one codebase covers three systems.

The costs seen so far:
- The system parts are C and Objective-C, about 10100 lines. They sit behind one plain C interface that another language could reuse.
- The toolkit has gaps to work around: no crosshair pointer, 16 windows, and windows that need an explicit redraw after background work.
- Few people know Blood, and it changes between releases, so the version stays pinned.

Both other systems needed only small fixes on their first run, so Blood stays.

## Risks

| Risk | What we do |
|---|---|
| Blood is pre-alpha and its Windows support is experimental | Switchblade ships on all three platforms, which is encouraging. All three work here too. The compiler is pinned, and OS code sits behind a plain C interface we could reuse from another language |
| macOS ties screen recording permission to the app's signature | Solved for development: a local "Kliq Local Dev" certificate keeps the permission across rebuilds. The Developer ID release will ask once more |
| Images are limited to 16,384 pixels per side in Blood's renderer | Split tall scrolling captures into tiles for display and export |
| A canvas draws at most 256 strokes | Done: freehand lines are curves spread over several canvases |
| Wide-gamut and HDR displays can shift colors | Done: converted to sRGB and measured above. HDR is not tested |
| Blood's TLS is unaudited | No networking except for updates, which use the OS's own HTTPS |

## Decided

- Kliq is free and open source, under the MIT license.
- A Windows PC and a Linux machine are available for testing.
