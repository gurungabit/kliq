<div align="center">

<img src="assets/Kliq.png" width="112" alt="">

# Kliq

**Screenshots and screen recordings, quick and simple.**<br>
Free for macOS, Windows and Linux.

[![Build](https://github.com/gurungabit/kliq/actions/workflows/build.yml/badge.svg)](https://github.com/gurungabit/kliq/actions/workflows/build.yml)
[![Release](https://img.shields.io/github/v/release/gurungabit/kliq)](https://github.com/gurungabit/kliq/releases/latest)

[Download](https://github.com/gurungabit/kliq/releases/latest) · [Guide](docs/GUIDE.md) · [Build it yourself](docs/BUILDING.md)

<img src="docs/images/editor.png" width="800" alt="Kliq's editor with a marked-up screenshot on a blue gradient, and the choices for backgrounds">

</div>

## What it does

- **Capture** an area, a window, a whole display or a long page that scrolls, right away or after a timer.
- **Mark up** with arrows, shapes, text, numbered steps, a highlighter and a spotlight. Blur, pixelate, crop, or pin a picture on top of your other windows. Every mark can be moved, resized and restyled later.
- **Add a background**: a gradient or plain color, with padding, round corners and a shadow.
- **Find it again** in the capture history, which has every capture and recording in one panel and searches the words inside screenshots.
- **Hide private details** with one button: it covers email addresses, card and phone numbers, passwords and keys.
- **Copy text and QR codes** straight from the screen.
- **Record** an area, a window or the whole screen, with the computer's sound and your microphone. Pause when you like, and Kliq reminds you if you forget it is running.
- **Trim** a recording, or turn it into a GIF.
- **Measure** distances and pick colors.

| Hide private details | Trim a recording |
|---|---|
| <img src="docs/images/editor-hide.png" alt="An account page and a terminal with the email address, phone number, card number and keys covered"> | <img src="docs/images/trim-part.png" alt="The trim window with part of the film strip selected"> |

<div align="center">

<img src="docs/images/history.png" width="800" alt="The capture history with screenshots and a recording, sorted by day">

</div>

**Your screen stays yours.** Kliq has no account, no cloud and no tracking, and text recognition runs on your computer. It goes online for one thing: asking GitHub whether there is a newer version, and fetching it. You can turn that off in Settings.

## Install

Get the file for your system from the [latest release](https://github.com/gurungabit/kliq/releases/latest). Kliq isn't signed with a paid certificate yet, so macOS and Windows warn you before the first start.

**macOS 15 or later, Apple silicon**
1. Open the `.dmg` and drag Kliq to Applications.
2. Open Kliq. macOS refuses the first time: go to System Settings > Privacy & Security and choose **Open Anyway**.
3. Turn on Kliq under Privacy & Security > Screen & System Audio Recording, then start it again.

**Windows 10 or 11, 64-bit**
1. Unpack the `.zip` where you want to keep it and start `Kliq.exe`.
2. If SmartScreen appears, choose **More info**, then **Run anyway**.

**Linux, x86-64 or ARM64**

```sh
tar -xf kliq-*-linux-*.tar.gz
./kliq-*/install.sh    # for your user only; --remove takes it away again
```

It needs a Vulkan driver and a recent system, such as Ubuntu 24.04, Debian 13 or Arch. Install GStreamer to record and Tesseract to copy text. **On Omarchy and Hyprland**, add the shortcuts to your own key settings; the guide has [the lines to copy](docs/GUIDE.md#linux).

**Updates**

Kliq looks for a new version after it starts and then every hour, and shows a card when there is one. **Update** installs it and starts Kliq again, once your open screenshots and recordings are done. In Settings you can have it download updates by itself, or not look at all. Version 0.1.0 can't do this yet, so install a newer one over it by hand.

## Shortcuts

Kliq lives in the menu bar or system tray. You can change every shortcut in Settings.

| macOS | Windows and Linux | |
|---|---|---|
| ⇧⌘2 | Ctrl+Shift+2 | Capture an area, or click a window |
| ⇧⌘0 | Ctrl+Shift+0 | Capture the last area again |
| ⇧⌘6 | Ctrl+Shift+6 | Capture a window |
| ⇧⌘1 | Ctrl+Shift+1 | Capture the display with the pointer |
| ⇧⌘8 | Ctrl+Shift+8 | Scrolling capture |
| ⇧⌘7 | Ctrl+Shift+7 | Copy text or a QR code |
| ⇧⌘H | Ctrl+Shift+H | Capture history |
| ⌥⌘R | Ctrl+Alt+R | Start or stop recording |
| ⇧⌘9 | Ctrl+Shift+9 | Measure, or pick a color |

Escape cancels. A new capture waits on a small card in the corner: copy it, save it, drag it into another app, or click it to mark it up.

## How finished is it?

Kliq is young. These are the known gaps:

- **macOS** has had the most use.
- **Windows** passes its checks on one Windows 11 computer.
- **Linux** passes them on X11 and on Omarchy, in a virtual machine. It hasn't run on a real Linux computer yet, nor on GNOME or KDE. On Wayland it can't pick single windows.
- **Hiding private details** misses some, above all names and addresses. Look a picture over before you share it.

Something wrong? [Open an issue](https://github.com/gurungabit/kliq/issues).

## How it's made

One codebase for three systems, written in [Blood](https://github.com/anomalyco/blood), with a thin layer of C for each system. [PLAN.md](PLAN.md) has the design, the reasons behind it and what was measured; [BUILDING.md](docs/BUILDING.md) explains how to build, test and release it.

## License

Kliq is free and open source under the [MIT license](LICENSE). The software it includes keeps its own licenses, listed in [THIRD-PARTY.md](THIRD-PARTY.md).
