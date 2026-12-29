# Kliq plan

A fast screenshot app like Shottr, for macOS, Windows and Linux. Written in Blood 0.0.26. Free, as a direct download.

Status: planning. Nothing is built yet.

## How it works for the user

1. Kliq sits in the menu bar or system tray.
2. A hotkey freezes the screen. You drag an area, click a window, or take the whole display.
3. The capture opens in a small editor. Mark it up, then copy, save or pin it.

## Version 1

| Feature | Details |
|---|---|
| Capture | Area, window, full display; multiple displays and mixed scaling |
| Scrolling capture | You scroll, Kliq stitches the frames into one image |
| Annotate | Arrow, box, line, text, freehand, highlight, pixelate, blur, crop, undo/redo |
| OCR and QR | Select an area, text goes to the clipboard |
| Pin | Screenshot floats above other windows |
| Ruler | Arrow keys measure the gap between edges under the pointer |
| Color picker | Magnifier; copy the color as hex |
| Output | Copy, save to a chosen folder, PNG or JPEG |
| Settings | Hotkeys, save folder, format, launch at login |

**Not in version 1:** screen recording, cloud upload, accounts, gradient backgrounds, object removal, automatic scrolling, mobile.

## Where each piece comes from

Two sources, both MIT-licensed:

- **Blood's own libraries**, v0.0.26. The macOS build was tested here: a test window compiled and rendered to a PNG.
- **[Switchblade](https://github.com/anomalyco/switchblade)**, a launcher written in Blood that ships on macOS, Windows and Linux and uses the same compiler version. Read at commit `eb0dbc1`; not built or run here.

| Need | macOS | Windows | Linux |
|---|---|---|---|
| Windows and GPU drawing | Blood | Blood | Blood, plus `wgpu-native` |
| Floating windows | Blood | Blood | X11: Blood. Wayland: only where layer-shell exists, so not GNOME |
| Global hotkeys | Blood | Blood | Adapt Switchblade: X11 key grab and Wayland portal |
| Image clipboard | Blood | Blood | Adapt Switchblade: needs `wl-copy` or `xclip` installed |
| Save dialog | Blood | Blood | **Write**: file chooser portal |
| Screen capture | **Write**: ScreenCaptureKit | Adapt Switchblade: its color picker already freezes the whole desktop | **Write**: X11, Wayland Screenshot portal |
| Tray icon | Adapt Switchblade | Adapt Switchblade | **Write**: StatusNotifierItem |
| OCR | Adapt Switchblade: Vision | Adapt Switchblade: Windows.Media.Ocr | Adapt Switchblade: needs `tesseract` installed |
| QR codes | **Write**: `quirc`, a small C library, on all three | same | same |
| PNG and JPEG | Blood | Blood | Blood |
| Signing and packaging | Adapt Switchblade: local certificate, notarized DMG | Adapt Switchblade: installer | Adapt Switchblade: AppImage |

Switchblade's own screen capture on macOS and Linux runs other tools (`screencapture`, `grim`, `flameshot` and similar). That's fine for a launcher, but Kliq needs the raw pixels to freeze the screen, so we write those two.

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
- **OS features are Blood services.** `app` asks for `Capture`, `Tray` and `Ocr`, and tests provide fakes, so most of the app can be tested without a screen.
- **Edits don't change the original.** A document is the captured image plus a list of annotations, which makes undo simple.
- **One renderer.** Export draws the document through the same UI renderer as the editor, off screen, so the saved file matches what you saw.
- **Scrolling capture is manual.** Kliq grabs frames while you scroll and matches overlapping rows. It needs no permission to control other apps.
- **Check the UI off screen.** Like Switchblade, Kliq gets a headless mode that renders any view to a PNG with demo data, for tests and review.
- **Pin the compiler** to 0.0.26 and upgrade on purpose, because Blood breaks compatibility between releases.

## Milestones

### 0. Prove the risky parts
macOS: hotkey, capture, overlay, drag, PNG on the clipboard. Windows: capture and overlay only.

Done when:
- The overlay covers the menu bar, other apps' full-screen windows and every display, and Escape closes it.
- The copied PNG matches the screen pixel for pixel on a Retina display.
- Hotkey to visible overlay is measured. Target: under 200 ms.
- Off-screen export works at full resolution.

If the overlay or export can't be made to work, we revisit the choice of Blood here, before building more.

### 1. Everyday capture on macOS
Tray menu, area, window and display capture, copy, save, settings, permission screen, `.app` bundle.

### 2. Editor
Annotations, crop, undo, zoom, export.

### 3. Designer tools
OCR, QR, pin, ruler, color picker.

### 4. Scrolling capture
Stitching in `core`, tested by cutting tall images into overlapping frames and checking they rebuild exactly. Then sticky headers, repeated content and uneven scrolling.

### 5. Windows
Adapt Switchblade's Windows code for capture, tray and OCR, then test on real hardware with mixed display scaling.

### 6. Linux
X11 first, then Wayland. On GNOME Wayland, apps can't keep a window on top or place it, so pinning will be limited.

### 7. Release
- macOS: Developer ID signing, notarization, DMG. Needs the $99/year Apple Developer account.
- Windows: signed installer. Unsigned apps trigger SmartScreen warnings.
- Linux: AppImage that includes `wgpu-native`.
- Update check, website, trademark and domain check for "Kliq".

## Risks

| Risk | What we do |
|---|---|
| Blood is pre-alpha and its Windows support is experimental | Switchblade ships on all three platforms, which is encouraging. Milestone 0 still tests macOS and Windows; compiler is pinned; OS code sits behind a plain C interface we could reuse from another language |
| macOS ties screen recording permission to the app's signature, and this Mac has no signing certificate, so rebuilds may ask again | Create a local signing certificate in milestone 0, as Switchblade's `bootstrap.sh` does |
| Images are limited to 16,384 pixels per side in Blood's renderer | Split tall scrolling captures into tiles for display and export |
| A canvas draws at most 256 strokes | Draw long freehand lines as triangle meshes |
| Wide-gamut and HDR displays can shift colors | Convert to sRGB in version 1 and test the color picker against known values |
| Blood's TLS is unaudited | No networking in version 1 except the update check, which uses the OS's own HTTPS |

## Decided

- Kliq is free.
- A Windows PC and a Linux machine are available for testing.

## Open questions

1. Is Wayland required for the first Linux release? Working assumption: X11 first, Wayland after.
