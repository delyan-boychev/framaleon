# Settings

Every setting is in the settings window (F2), with an explanation at the bottom of the window. Changes are saved. The
command-line options below win over the saved settings; `build/framaleon-live --help` lists all of them.

**Picture**

| Setting | Choices | Option |
|---|---|---|
| Frame generation | on, off | `--method rife`, `repeat` |
| Motion detail | Low (288 rows), Medium (384), **High (432)**, Max (576), on macOS also Auto | `--motion-detail` |
| Output | **60 fps**, 120 fps | `--output-fps` |
| HUD protection | on, off | `--hud`, `--no-hud` |
| HUD strength | Low, **Normal**, High | `--hud-strength` with -1, 0, 1 |
| Upscaling | **Lanczos**, NIS, Off, on macOS also MetalFX | `--upscale` |
| Sharpening | 0 to 1, **0** | `--sharpen` |
| RIFE precision (Advanced) | **Auto**, 16 bit, 32 bit | `--rife-bits` |

Motion detail is the size at which movement is measured, not the size of the picture. More rows follow fast and small
things better and cost more GPU time. Auto starts at High and goes one level lower when frames keep coming late. The picture
stops for a moment then. It goes up again only at the next start.

A higher HUD strength protects more of the HUD, but can also hold bits of the game that should move. Upscaling is greyed
out until the window is larger than the picture. Lanczos is the most faithful, NIS and MetalFX look sharper. With Off,
the screen enlarges it, which is softer.

RIFE precision is how exactly part of RIFE's numbers are stored. 16 bit is faster and the picture looks the same. Auto takes it
on graphics cards that calculate in 16 bits, and 32 bit on older ones such as the GTX 1050 Ti. There 16 bit still saves about
8 % of RIFE's time.

On a computer with more than one graphics card, the Picture tab also has **Graphics card** under Advanced; the option is
`--gpu` with the card's name or a part of it. Auto takes a separate card before a built-in one. A new choice applies when
you start Framaleon again. Plug your screen into the card that runs Framaleon. Computers with two real graphics cards have
not been tested yet.

**Display**

| Setting | Choices | Option |
|---|---|---|
| Fullscreen | | `--fullscreen borderless` |
| UI scale | **Automatic**, 75 % to 300 % | `--ui-scale` |
| Display delay | **Auto**, Low (30 ms), Normal (48 ms), Smooth (75 ms), Custom (20 to 100 ms) | `--display-delay` |
| Sync (Advanced) | **Auto**, every refresh, VRR | `--sync` |

The display delay is how far the picture is behind the capture card. A frame between two others can only be made once the
second has arrived, so some delay is unavoidable. Less delay leaves the GPU less time. Auto measures for a few seconds
and takes the shortest delay your computer can keep, between 30 and 75 ms. It goes up later only if frames keep coming
late, and down again once the game has run smoothly for half a minute.

When the GPU falls behind for a moment, Framaleon leaves out single generated frames that would be late anyway. The
picture then holds for one frame now and then instead of standing still.

Our Xbox Series S sends 59.94 frames a second instead of 60. A 60 Hz screen then shows one frame twice about every 17 seconds. If
your screen also offers 59.94 Hz, the Display tab says so. You change it in your system's settings, not in Framaleon.

If everything is too dark on a TV, Framaleon's own window too, the graphics card and the TV disagree about the black level. Set
the TV's HDMI black level to the other choice, or the graphics card's output to limited range.

**Overlay** sets what the statistics show and where.

**Input**

| Setting | Choices | Option |
|---|---|---|
| Capture card, mode | automatic, or one of the card's | `--device`, `--capture-mode "1920x1080@60 nv12"` |
| Sound from, to | the card's own, the system's default, or a device | `--sound-input`, `--sound-output` |
| Volume, mute | | `--volume`, `--mute` |
| Audio offset | for screens or speakers that add a delay of their own | `--sound-offset` |
| Repeated frames (Advanced) | **Auto**, Exact, Compressed | `--repeats` |
| Colours, black level (Advanced) | **Auto**, BT.709 or BT.601, limited or full | `--capture-matrix`, `--capture-range` |

The settings are stored in `~/.local/share/framaleon/live/live.cfg`, on macOS in
`~/Library/Application Support/framaleon/live/live.cfg` and on Windows in
`%APPDATA%\framaleon\live\live.cfg`. Use `--config FILE` for another file, or `--config none` for none.
