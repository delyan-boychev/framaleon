# Third-party code

Copied unchanged into this repository so the build needs no network access.

| Directory | Source | Version | Licence |
|---|---|---|---|
| `nis/` | [NVIDIA Image Scaling SDK](https://github.com/NVIDIAGameWorks/NVIDIAImageScaling), via VeyAmux `third_party/nis` at commit 5294e54c | 1.0.x, upstream commit in `nis/VERSION` | MIT (`nis/licence.txt`) |
| `fonts/` | DejaVu Sans and DejaVu Sans Mono from Debian's fonts-dejavu-core (framaleon-live's overlay) | 2.37, SHA-256 in `fonts/README` | Bitstream Vera licence (`fonts/LICENSE`) |
| `imgui/` | [Dear ImGui](https://github.com/ocornut/imgui/releases/tag/v1.93.1): the core, the SDL3 and Vulkan backends and `misc/fonts/binary_to_compressed_c.cpp` (framaleon-live's overlay) | v1.93.1, tarball SHA-256 in `imgui/README` | MIT (`imgui/LICENSE.txt`) |
| `nv-codec-headers/` | [FFmpeg nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers/tree/n13.0.19.0) `include/ffnvcodec/` | n13.0.19.0 | MIT (in each header) |

SHA-256 of the NVENC headers, as pinned before they were vendored:

- `nvEncodeAPI.h` 4fe4094541ef0f8a13249d97a8692dc5f835a6e9dd42eeadb3e2f7321d54dc7e
- `dynlink_cuda.h` 2c74cf9b0ace0503ca18d2c43645d6cb1ec0dd7ea7163f7880bba5141586f275
