# Installing clipsig

What clipsig puts where for the current user, and how each part comes out
again. A coding agent such as Claude Code can install or remove it from this
page, in a clone of this repository.

## Requirements

- Qt 6.9 or later with Qt Multimedia and Qt Quick, and ffmpeg. On Arch Linux
  the packages `qt6-base`, `qt6-declarative`, `qt6-multimedia`,
  `qt6-multimedia-ffmpeg` and `ffmpeg`, with `cmake`, `ninja` and a C++ compiler
  to build it.
- Signal Desktop, for the step that brings it to the front.
- GPU Screen Recorder is optional: clipsig reads its replay and recording
  folders from its settings, and looks in `~/Videos` either way.

Tested on KDE Plasma 6.8 on CachyOS, with Qt 6.12 and ffmpeg 9.1.

## Building

In the clone, build it with CMake:

```bash
cmake -S src -B src/build -G Ninja -DCMAKE_BUILD_TYPE=Release && \
  cmake --build src/build
```

## What goes where

| File | From | What it is |
| --- | --- | --- |
| `~/.local/bin/clipsig` | `src/build/clipsig`, mode 755 | The app. |
| `~/.local/share/icons/hicolor/scalable/apps/clipsig.svg` | `src/clipsig.svg` | Its icon. |
| `~/.local/share/applications/clipsig.desktop` | `src/clipsig.desktop.in`, with `@BIN@` replaced | Its entry in the app menu, Clip to Signal. |
| `~/.cache/clipsig/` | written by Qt | Compiled shaders for the video picture. |
| `~/Downloads/clipsig/` | written by the app | The clips it makes. |

The menu entry's `Exec` line takes the full path of `~/.local/bin/clipsig`,
since a desktop entry does not expand `~`. After putting it in place, rebuild
KDE Plasma's menu cache so the menu lists it:

```bash
kbuildsycoca6
```

clipsig reads GPU Screen Recorder's settings in
`~/.config/gpu-screen-recorder/config_ui` for its folders and changes nothing
outside the files above.

## Checking it

With `CLIPSIG_SELFTEST` set to a folder, clipsig starts on the newest clip,
drags both timeline handles once, picks each aspect ratio, crops by an edge and
a corner and moves the crop, makes the clip's last 5 seconds into that folder
with the sound muted, saves the window as `window.png` there, prints what it did
and exits with 0 on success. `CLIPSIG_SELFTEST_NAME` gives the name to type, and
`QT_QPA_PLATFORM=offscreen` keeps the window off the screen, with the picture
black in `window.png` where Qt finds no graphics card.

## Updating

Build again and put the files in place again. A running clipsig keeps the old
version until it is closed and opened again.

## Removing it

Delete `~/.local/bin/clipsig`, the icon, the menu entry and
`~/.cache/clipsig`, then rebuild the menu cache as above. The clips in
`~/Downloads/clipsig` are yours to keep or delete.

## License

The code is licensed under the GNU Affero General Public License, version 3
or later, in [LICENSE](../LICENSE). The README, the icon and the pictures are
licensed under CC BY-SA 4.0, in [LICENSE-PROSE](../LICENSE-PROSE).
