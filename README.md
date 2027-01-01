<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/logo-dark.svg">
  <img src="assets/logo-light.svg" alt="Framaleon's logo: a chameleon as the F, then the letters ramaleon" width="480">
</picture>

[![Tests](https://github.com/delyan-boychev/framaleon/actions/workflows/tests.yml/badge.svg?branch=main)](https://github.com/delyan-boychev/framaleon/actions/workflows/tests.yml?query=branch%3Amain)
[![Linux, Windows, macOS](https://img.shields.io/badge/runs%20on-Linux%20%7C%20Windows%20%7C%20macOS-8D80FF)](#requirements)
[![Vulkan 1.2](https://img.shields.io/badge/Vulkan-1.2-FF805F)](#requirements)
[![Licence: GPL 3.0 or later](https://img.shields.io/badge/licence-GPL--3.0--or--later-8D80FF)](LICENSE)

**Real-time frame generation for consoles and gameplay videos.**

Framaleon is an app that makes games look smoother. It takes the picture from a capture card or a video file and generates new
frames between the real ones. The game does not have to support it, and nothing is installed on the console.

- **Frame generation:** RIFE 4.6, a neural network we fine-tuned for games, finds the motion between two frames and generates
  the one in between. We test it against real 60 fps recordings.
- **HUD protection:** a second small network finds text, maps and counters and keeps them from smearing.
- **Speed:** 20 ms for each frame of the game at 1080p on a GTX 1050 Ti from 2016. At 30 fps there are 33 ms.
- **Delay:** 30 to 75 ms, chosen automatically.
- **Output:** 60 fps, or 120 fps with a fast graphics card and a 120 Hz screen.
- **Upscaling:** to 1440p and 4K with Lanczos, NVIDIA Image Scaling or, on macOS, MetalFX, and optional sharpening.
- **Sound:** from the capture card, in sync with the picture.
- **Systems:** macOS, Windows and Linux.

**[Download for macOS, Windows and Linux](https://github.com/delyan-boychev/framaleon/releases/latest)** · [Watch the video](https://youtu.be/0-h9qRFQSio)

[![Video: GTA VI on an Xbox Series S, 30 fps against 60 fps with Framaleon](https://i.ytimg.com/vi/0-h9qRFQSio/maxresdefault.jpg)](https://youtu.be/0-h9qRFQSio)

[Watch the video in 4K](https://youtu.be/0-h9qRFQSio): GTA VI on an Xbox Series S, on the left the original, on the right with Framaleon. It was recorded
with a capture card and processed afterwards on a MacBook Air M4.

![The settings window over a test picture](docs/settings.png)

## Requirements

- Linux or Windows with a Vulkan 1.2 graphics card, or a Mac with Apple silicon. A GTX 1050 Ti is enough for 1080p.
- A capture card, unless you only want to convert video files

Framaleon works on all three systems, tested in normal play:

| System | Tested on |
|---|---|
| macOS 27 | MacBook Air M4 |
| Linux (Debian 13) | GTX 1050 Ti |
| Windows 11 | GTX 1050 Ti, with Windows in a virtual machine that has the real graphics card and capture card |

On each of them we played on an Xbox Series S through a real capture card (MS2130), with its sound. Other graphics cards and
capture cards have not been tested yet. **If you use one, we would really appreciate a report**, also when everything works: see
[Help with testing](#help-with-testing).

The best screen has G-Sync or FreeSync, or 120 or 240 Hz. On a 60 Hz screen, choose 59.94 Hz if your system offers it and the
Display tab recommends it.

## Install

### Ready-made downloads

Get the file for your system from the [releases page](https://github.com/delyan-boychev/framaleon/releases/latest):

| System | File | How to start it |
|---|---|---|
| macOS on Apple silicon, made for 15 and newer, tested on 27 | `Framaleon-...-macos-arm64.dmg` | Open it, drag Framaleon to Applications and start it there |
| Windows 11 | `Framaleon-...-windows-x64-setup.exe` | Open it, click Install, then start Framaleon from the Start menu |
| Debian 13 | `framaleon_..._amd64.deb` | `sudo apt install ./framaleon_*_amd64.deb`, then start Framaleon from the menu or with `framaleon-live` |

- **macOS** stops the first start, because the app is not signed with a paid Apple account. Open System Settings, Privacy &
  Security, and click "Open Anyway". Then allow the camera and the microphone: macOS treats a capture card as both.
- **Windows** may warn about an unknown publisher: click "More info", then "Run anyway". The installer needs no administrator
  and keeps your settings when you install a newer version. Allow desktop apps to use the camera
  and the microphone (Settings, Privacy & security): a capture card counts as both. Newer versions of Windows ask instead.
  On Windows N, install the Media Feature Pack. Windows 10 should work too, but we have not tested it.
- **Linux:** you may need to join the `video` group to use the capture card: `sudo usermod -aG video $USER`, then log in again.

You need nothing else but your graphics driver: the downloads for macOS and Windows bring everything along, and on Debian `apt`
installs the rest.

Framaleon runs entirely on your computer and does not need the internet. It asks on the first start whether it may

- look for a new version, when it starts and every two hours. It never installs one by itself.
- send reports about problems, speed and your computer, if you want to help. [PRIVACY.md](PRIVACY.md) lists everything.

### Updates

From version 1.1.0, Framaleon has in-app updates: it tells you about a new version, and you decide when to install it.

- **macOS and Windows:** press F2, click Update, then "Restart now". macOS may ask for the camera and the microphone again.
- **Debian:** click Download, then run the command that the app shows.

If you have 1.0.2 or older, get the new version once from the
[releases page](https://github.com/delyan-boychev/framaleon/releases/latest). Your settings stay as they are. On Windows, you can then
delete the old folder from the zip file.

### Build from source

For other Linux systems, for development, or if you prefer it. Get the code first:

```sh
git clone https://github.com/delyan-boychev/framaleon.git
cd framaleon
```

#### Linux

On Debian 13:

```sh
sudo apt install build-essential cmake ninja-build pkg-config glslang-tools libvulkan-dev ffmpeg libsdl3-dev \
  libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev
python3 scripts/build.py
```

You may need to join the `video` group to use the capture card: `sudo usermod -aG video $USER`, then log in again.

#### macOS

With [Homebrew](https://brew.sh):

```sh
brew install cmake ninja pkgconf glslang vulkan-headers vulkan-loader molten-vk ffmpeg sdl3
python3 scripts/build.py
```

macOS asks for access to the camera and the microphone, because it treats a capture card as both.

#### Windows

You need

- the Build Tools for Visual Studio 2022 with "Desktop development with C++", which bring CMake and Ninja,
- the [Vulkan SDK](https://vulkan.lunarg.com/),
- the `SDL3-devel-...-VC.zip` file of [SDL 3](https://github.com/libsdl-org/SDL/releases), unpacked,
- a shared build of [FFmpeg](https://ffmpeg.org/download.html#build-windows) 7 or newer with its `include` and `lib`
  folders, unpacked, and its `bin` folder in your `PATH`,
- Python 3.12 or newer.

Then, in the "x64 Native Tools Command Prompt":

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DSDL3_DIR=C:\path\to\SDL3\cmake -DFFMPEG_DIR=C:\path\to\ffmpeg
cmake --build build
```

The programs are then in `build\`. Where this page says `build/framaleon-live`, type `build\framaleon-live`, and `python`
for `python3`. Windows must allow desktop apps to use the camera and the microphone (Settings, Privacy & security): a
capture card counts as both. On Windows N, install the Media Feature Pack.

If you want an AI agent to set it up, give it [AGENTS.md](AGENTS.md).

## Usage

Turn off HDCP in the console's settings if it has that option, then open Framaleon. If you built it yourself, run

```sh
build/framaleon-live
```

With a ready-made download, leave out `build/` in the commands on this page. On macOS, the app is
`/Applications/Framaleon.app/Contents/MacOS/framaleon-live` in the terminal.

It opens the first capture card it finds. You can pick another one in the settings. To try it without a card, play a video as
if it came from one: `build/framaleon-live --input video.mp4 --loop`

| Key | |
|---|---|
| F1 | statistics |
| F2 | settings |
| F11 | fullscreen |
| R, H | frame generation, HUD protection on and off |
| F, L | next motion detail, next display delay |
| M | mute |
| Space | pause |
| Ctrl+Q | quit |

The defaults work well for most setups. All settings are explained in the app and in [docs/settings.md](docs/settings.md).

### Playing on a Mac

- Play in fullscreen (F11). A window adds delay on macOS.
- On a MacBook without a fan, set the motion detail to Auto. High gets too slow once the Mac is hot, after a few minutes.
- For upscaling use Lanczos or MetalFX. NIS is about ten times slower on a Mac.
- If the picture stops briefly at even intervals, try one of the capture card's MJPEG modes under Input.

120 Hz screens should work but have not been tested yet.

### Video files

The `framaleon` command makes a 30 fps video smoother, in a terminal:

| System | Before the first time |
|---|---|
| macOS | `sudo mkdir -p /usr/local/bin && sudo ln -sf /Applications/Framaleon.app/Contents/Resources/framaleon /usr/local/bin/` |
| Windows | nothing, if you left "Let me start Framaleon from a terminal" ticked in the installer |
| Debian | nothing |
| Built from source | install FFmpeg, and type `python3 framaleon.py` instead of `framaleon` |

```sh
framaleon run video.mp4 -o smooth.mp4 --seconds 60
```

This converts the first 60 seconds (20 without `--seconds`) to 1080p at 59.94 fps. More examples:

| | |
|---|---|
| The whole video | `framaleon run video.mp4 -o smooth.mp4 --seconds 9999` |
| 30 seconds, from 1:30 | `framaleon run video.mp4 -o smooth.mp4 --start 90 --seconds 30` |
| Upscaled to 1440p | `framaleon run video.mp4 -o smooth.mp4 --process-size 1920x1080 --size 2560x1440` |
| Faster, for a slow graphics card | `framaleon run video.mp4 -o smooth.mp4 --motion-detail low` |
| All options | `framaleon run --help` |

The new video has no sound. With [FFmpeg](https://ffmpeg.org/download.html) you can add the original's to a whole converted video:

```sh
ffmpeg -i smooth.mp4 -i video.mp4 -map 0:v -map 1:a -c copy smooth-with-sound.mp4
```

## Comparison

We took 60 fps recordings of five games, removed every second frame, had each method generate it again and compared that with
the real one. That makes 300 generated frames for each method, all in 1080p.

| | Framaleon | Apple, low latency | Apple, high quality | FSR 3 | MihawkGen |
|---|---|---|---|---|---|
| Difference from the real frame (LPIPS, lower is better) | **0.066** | 0.084 | 0.069 | 0.112 | 0.098 |
| Flicker between real and generated frames (lower is better) | **1.4 %** | 9.0 % | 6.6 % | 5.6 % | 8.2 % |
| Fine detail (the real frame has 100 %) | **99 %** | 84 % | 88 % | 112 % | 85 % |
| Frames where Framaleon was closer to the real one (LPIPS) | | 293 of 300 | 218 of 300 | 300 of 300 | 296 of 300 |

In plain pixel error (PSNR and SSIM), Framaleon and Apple are about equal.

GPU time per generated frame in 1080p:

| | Framaleon | Apple, low latency | Apple, high quality | FSR 3 | MihawkGen |
|---|---|---|---|---|---|
| GTX 1050 Ti | 19 ms | | | 31 ms | 18 ms |
| MacBook Air M4 | 20 ms | 11 ms | 62 to 64 ms | | |

Framaleon's time covers the whole app; without HUD protection it is 16 ms on the GTX 1050 Ti. The other times are only the frame
generation.

Framaleon ran with the default settings. Apple's two are the frame interpolation and the frame rate conversion of VideoToolbox in
macOS 27.2.1. FSR 3 is FSR 3.1.6 working from the picture alone, as it has to with a capture card; in games that support it, it
gets more information and looks better. MihawkGen is the frame generation in VeyAmux.

## Performance

GPU time per frame of a 30 fps game on a GTX 1050 Ti, with the default settings. It has to stay below 33 ms.

| Output | Without sharpening | Sharpening 0.5 |
|---|---|---|
| 1080p | 19.7 ms | 20.4 ms |
| 1440p | 22.6 ms | 24.1 ms |
| 4K | 26.0 ms | 30.5 ms |

At 1080p, Low motion detail takes 12 ms, Medium 17 ms, High (the default) 20 ms and Max 29 ms. Max is too slow for this card.

A MacBook Air M4 needs about 20 ms at 1080p, and about 29 ms once it is hot. Upscaling comes on top, for every picture shown:

| MacBook Air M4 | to 1440p | to 4K |
|---|---|---|
| Lanczos | 1.0 ms | 1.9 ms |
| MetalFX | 1.0 ms | 2.0 ms |
| NIS | 8.9 ms | 19.8 ms |

More numbers are in [docs/performance.md](docs/performance.md).

## Troubleshooting

Start with

```sh
framaleon doctor
```

It lists your graphics cards, marks the one Framaleon uses, and shows what each supports and which encoders work.

| Problem | What to do |
|---|---|
| "GPU: too slow", or the picture stutters | Set the motion detail to Auto or lower, turn off sharpening, or raise the display delay. |
| Motion stutters although the GPU has time to spare | Try Compressed under Input, Advanced, Repeated frames. |
| No picture from the card | Check that no other program uses it and that the console does not send HDCP. |
| Small stops at even intervals | The card may not keep the console's rhythm. Try another mode under Input, such as MJPEG. |
| "No permission to use /dev/video0" | Add yourself to the `video` group and log in again. |
| No picture from the card on a Mac | Allow the camera and the microphone for Framaleon, or for your terminal if you built it, under Privacy & Security. |
| Colours or blacks look wrong | Set the colours and the black level under Input, Advanced. |
| "Windows does not let this app use the camera" | Click "Open the camera settings" and turn on access for desktop apps. If it is on, an antivirus program with webcam protection may block the card. |
| The app shows no card, but found a webcam | If it is your capture card, choose it under Input, Card. |
| "No usable graphics card was found" | Framaleon needs a graphics card with Vulkan 1.2. If your computer has one, install or update its driver. |
| No sound | The Input tab says why. If the card's sound was not found, choose it under Input, Sound from. If it is not listed, check that the card's driver installed its sound too: some drivers do that in a separate step. |
| Sound and picture are apart | Move the audio offset. |
| The wrong graphics card is used | Choose one under Picture, Advanced, or with `--gpu`. `doctor` lists the names. |

## Help with testing

We only have a GTX 1050 Ti and a MacBook Air M4, so we appreciate every test on another computer. These would help most:

- AMD and Intel graphics cards, and newer NVIDIA cards
- other capture cards
- 120 Hz screens

[Open an issue](https://github.com/delyan-boychev/framaleon/issues/new/choose): the form asks for what we need. If you built
Framaleon from source, please add what these two commands print:

```sh
python3 framaleon.py doctor
build/framaleon-live --config none --input video.mp4 --loop --seconds 20
```

Any 30 fps game video in 1080p will do. A report that everything works helps too.

## Contributing

[CONTRIBUTING.md](CONTRIBUTING.md) says how to send a change, and [docs/development.md](docs/development.md) describes the tests
and the source folders. Please report security problems privately, as [SECURITY.md](SECURITY.md) says.

## Credits

Framaleon builds on [RIFE](https://github.com/hzwer/Practical-RIFE) by Zhewei Huang et al. (MIT) and its ncnn
conversion by nihui and TNTwise (MIT), [PushFPS](https://github.com/DosukaSOL/PushFPS),
[Veyra-NRVideo](https://github.com/Likely7/Veyra-NRVideo) and [VeyAmux](https://github.com/8BiTw0LF/VeyAmux) (GPL-3.0),
[NVIDIA Image Scaling](https://github.com/NVIDIAGameWorks/NVIDIAImageScaling) (MIT), AMD's FidelityFX CAS (MIT),
[Dear ImGui](https://github.com/ocornut/imgui) (MIT), the [DejaVu](https://dejavu-fonts.github.io/) fonts, SDL and FFmpeg. The
logo's lettering is [Manrope](https://github.com/googlefonts/manrope) (OFL). [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) has
the details, and [models/README.md](models/README.md) describes the networks.

## Licence

GPL-3.0-or-later, see [LICENSE](LICENSE).
