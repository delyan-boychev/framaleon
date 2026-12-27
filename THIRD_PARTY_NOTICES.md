# Third-party notices

Framaleon is free software under the GNU General Public License, version 3 or (at your option) any later version.
The full text is in [LICENSE](LICENSE). Source files carry an `SPDX-License-Identifier: GPL-3.0-or-later` line.

## Code and designs it derives from

| Project | Author | Licence | What Framaleon takes from it |
|---|---|---|---|
| [PushFPS](https://github.com/DosukaSOL/PushFPS) | DosukaSOL and the PushFPS contributors | GPL-3.0-or-later | The HUD tracker's per-pixel stillness and contrast update (`src/enhance/shaders/hud_track.glsl`), by way of Veyra-NRVideo and VeyAmux. The HUD network was trained on its output |
| [VeyAmux](https://github.com/8BiTw0LF/VeyAmux) (commit 5294e54c) | 8BiTw0LF | GPL-3.0 (the distributed program: AGPL-3.0) | The GLSL port of the HUD tracker above. The designs of the Vulkan context, the NV12 conversion and the NIS pass informed Framaleon's own implementations; no other code is copied |
| [Veyra-NRVideo](https://github.com/Likely7/Veyra-NRVideo) | Likely7 | GPL-3.0 | The original of VeyAmux and the route by which PushFPS's HUD lock reached it |
| [FidelityFX CAS](https://github.com/GPUOpen-Effects/FidelityFX-CAS) | Advanced Micro Devices, Inc. | MIT | The sharpening method (`src/post/shaders/sharpen.comp`), written anew |

## Bundled third-party code (unchanged, in `third_party/`)

| Component | Copyright | Licence |
|---|---|---|
| [NVIDIA Image Scaling SDK](https://github.com/NVIDIAGameWorks/NVIDIAImageScaling) (`third_party/nis`) | NVIDIA Corporation & affiliates | MIT, see `third_party/nis/licence.txt` |
| [Dear ImGui](https://github.com/ocornut/imgui) v1.93.1 (`third_party/imgui`: the core, the SDL3 and Vulkan backends; framaleon-live's overlay) | Omar Cornut and the Dear ImGui contributors | MIT, see `third_party/imgui/LICENSE.txt` |
| [DejaVu fonts](https://dejavu-fonts.github.io/) 2.37: DejaVu Sans and DejaVu Sans Mono (`third_party/fonts`; framaleon-live's overlay, compiled in) | Bitstream, Inc. (Bitstream Vera); DejaVu changes in the public domain | Bitstream Vera licence, see `third_party/fonts/LICENSE` |
| [FFmpeg nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) n13.0.19.0 (`third_party/nv-codec-headers`) | NVIDIA Corporation | MIT, in each header |

The lettering of the logo (`assets/logo-*.svg`) is drawn with [Manrope](https://github.com/googlefonts/manrope) Bold, copyright 2018
The Manrope Project Authors, SIL Open Font License 1.1. The font itself is not included.

## Models

| Model | Origin | Licence |
|---|---|---|
| RIFE 4.6 flow network (`tests/data/rife-v4.6`, used by the tests) | [Practical-RIFE](https://github.com/hzwer/Practical-RIFE) by hzwer; model files from [rife-ncnn-vulkan](https://github.com/nihui/rife-ncnn-vulkan) by nihui, in TNTwise's release 20250112 | MIT, see `tests/data/rife-v4.6/LICENSE` |
| Framaleon's fine-tuned RIFE 4.6 (`models/rife-v4.6-16k`) | Fine-tuned from the model above | GPL-3.0-or-later. The original's MIT notice is in `models/rife-v4.6-16k/LICENSE-RIFE` |
| The HUD network (`models/*.flhm`) | Trained for Framaleon | GPL-3.0-or-later, as the rest of Framaleon |

RIFE is described in Z. Huang, T. Zhang, W. Heng, B. Shi and S. Zhou, *Real-Time Intermediate Flow Estimation for
Video Frame Interpolation*, ECCV 2022.

## Libraries it runs with (not in this repository)

FFmpeg (LGPL-2.1-or-later or GPL, depending on the build), SDL3 (zlib licence), the Vulkan loader (Apache-2.0) and the
graphics driver, on a Mac MoltenVK (Apache-2.0). When you build Framaleon on Linux or macOS, they come from the system, and so
they do with the ready-made Debian package. framaleon-live links
FFmpeg's libavformat, libavcodec, libavutil, libswscale and libswresample, and SDL3.

The ready-made downloads for Windows and macOS contain these libraries, unchanged, with their licences in the folder
`third_party` (on macOS inside the app, in `Contents/Resources`). Their source:

- Windows: [FFmpeg](https://github.com/BtbN/FFmpeg-Builds) as built by BtbN, and [SDL](https://github.com/libsdl-org/SDL)
- macOS: [Homebrew](https://github.com/Homebrew/homebrew-core)'s FFmpeg with the libraries it uses, SDL, the Vulkan loader and
  MoltenVK. Each formula names its source.
- Both: Python (PSF-2.0) with the libraries it uses, as built by
  [python-build-standalone](https://github.com/astral-sh/python-build-standalone), without the parts Framaleon does not need

Whoever passes such a download on also has to offer the source of these libraries.
