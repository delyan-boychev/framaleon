Real-time frame generation for consoles and gameplay videos. Framaleon is an app that makes games look smoother: it takes the picture from a capture card or a video file and generates new frames between the real ones. A GTX 1050 Ti from 2016 is enough for 1080p.

[Watch the video](https://youtu.be/0-h9qRFQSio)

## What's new in {version}

{changes}

## Which file?

| System | File | State |
|---|---|---|
| Mac with Apple silicon | `Framaleon-{version}-macos-arm64.dmg` | Ready |
| Windows 11 | `Framaleon-{version}-windows-x64-setup.exe` | Preview |
| Debian 13 | `framaleon_{version}_amd64.deb` | Preview |

- **macOS** blocks the first start, because the app is not signed with a paid Apple account. Open System Settings, Privacy & Security, and click "Open Anyway". Then allow the camera and the microphone: macOS treats a capture card as both.
- **Windows** may warn about an unknown publisher: click "More info", then "Run anyway".
- **Debian:** `sudo apt install ./framaleon_{version}_amd64.deb`
- **If you have 1.0.2 or older:** install this version once by hand. After that, Framaleon has in-app updates. Your settings stay as they are.

Preview means: tested on a GTX 1050 Ti, but not yet with a real capture card, its sound and a monitor. If you try it, we would really appreciate [a report](https://github.com/delyan-boychev/framaleon#help-with-testing), also when everything works.

## What it does

- Frame generation with RIFE 4.6, fine-tuned for games, in four levels of motion detail
- HUD protection: a small network keeps text, maps and counters steady
- 60 fps output, or 120 fps with a fast graphics card and a 120 Hz screen
- Upscaling to 1440p and 4K with Lanczos, NVIDIA Image Scaling or, on macOS, MetalFX
- 30 to 75 ms of delay, chosen automatically
- The capture card's sound, in sync with the picture

`SHA256SUMS` has the checksums. The [README](https://github.com/delyan-boychev/framaleon#readme) explains the settings and how to build it from source.
