# Kliq

A free, fast screenshot app for macOS, Windows and Linux, written in [Blood](https://github.com/anomalyco/blood) 0.0.26. The design, what was measured and what is left are in [PLAN.md](PLAN.md).

**State:** works on macOS. The Windows and Linux versions are written but have never run.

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
| ⇧⌘9 | Measure distances and pick a color |

Escape cancels. A capture opens in the editor, where you mark it up, then copy, save or pin it. To put it into another app, drag the picture button next to the tools. Settings can also have Kliq copy or save each capture straight away, without the editor.

**Recent captures** in the menu holds the last 20 for a week and opens them with their marks still editable. They stay on this computer, in a folder only you can read, and include the original pixels under anything you blurred or cut off. Settings changes how long they stay or turns them off; turning them off deletes them.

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

Copying text needs a Windows language with text recognition, which most have.

## Linux

You need Blood 0.0.26, Clang 19 or newer, a Vulkan driver and [wgpu-native 29](https://github.com/gfx-rs/wgpu-native/releases). On Debian or Ubuntu:

```sh
sudo apt install clang-19 libglib2.0-dev libxcb1-dev libxcb-randr0-dev libxcb-shm0-dev libxcb-composite0-dev \
  libpng-dev libwayland-dev libxkbcommon-dev libfreetype-dev libharfbuzz-dev libfontconfig-dev libdbus-1-dev \
  mesa-vulkan-drivers tesseract-ocr
CLANG=clang-19 WGPU_NATIVE=/path/to/unpacked/wgpu-native scripts/build-linux.sh
tar -xf dist/kliq-*.tar.gz -C /tmp && /tmp/kliq-*/install.sh
```

What differs by desktop:

- **Wayland:** Kliq's windows run through XWayland. Reading the screen and shortcuts go through the desktop's portals, which ask for your approval. Window picking and scrolling capture are not available.
- **No shortcut portal** (GNOME before 48): add shortcuts in the desktop's keyboard settings that run `kliq --do area`, or `repeat`, `window`, `display`, `text`, `measure`.
- **No tray** (plain GNOME): start Kliq again to open Settings, or right-click its icon in the app menu.

## Checking a build

```sh
blood check && blood lint && blood test kliq_core && blood test kliq
```

With no other Kliq running, this runs the real app through its main jobs on the real screen and prints what passed. It takes about 15 seconds, uses the clipboard, and saves pictures of Kliq's own test pattern in the folder you name, which must exist:

```sh
build/Kliq.app/Contents/MacOS/Kliq --check /tmp/kliq-check    # macOS
build/linux/kliq --check /tmp/kliq-check                      # Linux
```

```powershell
mkdir C:\Temp\kliq-check
Start-Process -Wait build\windows\Kliq\Kliq.exe -ArgumentList '--check','C:/Temp/kliq-check' -RedirectStandardError C:\Temp\kliq-check\report.txt
Get-Content C:\Temp\kliq-check\report.txt
```

Then try by hand what it can't press or see: the shortcuts, Escape, the tray menu, both dialogs, dragging a pin, a second display with another scale, and unplugging a display.

## Licenses

Third-party software and its notices are in [THIRD-PARTY.md](THIRD-PARTY.md).
