# Kliq

A free, fast screenshot and screen recording app for macOS, Windows and Linux, written in [Blood](https://github.com/anomalyco/blood) 0.0.26. The design, what was measured and what is left are in [PLAN.md](PLAN.md).

**State:** works on macOS. The Windows version passes its self-check on one Windows 11 PC, but has seen little use by hand. The Linux version passes it under X11 and on Omarchy (Hyprland, Wayland) in a virtual machine, but hasn't run on a real Linux computer.

## Using it

Kliq lives in the menu bar or system tray. The shortcuts can be changed in Settings; on Windows and Linux they use Ctrl instead of ⌘.

| Shortcut | What it does |
|---|---|
| ⇧⌘2 | Capture an area, or click a window |
| ⇧⌘0 | Capture the last area again |
| ⇧⌘6 | Capture a window |
| ⇧⌘1 | Capture the display with the pointer |
| ⇧⌘7 | Copy text or a QR code from an area |
| ⇧⌘8 | Scrolling capture |
| ⌥⌘R | Record the screen; the same keys start and stop |
| ⇧⌘9 | Measure distances and pick a color |

**With a timer:** for an open menu or something you have to point at, choose "Capture with a timer" in Kliq's menu and 3, 5 or 10 seconds. The screen freezes when the time is up, and you pick the area then.

Escape cancels. A new capture waits on a small card in the corner of the screen for 10 seconds. Point at it to copy or save it, drag it into another app, or click it to open the editor, where you mark it up, then copy, save or pin it. In the editor, drag the picture button next to the tools to put it into another app. Under "After capture", Settings can also open the editor straight away, or copy or save without asking.

**Marking up:** each tool has a letter. O draws a circle, or an ellipse if you drag it wider. S is the spotlight: it dims everything but the part you drag over, and you can add more than one.

**Hide private details:** press the crossed-out eye at the top of the editor, or ⇧⌘H. Kliq reads the picture on your computer and puts a solid cover over email addresses, card, phone and social security numbers, passwords and keys. Click one and press Delete to take it away, or undo them all at once. It misses some, above all names, addresses and anything it can't read, so look the picture over before you share it. On Windows it also covers text the system could not read. A long scrolling capture can take 20 seconds.

**Scrolling capture:** pick an area or click a window, scroll down, up or sideways, then press Done. Or press Auto-scroll: Kliq scrolls to the end of the page and finishes by itself. Move the pointer away to pause it; feeds without an end go on until you press Done. On macOS this needs Kliq turned on under System Settings > Privacy & Security > Accessibility, and Kliq asks for it the first time. A small preview beside it shows the picture grow. Sidebars that stand still are left out of the picture. A video taller than the area can show a seam.

**Recent captures** in the menu holds the last 20 for a week and opens them with their marks still editable. They stay on this computer, in a folder only you can read, and include the original pixels under anything you blurred, covered or cut off. Settings changes how long they stay or turns them off; turning them off deletes them.

**Recording** takes an area, a window or, with Return, the whole screen, with the computer's sound, your microphone or both if you like, and saves an MP4 in the save folder.

- **Microphone:** turn it on in the bar before you press Record. The first time, macOS asks whether Kliq may use it. With both on, wear headphones, or the microphone also picks up what the speakers play.
- **Pause** is in the bar and in Kliq's menu. What happens in a pause is left out of the video, and the icon turns orange. The microphone stays on in a pause, so the system still shows it in use, but nothing of it is kept.

- While it runs, the menu bar shows a red icon with the time. Kliq asks after 10 minutes, and then every half hour, whether you meant to keep going. On macOS and Windows none of this is in the video.
- The computer stays awake. When less than 1 GB is free, Kliq stops and saves what it has.
- If Kliq or the computer crashes, the file still plays, up to the last few seconds.

**Trimming:** press Trim on the card that appears after a recording, or pick one under "Trim a recording" in Kliq's menu, which has the last ten in the save folder. Drag either end of the film strip, or use the arrow keys, with Shift for a whole second. Drag the middle of the yellow box to move it as a whole; click in it to see a moment. Play or the space bar plays the part you keep, with its sound.

- **Save** writes the part to a new MP4 next to the recording, which stays as it is. Nothing you cut off is in the new file.
- **Save as GIF** makes a GIF without sound, at most 15 pictures a second and 960 pixels wide or high. Ten seconds take about 0.6 MB when little moves and 20 MB for full-screen video.

## macOS

You need macOS 15 or later on Apple silicon, the Xcode Command Line Tools and Blood 0.0.26.

```sh
scripts/bootstrap-mac.sh   # once: a local certificate, so macOS remembers the permission
scripts/make-dmg.sh        # builds build/Kliq.app and dist/Kliq-0.1.0.dmg
```

Open the disk image, drag Kliq to Applications and start it. The first time, turn on Kliq in System Settings > Privacy & Security > Screen & System Audio Recording, then start it again.

## Windows

You need 64-bit Windows 10 or 11, [LLVM](https://github.com/llvm/llvm-project/releases) with Clang and lld, Visual Studio Build Tools with the C++ desktop workload, and [Blood 0.0.26](https://github.com/anomalyco/blood/blob/v0.0.26/docs/windows-bootstrap.md).

```powershell
pwsh -File scripts\build-windows.ps1
build\windows\Kliq\Kliq.exe
```

Copying text needs a Windows language with text recognition, which most have. Recording needs Media Foundation, which the N editions of Windows lack until you add the Media Feature Pack. A recorded window is taken from the screen, so anything in front of it is in the video too.

## Linux

You need Blood 0.0.26, Clang 19 or newer, a Vulkan driver and [wgpu-native 29](https://github.com/gfx-rs/wgpu-native/releases). On Debian or Ubuntu:

```sh
sudo apt install clang-19 libglib2.0-dev libxcb1-dev libxcb-randr0-dev libxcb-shm0-dev libxcb-composite0-dev \
  libpng-dev libwayland-dev libxkbcommon-dev libfreetype-dev libharfbuzz-dev libfontconfig-dev libdbus-1-dev \
  mesa-vulkan-drivers tesseract-ocr
CLANG=clang-19 WGPU_NATIVE=/path/to/unpacked/wgpu-native scripts/build-linux.sh
tar -xf dist/kliq-*.tar.gz -C /tmp && /tmp/kliq-*/install.sh
```

Recording needs GStreamer 1.18 or newer; on Debian or Ubuntu `sudo apt install gstreamer1.0-tools gstreamer1.0-plugins-{base,good,bad,ugly} gstreamer1.0-libav gstreamer1.0-pipewire`. Linux can't leave Kliq's own windows out of a video, so they go beside the recorded area or on another display. When the whole of a single display is recorded, only the red tray icon shows that it runs, and there is no reminder. A recorded window is the part of the screen where it was at the start. Going on after a pause takes a moment, and after a crash each stretch between pauses is a file of its own.

What differs by desktop:

- **Wayland:** Kliq's windows run through XWayland. Reading the screen and shortcuts go through the desktop's portals, which ask for your approval. Install Kliq with `install.sh`: for a program that isn't installed the desktop asks before every capture. Picking windows and Auto-scroll are not available. Scrolling by hand works on desktops with wlroots' screencopy protocol, such as Hyprland and Sway, and not on GNOME and KDE. The desktop asks which screen to share for each recording: pick the one with your area.
- **Hyprland and Omarchy:** they leave all keys to their own settings, so Kliq's shortcuts do nothing until you add them there. On Omarchy put such lines in `~/.config/hypr/bindings.lua`; the words after `--do` are `area`, `repeat`, `window`, `display`, `text`, `scroll`, `record` and `measure`:

  ```lua
  o.bind("CTRL + SHIFT + 2", "Kliq: capture an area", "kliq --do area")
  o.bind("CTRL + ALT + R", "Kliq: record the screen", "kliq --do record")
  ```
- **No shortcut portal** (GNOME before 48): add shortcuts in the desktop's keyboard settings that run `kliq --do area`, or `repeat`, `window`, `display`, `text`, `scroll`, `record`, `measure`.
- **X11 without a compositor:** there is no outline around the area being recorded or scrolled, and a captured window shows whatever covers it.
- **No tray** (plain GNOME): start Kliq again to open Settings, or right-click its icon in the app menu.

## Checking a build

```sh
blood check && blood lint && blood test kliq_core && blood test kliq_native && blood test kliq
cc -std=c23 -Inative tests/mix_test.c native/mix.c -lm -o /tmp/mix && /tmp/mix    # the sound mixer
cc -std=c23 -Inative tests/gif_test.c native/gif.c -lm -o /tmp/gif && /tmp/gif    # the GIF writer
```

`tests/clip_mac_test.m` (trimming) and `tests/ocr_test.m` (words and their places) are for macOS, `tests/clip_win_test.c` (playing) is for Windows and `tests/clip_linux_test.c` (playing and trimming) for Linux; the command that builds each is in its first lines.

With no other Kliq running, this runs the real app through its main jobs on the real screen and prints what passed. It takes about 20 seconds, uses the clipboard, and saves pictures of Kliq's own test pattern in the folder you name, which must exist:

```sh
build/Kliq.app/Contents/MacOS/Kliq --check /tmp/kliq-check    # macOS
build/linux/kliq --check /tmp/kliq-check                      # Linux
```

```powershell
mkdir C:\Temp\kliq-check
Start-Process -Wait build\windows\Kliq\Kliq.exe -ArgumentList '--check','C:/Temp/kliq-check' -RedirectStandardError C:\Temp\kliq-check\report.txt
Get-Content C:\Temp\kliq-check\report.txt
```

To check scrolling and recording as well, add an area of the first display as `X,Y,W,H` in points, with something in it that scrolls slowly by itself. It keeps a 4-second video of that area, with a pause in the middle that must not be in it, trims it and makes a GIF; with `display` after it, also one of the whole screen, which shows whatever is on it. With `auto` after it, Kliq scrolls what is in the area itself, and with `mic` the video includes the microphone, once Kliq is allowed to use it.

Then try by hand what it can't press or see: the shortcuts, Escape, the tray menu, both dialogs, dragging a pin, a second display with another scale, and unplugging a display.

## Licenses

Third-party software and its notices are in [THIRD-PARTY.md](THIRD-PARTY.md).
