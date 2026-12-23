# What Signal does with a video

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

- scales the clip, or the part you crop, to 720 px on its shorter side itself,
  with a Lanczos filter, and leaves a smaller picture at its own size;
- keeps the frame rate and writes H.264 well above 4 Mbps, so Signal's own
  encode starts from a clean copy;
- mixes GPU Screen Recorder's second audio track, such as your microphone,
  into the first, with a checkbox to leave it out;
- writes the sound as AAC in an mp4;
- picks the last 6:00 of a longer clip, since a replay saves what just
  happened, and warns when a trim would drop Signal to 480p or past its limit.

It encodes on an NVIDIA graphics card with NVENC where there is one, and on the
processor otherwise.
