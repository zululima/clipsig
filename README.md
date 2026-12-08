<p align="center">
  <img src="src/assets/banner.png" alt="clipsig: trim a game clip and send it to Signal at the best quality Signal sends" width="100%">
</p>

# clipsig

A desktop app for Linux that turns your latest game clip into a video Signal
sends at its best quality. It lists the newest clips that GPU Screen Recorder
saved, plays the one you pick, and lets you drag a start and an end handle on
its timeline to trim it. **Make for Signal** saves an mp4 under the name you
give it, puts the file on the clipboard and brings Signal Desktop to the front,
so you open a chat and press Ctrl+V.

Playback pauses while you drag a handle, and the picture shows the frame at
the handle. Space plays and pauses, and the arrow keys skip 5 seconds, or 1
with Shift.

## What Signal does with a video

Signal Desktop re-encodes every video it sends, so no file reaches the chat
untouched. Its built-in presets, as Signal Desktop 8.37's own code gives them
for most countries, Finland among them:

| Signal's sent media quality | Shorter side | Bitrate | Longest clip |
| --- | --- | --- | --- |
| High | 720 px | up to 4 Mbps | 6:00 |
| Standard | 480 px | 1 Mbps | 15:00 |

Signal refuses longer clips, keeps only the first audio track, and shows no
file name for a video in the chat. Its server can change these numbers.

So clipsig:

- scales the clip to 720 px on its shorter side itself, with a Lanczos
  filter;
- keeps the frame rate and writes H.264 well above 4 Mbps, so Signal's own
  encode starts from a clean copy;
- mixes GPU Screen Recorder's second audio track, such as your microphone,
  into the first, with a checkbox to leave it out;
- writes the sound as AAC in an mp4;
- picks the last 6:00 of a longer clip, since a replay saves what just
  happened, and warns when a trim would drop Signal to 480p or past its limit.

It encodes on an NVIDIA graphics card with NVENC where there is one, and on the
processor otherwise.

## Requirements

- Qt 6 with Qt Multimedia, and ffmpeg. On Arch Linux the packages `qt6-base`,
  `qt6-multimedia`, `qt6-multimedia-ffmpeg` and `ffmpeg`, with `cmake`, `ninja`
  and a C++ compiler to build it.
- Signal Desktop, for the step that brings it to the front.
- GPU Screen Recorder is optional: clipsig reads its replay and recording
  folders from its settings, and looks in `~/Videos` either way.

Tested on KDE Plasma 6.8 on CachyOS, with Qt 6.12 and ffmpeg 9.1.

[src/installing.md](src/installing.md) says what clipsig puts where and how to
remove it, for you or a coding agent such as Claude Code.

## License

The code is licensed under the GNU Affero General Public License, version 3
or later, in [LICENSE](LICENSE). The README, the icon and the pictures are
licensed under CC BY-SA 4.0, in [LICENSE-PROSE](LICENSE-PROSE).
