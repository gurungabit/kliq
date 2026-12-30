# Kliq guide

The shortcuts are in the [README](../README.md#shortcuts). This page has the details.

## Capturing

**With a timer:** for an open menu or something you have to point at, choose "Capture with a timer" in Kliq's menu and 3, 5 or 10 seconds. The screen freezes when the time is up, and you pick the area then.

**After a capture:** it waits on a small card in the corner of the screen for 10 seconds. Point at it to copy or save it, drag it into another app, or click it to open the editor, where you mark it up, then copy, save or pin it. In the editor, drag the picture button next to the tools to put it into another app. Under "After capture", Settings can also open the editor straight away, or copy or save without asking.

## Marking up

**Tools:** each tool has a letter. O draws a circle, or an ellipse if you drag it wider. S is the spotlight: it dims everything but the part you drag over, and you can add more than one.

**Changing a mark:** a new mark stays selected. Drag its handles to reshape it, or the mark itself to move it. Drag the middle of an arrow to bend it.

| Key | |
|---|---|
| Shift while dragging | Keeps squares, circles and 45° lines |
| ⌥, or Alt, while dragging | Draws from the middle, or drags a copy |
| Arrow keys | Move by one point, with Shift by ten |
| ⌘D | Copies the mark |
| ⌘] and ⌘[ | Bring it forward, send it back |

On Windows and Linux, use Ctrl instead of ⌘.

**Style:** the dot at the end of the tools shows what the tool or the selected mark can use, such as color, size, fill, a label behind text, or how strong a blur is. For numbered steps it also has the next number; click it to start again at 1. The eyedropper takes a color from the picture and keeps it beside the others. Kliq remembers your last style.

**Text:** Shift+Enter starts a new line, and Enter finishes. Double-click a text to change it; empty it to remove it.

**Crop** shows the whole picture. Drag the frame, its edges or its corners, with Shift to keep the proportions. Enter applies it, Escape cancels, and Reset brings everything back. You can widen a crop again later.

**Background** puts the picture on a gradient or a plain color, with padding, round corners and a shadow. Kliq remembers your last look, but new captures start without one.

**Hide private details:** press the crossed-out eye at the top of the editor, or ⇧⌘P. Kliq reads the picture on your computer and puts a solid cover over email addresses, card, phone and social security numbers, passwords and keys. Click one and press Delete to take it away, or undo them all at once. It misses some, above all names, addresses and anything it can't read, so look the picture over before you share it. On Windows it also covers text the system could not read. A long scrolling capture can take 20 seconds.

## Scrolling, history and recording

**Scrolling capture:** pick an area or click a window, scroll down, up or sideways, then press Done. Or press Auto-scroll: Kliq scrolls to the end of the page and finishes by itself. Move the pointer away to pause it; feeds without an end go on until you press Done. On macOS this needs Kliq turned on under System Settings > Privacy & Security > Accessibility, and Kliq asks for it the first time. A small preview beside it shows the picture grow. Sidebars that stand still are left out of the picture. A video taller than the area can show a seam.

**Capture history** (⇧⌘H, or Ctrl+Shift+H) shows your captures and the recordings in your save folder, newest first. Captures open with their marks still editable. Point at a picture for its buttons, or drag it into another app. The panel closes when you go to another app, unless you pin it.

| Key | |
|---|---|
| Arrow keys, Enter | Choose, open |
| ⌘C | Copies. With several selected, only the last one you picked |
| ⌘F | Searches the words inside screenshots and the names of recordings |
| ⌘E | Switches between one row and all days |
| Delete, ⌘Z | Deletes a capture, brings it back. Once the panel closes, it is gone |
| Escape | Closes |

On Windows and Linux, use Ctrl instead of ⌘.

- Captures stay for a week, up to 500 of them or 2 GB. Settings changes how long, or turns the history off, which deletes them.
- They stay on this computer, in a folder only you can read, with the words Kliq found in them. They include the original pixels under anything you blurred, covered or cut off.
- Kliq never deletes recordings.
- ⇧⌘H means something else in some apps, such as "Home" in Finder and Safari. While Kliq runs, it gets the key; you can choose another one in Settings.

**Recording** takes an area, a window or, with Return, the whole screen, with the computer's sound, your microphone or both if you like, and saves an MP4 in the save folder.

- **Microphone:** turn it on in the bar before you press Record. The first time, macOS asks whether Kliq may use it. With both on, wear headphones, or the microphone also picks up what the speakers play.
- **Pause** is in the bar and in Kliq's menu. What happens in a pause is left out of the video, and the icon turns orange. The microphone stays on in a pause, so the system still shows it in use, but nothing of it is kept.
- While it runs, the menu bar shows a red icon with the time. Kliq asks after 10 minutes, and then every half hour, whether you meant to keep going. On macOS and Windows none of this is in the video.
- The computer stays awake. When less than 1 GB is free, Kliq stops and saves what it has.
- If Kliq or the computer crashes, the file still plays, up to the last few seconds.

**Trimming:** press Trim on the card that appears after a recording, or pick one under "Trim a recording" in Kliq's menu, which has the last ten in the save folder. Drag either end of the film strip, or use the arrow keys, with Shift for a whole second. Drag the middle of the yellow box to move it as a whole; click in it to see a moment. Play or the space bar plays the part you keep, with its sound.

- **Save** writes the part to a new MP4 next to the recording, which stays as it is. Nothing you cut off is in the new file.
- **Save as GIF** makes a GIF without sound, at most 15 pictures a second and 960 pixels wide or high. Ten seconds take about 0.6 MB when little moves and 20 MB for full-screen video.

## Windows

Copying text needs a Windows language with text recognition, which most have. Recording needs Media Foundation, which the N editions of Windows lack until you add the Media Feature Pack. A recorded window is taken from the screen, so anything in front of it is in the video too.

## Linux

Recording needs GStreamer 1.18 or newer; on Debian or Ubuntu `sudo apt install gstreamer1.0-tools gstreamer1.0-plugins-{base,good,bad,ugly} gstreamer1.0-libav gstreamer1.0-pipewire`. Linux can't leave Kliq's own windows out of a video, so they go beside the recorded area or on another display. When the whole of a single display is recorded, only the red tray icon shows that it runs, and there is no reminder. A recorded window is the part of the screen where it was at the start. Going on after a pause takes a moment, and after a crash each stretch between pauses is a file of its own.

What differs by desktop:

- **Wayland:** Kliq's windows run through XWayland. Reading the screen and shortcuts go through the desktop's portals, which ask for your approval. Install Kliq with `install.sh`: for a program that isn't installed the desktop asks before every capture. Picking windows and Auto-scroll are not available. Scrolling by hand works on desktops with wlroots' screencopy protocol, such as Hyprland and Sway, and not on GNOME and KDE. The desktop asks which screen to share for each recording: pick the one with your area.
- **Hyprland and Omarchy:** they leave all keys to their own settings, so Kliq's shortcuts do nothing until you add them there. On Omarchy put such lines in `~/.config/hypr/bindings.lua`; the words after `--do` are `area`, `repeat`, `window`, `display`, `text`, `scroll`, `record`, `measure` and `history`:

  ```lua
  o.bind("CTRL + SHIFT + 2", "Kliq: capture an area", "kliq --do area")
  o.bind("CTRL + ALT + R", "Kliq: record the screen", "kliq --do record")
  ```
- **No shortcut portal** (GNOME before 48): add shortcuts in the desktop's keyboard settings that run `kliq --do area`, or `repeat`, `window`, `display`, `text`, `scroll`, `record`, `measure`, `history`.
- **X11 without a compositor:** there is no outline around the area being recorded or scrolled, and a captured window shows whatever covers it.
- **No tray** (plain GNOME): start Kliq again to open Settings, or right-click its icon in the app menu.
