# Changelog

The versions follow [Semantic Versioning](https://semver.org): the first number changes when settings or command-line
options stop working as before, the second for new features, the third for fixes.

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
