# Performance

GPU time for each frame of the game, everything included: the generated frame, HUD protection, upscaling and sharpening.
Measured in the live app on a GeForce GTX 1050 Ti with a 30 fps game in 1080p, shown at 60 fps with the default settings.
Each row is a run of about 600 game frames.

| Window | Upscaling | Sharpening | Median | 99 % are below | Late frames |
|---|---|---|---|---|---|
| 1080p | not needed | off | 19.7 ms | 19.9 ms | 0 |
| 1080p | not needed | 0.5 | 20.4 ms | 20.9 ms | 0 |
| 1440p | Lanczos | off | 22.6 ms | 23.6 ms | 0 |
| 1440p | Lanczos | 0.5 | 24.1 ms | 24.8 ms | 0 |
| 1440p | NIS | off | 22.8 ms | 23.7 ms | 0 |
| 1440p | NIS | 0.5 | 24.3 ms | 26.4 ms | 1 |
| 4K | Lanczos | off | 26.0 ms | 27.5 ms | 0 |
| 4K | Lanczos | 0.5 | 30.5 ms | 30.7 ms | 91, all in the first 6 seconds |
| 4K | NIS | off | 27.9 ms | 28.2 ms | 0 |
| 4K | NIS | 0.5 | 29.6 ms | 31.2 ms | 90 |

4K with sharpening takes nearly all that this card has. With Lanczos it is on time once the automatic display delay has gone
up to about 53 ms. With NIS some frames stay late. At Medium motion detail it is easier (26.4 ms with Lanczos, no late frames).

We also played on an Xbox Series S through a capture card, in 1080p on a 59.94 or 60 Hz screen:

| System | Motion detail | Longest session | Missed refreshes | Late frames | GPU time |
|---|---|---|---|---|---|
| Linux (Debian 13) | Medium | about 12 minutes | under 0.1 % | about 0.4 % | about 17 ms |
| Windows 11 in a virtual machine | High | about 11 minutes | under 0.1 % | under 0.1 % | about 20 ms |

A MacBook Air M4 in fullscreen needs about 20 ms for the same work, the game in 1080p at High. After a few minutes of play it
is hot and needs about 29 ms, which is too much to stay on time.

## Upscaling on a Mac

Time to upscale one picture on a MacBook Air M4 with macOS 27.2.1, at the full GPU clock. At 60 fps there are two pictures for
each frame of a 30 fps game. Two rounds of about 750 pictures each; the table has the slower one.

| | 1440p, median | 1440p, 99 % are below | 4K, median | 4K, 99 % are below |
|---|---|---|---|---|
| Lanczos | 0.97 ms | 1.04 ms | 1.87 ms | 2.64 ms |
| MetalFX | 0.99 ms | 1.18 ms | 2.02 ms | 2.73 ms |
| NIS | 8.86 ms | 11.27 ms | 19.84 ms | 22.35 ms |

With sharpening, MetalFX takes 1.3 ms at 1440p and 2.6 ms at 4K. In the live app at 4K, Lanczos and MetalFX had no late frames at
High. NIS was too slow.
