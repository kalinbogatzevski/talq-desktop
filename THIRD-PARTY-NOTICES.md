# Third-Party Notices

TalQ is licensed under the Apache License 2.0 (see `LICENSE`). It links
against and/or bundles the third-party components listed below, each under
its own license. This file is distributed with the application to satisfy
those attribution requirements.

---

## Qt 6

- **License:** GNU Lesser General Public License v3.0 (LGPL-3.0)
- **Copyright:** © The Qt Company Ltd. and other contributors
- **Modules used:** Core, Gui, Widgets, Network, Sql, WebSockets, Svg,
  Concurrent, Multimedia
- **Usage:** Dynamically linked (shared libraries). Qt is not modified.
  As required by the LGPL, Qt is shipped as separate shared libraries so
  the user can replace them with a compatible build.
- <https://www.qt.io/licensing/> · <https://www.gnu.org/licenses/lgpl-3.0.html>

## GStreamer and bundled plugins

- **License:** GNU Lesser General Public License v2.1 (LGPL-2.1) for the
  GStreamer core, base/good libraries and most bundled plugins.
- **Copyright:** © The GStreamer team and contributors
- **Usage:** Dynamically linked; plugins shipped as separate, replaceable
  shared libraries.
- Bundled plugin/codec libraries and their licenses:
  - `libvpx` (VP8/VP9) — BSD-3-Clause, © The WebM Project / Google
  - `openh264` — BSD-2-Clause; the OpenH264 binary is subject to Cisco's
    royalty-bearing AVC/H.264 patent terms. See
    <https://www.openh264.org/BINARY_LICENSE.txt>
  - `libopus` — BSD-3-Clause, © Xiph.Org Foundation
  - `libnice` — LGPL-2.1 / MPL-1.1, © Collabora, Nokia and contributors
  - `libsrtp2` — BSD-3-Clause, © Cisco Systems, Inc.
  - `libwebrtc-audio-processing` (webrtcdsp) — BSD-3-Clause, © The WebRTC
    project authors
  - OpenSSL — Apache License 2.0, © The OpenSSL Project
- <https://gstreamer.freedesktop.org/documentation/frequently-asked-questions/licensing.html>

## md4c (Markdown parser)

- **License:** MIT
- **Copyright:** © 2016-2024 Martin Mitáš
- **Usage:** Statically linked, unmodified. Parses chat messages
  (CommonMark and the GitHub-flavoured extensions: tables, task lists,
  strikethrough, autolinks).
- <https://github.com/mity/md4c>

> Permission is hereby granted, free of charge, to any person obtaining a
> copy of this software and associated documentation files (the "Software"),
> to deal in the Software without restriction, including without limitation
> the rights to use, copy, modify, merge, publish, distribute, sublicense,
> and/or sell copies of the Software, and to permit persons to whom the
> Software is furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included
> in all copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
> OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
> FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
> THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
> LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
> FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
> IN THE SOFTWARE.

## QR Code generator library (`third_party/qrcodegen/`)

- **License:** MIT
- **Copyright:** © Project Nayuki
- **Usage:** Statically linked, unmodified (C++ version, tag v1.8.0). Draws
  the QR code that links a phone to the Android app.
- <https://www.nayuki.io/page/qr-code-generator-library> ·
  <https://github.com/nayuki/QR-Code-generator>

> Permission is hereby granted, free of charge, to any person obtaining a
> copy of this software and associated documentation files (the "Software"),
> to deal in the Software without restriction, including without limitation
> the rights to use, copy, modify, merge, publish, distribute, sublicense,
> and/or sell copies of the Software, and to permit persons to whom the
> Software is furnished to do so, subject to the following conditions:
>
> - The above copyright notice and this permission notice shall be included
>   in all copies or substantial portions of the Software.
> - The Software is provided "as is", without warranty of any kind, express
>   or implied, including but not limited to the warranties of
>   merchantability, fitness for a particular purpose and noninfringement. In
>   no event shall the authors or copyright holders be liable for any claim,
>   damages or other liability, whether in an action of contract, tort or
>   otherwise, arising from, out of or in connection with the Software or the
>   use or other dealings in the Software.

## Twemoji

- **Emoji graphics license:** Creative Commons Attribution 4.0
  International (CC-BY 4.0)
- **Code/data license:** MIT
- **Copyright:** © 2020 Twitter, Inc. and other contributors; the project
  is now community-maintained.
