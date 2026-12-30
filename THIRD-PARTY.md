# Third-party software in Kliq

| What | Used for | License | Source |
|---|---|---|---|
| Blood 0.0.26: runtime, standard library and the `ui`, `ui.app`, `ui.tokens` and `image` packages with what they depend on | The whole app | MIT | https://github.com/anomalyco/blood, commit `5e39bf1df33b6f948a10ad29dc8060682bf0233d` |
| Switchblade | `native/win/ocr_win.c` is partly adapted from its Windows text recognition; `scripts/bootstrap-mac.sh` follows its certificate script | MIT | https://github.com/anomalyco/switchblade, commit `eb0dbc139ea8078896e4154e3a2c0eee7c6b66f1` |
| quirc | Reading QR codes (`native/quirc/`) | ISC | https://github.com/dlbeer/quirc, commit `92ebeb5430247769c13c7836e6855fd75b75c850` |

Blood includes work by others. Its own list is in `licenses/blood-notices.md`.

On Linux, Kliq also uses these libraries. They are not part of this repository:

| What | License | How |
|---|---|---|
| wgpu-native 29 | MIT or Apache 2.0 | Its library is copied into the Linux package; its notice is in `licenses/wgpu-native.txt` |
| GLib and GIO | LGPL 2.1 or later | The system's own |
| libxcb, libpng, FreeType, HarfBuzz, Fontconfig, Wayland, xkbcommon, D-Bus | Permissive licenses (D-Bus: AFL 2.1 or GPL 2) | The system's own |
| GStreamer, with the encoder it finds: x264 (GPL 2 or later), OpenH264 (BSD) or the graphics driver's | LGPL 2.1 or later | A separate program for screen recording, if the user installs it |
| PulseAudio's client library, or PipeWire's in its place | LGPL 2.1 or later | The system's own, loaded to play a recording's sound if it is there |
| Tesseract | Apache 2.0 | A separate program, if the user installs it |

## Blood and Switchblade

> MIT License
>
> Copyright (c) 2026 Anomaly
>
> Permission is hereby granted, free of charge, to any person obtaining a copy
> of this software and associated documentation files (the "Software"), to deal
> in the Software without restriction, including without limitation the rights
> to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
> copies of the Software, and to permit persons to whom the Software is
> furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all
> copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
> IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
> FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
> LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
> OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
> SOFTWARE.

## quirc

> quirc -- QR-code recognition library
> Copyright (C) 2010-2012 Daniel Beer <dlbeer@gmail.com>
>
> ISC License
> ===========
>
> Permission to use, copy, modify, and/or distribute this software for
> any purpose with or without fee is hereby granted, provided that the
> above copyright notice and this permission notice appear in all
> copies.
>
> THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
> WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
> WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE
> AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL
> DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR
> PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
> TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
> PERFORMANCE OF THIS SOFTWARE.
