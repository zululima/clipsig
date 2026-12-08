# Clip to Signal

A small Qt app for the CachyOS desktop. It lists the newest GPU Screen Recorder clips, plays them,
lets you set a start and an end, and makes an mp4 that Signal Desktop sends at its best quality.
The result goes to `~/Downloads/clipsig`, onto the clipboard as a file, and Signal comes to the
front: press Ctrl+V in a chat, or drag the file from the app.

## What Signal does with a video

Signal Desktop 8.37 re-encodes every video it sends (read from its bundle,
`/usr/lib/signal-desktop/resources/app.asar`). Its built-in presets, which Signal's server can
change:

| Preset | Shorter side | Bitrate | Clip length |
| --- | --- | --- | --- |
| High | 720 px | up to 4 Mbps | up to 6:00 |
| Standard | 480 px | 1 Mbps | up to 15:00 |

Longer clips are refused, and only the first audio track is kept. So the app scales to 720 px
with Lanczos, mixes the mic track into the game track, writes H.264 with AAC well above 4 Mbps,
and picks the last 6:00 of a longer clip by default.

## Install

```bash
~/Projects/clipsig/install.sh
```
