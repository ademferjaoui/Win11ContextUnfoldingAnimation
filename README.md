# Win11 Context Menu Unfold Animation

A Windhawk mod for `explorer.exe` (x86-64) that replaces default Windows 11 context menu popups with a smooth, directional unfolding animation.

## Features

- **Directional unfolding:** Detects where the menu appears relative to the cursor and unfolds from the corresponding edge (`FromTop`, `FromBottom`, `FromLeft`, `FromRight`).
- **Thread-safe popup handling:** Keeps `HWND` region and layered-style mutations on the UI thread with epoch tracking and wake-only `WinEvent` notifications to reduce race conditions on selected-file menus.
- **Background-safe capture:** Fuses popup cards (including command bar and main flyout when present) via `PrintWindow`, caps capture/union dimensions at `2048px`, and restores the real DWM window on incomplete captures.
- **Smooth pacing & low overhead:** Uses cached surfaces, fixed-point premultiplied alpha scaling, dual-layer drop shadows, and a configurable FPS cap (`maxFps`) or `DwmFlush` vsync.
- **French & English metadata:** Includes localized metadata (`@name:fr`, `@description:fr`).

## Repository Structure

```text
win11-context-menu-unfold/
├── Win11ContextUnfuldAnimaton.cpp
├── README.md
└── LICENSE
```

## Installation (Windhawk)

1. Install and open [Windhawk](https://windhawk.net/).
2. Open **Explore** / **Create a new mod** (or import `Win11ContextUnfuldAnimaton.cpp`).
3. Paste or load the contents of `Win11ContextUnfuldAnimaton.cpp`.
4. Compile and enable the mod for `explorer.exe`.

## Settings

| Setting | Default | Description |
| --- | --- | --- |
| `waveDuration` | `280` | Animation duration in milliseconds (`120`–`1200`). |
| `waveIntensity` | `100` | Unfold travel and perspective depth intensity (`25`–`200`%). |
| `rippleRings` | `2` | Spring settle and edge sheen strength (`1`–`4`). |
| `maxFps` | `144` | Target frame cap (`60`–`240`, or `0` for vsync via `DwmFlush`). |
| `classes` | `Microsoft.UI.Content.PopupWindowSiteBridge` | Semicolon-separated target popup window classes. |
| `minPopupWidth` | `60` | Minimum popup width in DIPs. |
| `minPopupHeight` | `40` | Minimum popup height in DIPs. |

## License
Copyright (c) 2026 ferjaoui

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.