- **Attribution (required):** This product uses the Twemoji emoji set.
  Twemoji graphics are licensed under CC-BY 4.0
  (<https://creativecommons.org/licenses/by/4.0/>). Source:
  <https://github.com/jdecked/twemoji>
- Bundled under `resources/twemoji/`.

## Inter typeface

- **License:** SIL Open Font License, Version 1.1 (OFL-1.1)
- **Copyright:** © Rasmus Andersson. "Inter" is a Reserved Font Name
  under the OFL.
- **Usage:** The font file `resources/fonts/Inter.ttf` is bundled and
  embedded. Redistribution is permitted under the OFL; the font is not
  sold on its own and the Reserved Font Name is not used for modified
  versions.
- <https://github.com/rsms/inter> · <https://openfontlicense.org/>

## Feather Icons (`resources/icons/`)

- **License:** MIT
- **Copyright:** © 2013–2017 Cole Bemis
- The SVG glyphs in `resources/icons/` are derived from Feather Icons
  (`mic`, `mic-off`, `phone-call`, `phone-off`; `react` from `smile`;
  `reply` from `corner-up-left`), lightly modified (color/stroke width).
- Source: <https://github.com/feathericons/feather>
- MIT License:

  > Permission is hereby granted, free of charge, to any person obtaining
  > a copy of this software and associated documentation files (the
  > "Software"), to deal in the Software without restriction, including
  > without limitation the rights to use, copy, modify, merge, publish,
  > distribute, sublicense, and/or sell copies of the Software, and to
  > permit persons to whom the Software is furnished to do so, subject to
  > the following conditions:
  >
  > The above copyright notice and this permission notice shall be
  > included in all copies or substantial portions of the Software.
  >
  > THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.

## Material Icons (`src/painter/ChatPatternGlyphs.h`)

- **License:** Apache License 2.0
- **Copyright:** © Google LLC
- The outline data of the "Outlined" Material Icons used by the Doodles and
  Nature chat backgrounds (a chat bubble, a heart, a cup, a leaf, a sun and
  similar) is embedded unchanged as SVG path strings. The pictures are drawn
  at low contrast behind the conversation.
- Source: <https://github.com/google/material-design-icons> ·
  <https://www.apache.org/licenses/LICENSE-2.0>

## MediaPipe Selfie Segmenter model (`resources/models/`)

- **License:** Apache License 2.0
- **Copyright:** © Google LLC, MediaPipe contributors
- **Files:** `selfie_segmenter.tflite` (~244 KB),
  `selfie_segmenter.onnx` (~450 KB, derived)
- **Usage:** The `.tflite` is bundled verbatim from
  `nextcloud/spreed@v23.0.4` (`src/utils/media/effects/virtual-background/vendor/models/`).
  The `.onnx` is a developer-time conversion of the same model via
  `tf2onnx --opset 18`, with one TFLite-only fused op
  (`Convolution2DTransposeBias`) replaced post-conversion by the
  mathematically equivalent `ConvTranspose + Add` pair so it loads with
  stock ONNX Runtime. Runtime inference uses the `.onnx`. The compositor
  that consumes the resulting mask is a direct port of Talk's
  `WebGLCompositor.js`.
- <https://github.com/google-ai-edge/mediapipe>

## ONNX Runtime (`third_party/onnxruntime/`)

- **License:** MIT License
- **Copyright:** © Microsoft Corporation
- **Version:** 1.20.1 (Windows x64 prebuilt)
- **Usage:** Bundled DLL (`onnxruntime.dll`) for per-frame CPU inference
  of the MediaPipe Selfie Segmenter ONNX model. The headers from the
  same release are vendored under `third_party/onnxruntime/include/`;
  the mingw import library (`libonnxruntime.dll.a`) is generated locally
  via `gendef` + `dlltool` from the redistributed DLL.
- <https://github.com/microsoft/onnxruntime>

## Bundled background images (`resources/backgrounds/`)

- **License:** GNU Affero General Public License v3.0 (AGPL-3.0)
- **Copyright:** © Nextcloud GmbH and the Talk contributors
- **Files:** `1_office.jpg` through `8_space_station.jpg` (eight images,
  ~6 MB total).
- **Usage:** Bundled verbatim from `nextcloud/spreed@v23.0.4`
  (`img/backgrounds/`). The end-user picks one of these as a virtual
  background; the image is composited over the camera frame on the
  publisher side. These eight files are the only AGPL-3.0 components in
  TalQ; everything else is licensed under Apache 2.0 (TalQ proper) or
  the licenses listed in this file. The full text of the AGPL is at
  <https://www.gnu.org/licenses/agpl-3.0.html>. Source for these
  files is available at the upstream repository.
- <https://github.com/nextcloud/spreed/tree/v23.0.4/img/backgrounds>

## System fonts (not bundled)

- "Segoe Fluent Icons" / "Segoe MDL2 Assets" / "Segoe UI Symbol" are
  referenced only as font-family fallbacks for symbol glyphs. These
  Microsoft fonts are **not** bundled or redistributed; the application
  relies on the copy provided by the operating system.

---

### Trademarks

"Nextcloud" is a registered trademark of Nextcloud GmbH. TalQ is an
independent, unofficial client and is not affiliated with or endorsed by
Nextcloud GmbH. Other names may be trademarks of their respective owners.
