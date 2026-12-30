# Building Kliq

Kliq is written in [Blood](https://github.com/anomalyco/blood) 0.0.26. The scripts can be run from any folder.

## macOS

You need macOS 15 or later on Apple silicon, the Xcode Command Line Tools and Blood 0.0.26.

```sh
scripts/bootstrap-mac.sh   # once: a local certificate, so macOS remembers the permission
scripts/make-dmg.sh        # builds build/Kliq.app and dist/Kliq-VERSION.dmg
```

## Windows

You need 64-bit Windows 10 or 11, [LLVM](https://github.com/llvm/llvm-project/releases) with Clang and lld, Visual Studio Build Tools with the C++ desktop workload, and [Blood 0.0.26](https://github.com/anomalyco/blood/blob/v0.0.26/docs/windows-bootstrap.md).

```powershell
pwsh -File scripts\build-windows.ps1
build\windows\Kliq\Kliq.exe
```

## Linux

You need Blood 0.0.26, Clang 19 or newer, a Vulkan driver and [wgpu-native 29](https://github.com/gfx-rs/wgpu-native/releases). On Debian or Ubuntu:

```sh
sudo apt install clang-19 libglib2.0-dev libxcb1-dev libxcb-randr0-dev libxcb-shm0-dev libxcb-composite0-dev \
  libpng-dev libwayland-dev libxkbcommon-dev libfreetype-dev libharfbuzz-dev libfontconfig-dev libdbus-1-dev \
  mesa-vulkan-drivers tesseract-ocr
CLANG=clang-19 WGPU_NATIVE=/path/to/unpacked/wgpu-native scripts/build-linux.sh
tar -xf dist/kliq-*.tar.gz -C /tmp && /tmp/kliq-*/install.sh
```

## Checking a build

```sh
blood check && blood lint && blood test kliq_core && blood test kliq_native && blood test kliq
cc -std=c23 -Inative tests/mix_test.c native/mix.c -lm -o /tmp/mix && /tmp/mix    # the sound mixer
cc -std=c23 -Inative tests/gif_test.c native/gif.c -lm -o /tmp/gif && /tmp/gif    # the GIF writer
```

`tests/clip_mac_test.m` (trimming) and `tests/ocr_test.m` (words and their places) are for macOS, `tests/clip_win_test.c` (playing) is for Windows and `tests/clip_linux_test.c` (playing and trimming) for Linux; the command that builds each is in its first lines. `tests/clipboard_linux.sh` and `tests/clipboard_win_test.c` copy a file and read it back; they use the clipboard, so run the first under `xvfb-run -a`.

With no other Kliq running, this runs the real app through its main jobs on the real screen and prints what passed. It takes about 30 seconds, uses the clipboard, and saves pictures of Kliq's own test pattern in the folder you name, which must exist:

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

## Trying out updates

A copy run from `build` never replaces itself; it opens the release page instead. To try an update, copy the app elsewhere and start it with `KLIQ_UPDATE_FEED=http://127.0.0.1:PORT/feed.json`: a list like the one from `https://api.github.com/repos/gurungabit/kliq/releases`, whose files are on the same address. Kliq takes no other address. `tests/update_linux.sh` runs the Linux part of an update by itself.

## Releases

`.github/workflows/build.yml` builds and tests every push to `main` and every pull request on macOS, Windows and Linux. To release, put a new number in `VERSION` and in `core/release.blood`, add its section to `CHANGELOG.md`, and push to `main`. Kliq shows the lines of that section to people who are offered the update. Then, once all systems have passed, the workflow makes the release with that number, its files and their hashes. A number that is out already is left alone.

The macOS builds of releases are signed with a self-signed certificate, "Kliq Releases", whose key exists only as the repository secrets `MAC_SIGNING_KEY` and `MAC_SIGNING_PASSWORD`. macOS ties the Screen Recording permission to it, and Kliq on macOS only lets a version signed with the same certificate take its place. If the key is ever lost or gets out, make a new one, change its hash in the workflow, and tell people to install that version by hand and allow it again. Pull requests are built without the key.
