# Models

Framaleon reads these files directly and runs both networks with its own Vulkan shaders.

| File | What it is | SHA-256 |
|---|---|---|
| `rife-v4.6-16k/flownet.param` | RIFE 4.6's graph, in ncnn format | `724569596bcd1e7b9fa50455c604777ebed99746d2ef40aa86e31b5725f1053c` |
| `rife-v4.6-16k/flownet.bin` | RIFE 4.6, fine-tuned for Framaleon | `8d5bc519e98056f4a6ae071fa244414df576367fab2b28671a8199d6087a9823` |
| `hudmask-d1.flhm` | the HUD network, trained for Framaleon | `e88d58903b60af6db5753ae4d22f6904cddb607abcee73b618e64c5edc714ff7` |

RIFE is by Zhewei Huang et al. ([Practical-RIFE](https://github.com/hzwer/Practical-RIFE)). The fine-tuning started from
the ncnn files of the TNTwise rife-ncnn-vulkan release 20250112; the ncnn conversion and
[rife-ncnn-vulkan](https://github.com/nihui/rife-ncnn-vulkan) are by nihui and TNTwise. All of that is MIT-licensed, see
`rife-v4.6-16k/LICENSE-RIFE`. The fine-tuned network and the HUD network are licensed like Framaleon itself, GPL-3.0-or-later.

The original RIFE 4.6 weights are in `tests/data/rife-v4.6`, unchanged, because the tests compare against them:

| File | SHA-256 |
|---|---|
| `flownet.param` | `724569596bcd1e7b9fa50455c604777ebed99746d2ef40aa86e31b5725f1053c` |
| `flownet.bin` | `f334ed2260149ce0188a6dcf049844e8b0cdd912e01cbcfb63553157d2508958` |
