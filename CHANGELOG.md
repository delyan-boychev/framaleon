# Changelog

The versions follow [Semantic Versioning](https://semver.org): the first number changes when settings or command-line
options stop working as before, the second for new features, the third for fixes.

## 1.3.0 (2027-01-01)

### New

- Soft landing: when the game misses a frame, the motion slows down for a moment, so the display delay can stay shorter. It is
  on. You can turn it off in the Display tab if you prefer the most even motion.
- The picture size is a setting: Auto, 720p, 1080p, 1440p or 4K. Auto matches the capture card and the screen. 1440p and 4K
  need a faster graphics card.
- Motion detail has Auto on Windows and Linux too, not only on the Mac. It goes one level lower when frames keep coming late.
- On a Mac, `framaleon run` can encode and decode with the video chip: `--encoder h264_videotoolbox` or `hevc_videotoolbox`, and
  `--hwdecode`.

### Better

- The settings are sorted into groups, and every one has an explanation.
- Converting videos on Windows with an NVIDIA card is faster: the frames go straight to the card's encoder. In our test with a
  GTX 1050 Ti it was about 15 % faster.
- `framaleon run` says so when a video is larger than the output, and how to keep its size.
- The download of an update shows its speed, and the bar moves smoothly.

### Fixed

- On macOS an update could stop without a word when Framaleon took long to close: nothing was installed, and nothing opened.
  The update from 1.2.0 to 1.3.0 can still do this. If it does, open Framaleon and click "Try again".
- Opening Framaleon during an update deleted the downloaded version. Now it says that the update is still being installed.

## 1.2.0 (2026-12-31)

### New

- When the console sends 59.94 frames a second and the screen shows 60, the Display tab says so and which rate to set.
- Windows and Linux are no longer a preview: we played on both with a real capture card.

### Better

- The automatic display delay comes down again after about half a minute without slow moments. Before, it stayed high.
- The sound glides to a new display delay instead of jumping.
- Upscaling is greyed out while the window is no larger than the picture.
- The help for the black level says what to do when the picture is too dark on a TV.
- When the card's sound is not found, the app says what to check.
- When the app cannot start, for example without a usable graphics card, a window says why. Before, it just closed.
- On a faster screen without VRR, the app says what 120 fps output needs there.

### Fixed

- On Windows, automatic could pick a capture card's compressed picture with the wrong brightness, although the card also offers
  it uncompressed.
- A menu at 60 fps made the automatic display delay too short, so frames were late when the game went on.
- 120 fps output works on 144 and 165 Hz screens with VRR. Before, it went straight back to 60 fps.
- With Sync on VRR but no VRR on the screen, frames are timed by the screen's refresh again and come more evenly.
- With frame generation turned off, the overlay still showed RIFE and HUD protection as on.
- Changing the window size or the upscaling while frame generation was off could make frames late after turning it on again.

## 1.1.0 (2026-12-27)

### New

- When Windows or macOS does not let the app use the capture card, it says why, and a button opens the right page of the
  settings. On Windows the picture then starts by itself.
- When there is no sound, the app says why: not allowed, turned off in the system, or not found.
- The app can look for a new version, when it starts and every two hours, and shows it in the overlay and in the settings. It
  asks you first, and never installs one by itself.
- On Windows and macOS, one click downloads and installs the new version. The app checks that it comes from us, and your settings
  stay as they are.
- An installer for Windows. It needs no administrator, adds Framaleon to the Start menu, and to `PATH` if you want, keeps your
  settings when you install a newer version, and can be removed in the Windows settings. It takes the place of the zip file.
- The `framaleon` command for video files is in the downloads for macOS and Windows, with everything it needs. You no longer have
  to install Python or FFmpeg.

### Better

- The capture card's sound is found more often: also when the system adds it later than the picture, and on Windows by the
  device it belongs to.
- The app starts with a capture card when there are other cameras too, and never with a webcam. You can still choose one in
  the settings.
- Reports, if you share them, say more: whether the picture stopped and why, the sound, the permissions, frames the card lost,
  the graphics card's time in parts, and the last thing done before a problem. Because this is new, the app asks again what
  you want to share. [PRIVACY.md](PRIVACY.md) lists everything.
- Reports measure the speed only while there is a picture.
- Converting video files works without an NVIDIA graphics card, with no extra option.
- If our server does not answer, the app sends the report again after 5 seconds, 1 minute and 10 minutes, and once more when
  you close it. Before, the report was lost.

### Fixed

- Reports about a card or a sound device that did not open could hold the device's name.
- On Linux and macOS, the message flickered when a card opened and stopped again at once.
- The button for the camera settings could stay on a later message that had nothing to do with it.
- Two small memory leaks, one of them while the Input settings were open.

## 1.0.2 (2026-12-27)

- You can help by sharing reports about problems, speed and your computer. The app asks once, every box is empty, and it
  never sends pictures, sound, names or files. [PRIVACY.md](PRIVACY.md) lists everything.
- After a crash, the app asks at the next start whether to send a report about it.
- "Copy report" in the settings, under Reports: everything we need to help you, as text for an e-mail or an issue.

## 1.0.1 (2026-12-25)

- The mouse pointer hides again while you play. In 1.0.0 it stayed on the picture.

## 1.0.0 (2026-12-25)

The first public release.

- For Macs with Apple silicon, and as a preview for Linux and Windows: tested there on a GTX 1050 Ti, but not yet with a real
  capture card.
- Live frame generation from a capture card or a video file, 30 to 60 fps, or to 120 fps on a fast enough graphics card.
- RIFE 4.6 on Vulkan, fine-tuned for games, in four levels of motion detail.
- HUD protection: a small network keeps text, maps and counters steady.
- Upscaling with Lanczos, NVIDIA Image Scaling or, on macOS, MetalFX, and contrast-adaptive sharpening.
- A display delay that fits itself to the computer, from 30 to 75 ms.
- The capture card's sound, in time with the picture.
- Settings window, statistics overlay, and a choice of graphics card.
- `framaleon.py run` does the same to video files.
- Ready-made downloads for macOS, Windows and Debian 13.
