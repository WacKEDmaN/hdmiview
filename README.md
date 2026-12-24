# HDMI Viewer

Shows, measures and records **USB HDMI capture sticks and webcams** on Windows 10/11. One `hdmiview.exe`, nothing to
install. Get it from [Releases](https://github.com/WacKEDmaN/hdmiview/releases/latest): unzip it into a folder of its own
and run it (it keeps its settings and recordings there). Or build it: `build.cmd` (MinGW-w64).

![The viewer showing a capture stick's picture: the Ultraboost card for the Amstrad CPC, playing music](images/viewer.png)

- **Webcams work too**, by themselves or together with a capture stick in one scene: pick one in the Input menu, and
  **D** has its picture size, brightness, focus, exposure and the rest.
- It finds a capture stick by itself. A webcam is never opened unless you pick it, or put it in a scene.
- Sticks with MacroSilicon's MS2109 chip also say what comes in at their HDMI socket (size, rate, dot
  clock). The capture size, rate and shape then follow the input.
- Light or dark, as Windows is set, and it changes when Windows does (`theme=1` in `hdmiview.ini`: always light, 2:
  always dark).
- Press **F1** for the keys; right click for the menu, also in full screen.

| Key | |
|---|---|
| S / Shift+S / Ctrl+C | screenshot / as shown (shape, crop, colours) / copy |
| R / G | record a video (MP4, with sound) / a GIF (30 s at the most); again to stop |
| Shift+R | video settings: H.264 or HEVC, bitrate or constant quality, speed, keyframes, B-frames, profile, encoder, sharp 2x-4x enlarging, sound bitrate |
| Space | freeze (a video playing: pause) |
| P / Ctrl+O | play a video (MP4 and the rest Windows plays: H.264, HEVC...), or drop one on the window. Space pauses, `.` / `,` a frame on / back, arrows 5 s (Shift 1 s, Ctrl 1 min), Home the start, Esc back to the live picture |
| D | device settings: the device's picture size, rate and format; flip left to right, top to bottom, turn; and its camera's own controls (brightness, contrast, focus, exposure, white balance, zoom... each with Auto where the camera has it). Saved for each device and set again whenever it opens |
| Q | scene: several devices on one canvas, recorded as one (see below) |
| E | edit the scene's layout |
| K | the buttons under the picture: record, volume (a pop-up slider, 0-200%, and mute; the mouse wheel on it), video settings, play, screenshot, freeze, GIF; playing, also start, -5 s, frame back, play/pause, frame on, +5 s, stop and a timeline to click or drag |
| 1 2 3 4 5 | shape: by itself, 4:3, 16:9, as sent, stretched |
| Z B M O H V | zoom, crop the black borders, smooth or sharp, turn, flip |
| A | colours, size and crop by sliders |
| F11 W T I | full screen, fit the window, on top, status line |
| N + - | sound on/off, louder, quieter |
| F | follow the input |

Pictures and videos go to `captures`, settings to `hdmiview.ini`, both beside the program.

Videos: HEVC needs an HEVC encoder (here the NVIDIA card's); without one it records H.264. Windows' own player
plays HEVC only with Microsoft's HEVC Video Extensions; VLC plays it as it is. Pressing R says which encoder
recorded and any setting it did not take (NVIDIA's ignores B-frames); stopping says the size and Mbit/s.
"Enlarge" makes each dot a square of 2 x 2 to 4 x 4 dots, so the colour smearing of H.264 and HEVC (half
the colour detail) stays inside a dot.

A video playing goes through the same picture as the capture: its shape, zoom, crop, colours, screenshots,
GIFs and `--frames` all work on it, and R (or the red button) records what plays with the video settings, its
sound too: a way to turn H.264 into HEVC, or to enlarge. A paused video records nothing until it plays.

![The video settings window, dark and light](images/settings.png)

## Scene: several devices at once

Q (or the screen button) puts every device on one canvas: the first time all of them, the HDMI capture big and the
webcams beside it. The canvas is what is shown, screenshotted and recorded (with the video settings: H.264 or HEVC,
quality, enlarge), at its own size and rate (Scene menu: 1280x720 to 3840x2160, 25 to 60 a second) and background
(black, grey, or green or blue to key out).

- **E** edits the layout: drag a picture to move it, a corner of the chosen one to size it (its shape kept; Shift:
  any shape). It snaps to the canvas's edges and middle and to the other pictures (Alt: no snapping). Arrows move the
  chosen one a dot (Shift: ten), Delete takes it out, Esc stops editing.
- **Quick layouts**: picture in picture, side by side, one big and a column, a grid.
- **Right click a picture**: its device settings, front or back, its own shape, fill the canvas, sharp dots when
  enlarged (for the CPC), stretched to its box, its sound in the mix and its volume, take it out.
- **Add a device**: the + button or the Scene menu.
- **Sound**: every device's sound is mixed, each picture with its own volume and mute; the volume button is the
  whole mix's. (The webcams' microphones need Windows to see them: in Device Manager they must not show an error.)
- The scene, its layout and canvas are kept in `hdmiview.ini` and come back next time; Q goes back to one device.
- A device opened in a scene is not open in the single view, and a device can only be in one place at a time.

From a command line (it asks the open viewer): `--grab file.png`, `--watch 10 report.txt [worst.png]`,
`--frames 5 folder` (each frame that changed, named by its time in ms), `--list report.txt`,
`--view file.png` (its window), `--do name` (a menu entry: `4:3`, `crop`, `gif`, `video` ...), `--set name value` (a setting as
named in `hdmiview.ini`, e.g. `--set codec 1`), `--play file.mp4` (also `hdmiview.exe file.mp4`, or Open with), `--seek 12.5` (seconds),
`--do pause`, `--do next-frame`, `--do prev-frame`, `--do stop-playing`, `--do device`, `--do scene`, `--do edit`,
`--do layout-pip`, `--do layout-side`, `--do layout-column`, `--do layout-grid`.

## Licence

BSD 3-Clause: see [LICENSE](LICENSE).
