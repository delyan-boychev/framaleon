# Privacy

Framaleon works entirely on your computer. It uses the internet only if you allow it, for two things: reports, and looking for a
new version.

On the first start the app asks what you want to share, and every box is empty. You can change your choice at any time
in the settings (F2), under Reports, and see the exact data there. Everything in the app works the same without it.

**Never sent:** gameplay, pictures, sound, file names, folders, your name, your computer's name, or serial numbers.

## What you can share

Every report has the app's version, Windows, macOS or Linux, and a random code that is new for each report. We store the
day it arrived. Reports have no user ID, so we cannot tell which of them come from the same person.

| Box | When | What |
|---|---|---|
| Problems | when something fails, each problem at most once a day; after a crash, at the next start | the error's text without names and files, the settings and the state |
| Speed | after ten minutes with a picture, at most once a day | the speed, the settings and the state |
| My computer | together with the others, or after ten minutes with a picture, at most once a day | the computer |

**Settings:** `frame_generation`, `motion_detail`, `motion_detail_auto`, `hud_protection`, `hud_strength`, `upscaling`,
`sharpening`, `output_fps`, `rife_precision`, `delay_auto`, `sync`, `repeated_frames`

**State** (what the app was doing): `picture_now`, such as "running" or "no signal", `capture_mode`, such as 1920x1080@60,
`sound`, such as "playing" or "not found", `full_screen`, `refresh_hz` of the screen, `build` (our download or your own),
`last_action`, such as "changed motion_detail", `camera_access` and `microphone_access` (whether the system allows them),
`first_picture_s` (how long the start took), `picture_stops`, `picture_stopped_s` and `picture_stop_reason` (how often, how
long and why the picture stopped), `solved_after_s` (when a problem went away)

**Speed:** `minutes` played, `source` (a capture card or a video file), `picture` size, `game_fps`, `output_fps`,
`gpu_ms`, `gpu_ms_slowest` and `gpu_ms_at_start` (the graphics card's time), `gpu_ms_frame_generation`, `gpu_ms_hud` and
`gpu_ms_upscaling` (its parts), `delay_ms`, `delay_setting_ms`, `frames_real`,
`frames_generated`, `frames_late`, `stalls`, `refreshes_missed`, `card_frames_lost`,
`card_frames_skipped`

**My computer:** `system` and its version, `processor`, `processor_threads`, `memory_gb`, `graphics_card`, `driver`,
`graphics_memory_gb`, `screen` size, `refresh_hz`, `capture_card` (its model)

If the app did not close normally and you do not share problems, it asks at the next start whether to send this one
report, with the error's text, the settings and the state. It asks at most once a day, and you can turn the question off and
on in the settings.

"Copy report" is separate. It only copies this information as text, and you decide who gets it.

## Looking for a new version

If you say yes, the app reads a small file with the newest version from our releases at GitHub, when it starts and every two
hours. It sends nothing about you or your computer. As with every internet connection, GitHub sees your IP address, see
[GitHub's privacy statement](https://docs.github.com/en/site-policy/privacy-policies/github-general-privacy-statement). You can
turn this off in the settings, under Reports.

## What the reports are for

To find and fix problems, and to learn which computers Framaleon runs well on. We may publish totals, such as the
average speed on a graphics card. We do not sell reports or use them for advertising.

## Where reports go

To a server program that we run at [Cloudflare](https://www.cloudflare.com/cloudflare-customer-dpa/), which works for us
as a processor. The database is in the EU. Cloudflare is an American company and may handle the connection outside the
EU, under the EU's standard contract terms. As with every internet connection, it sees your IP address. We use the
address for a moment to stop floods of reports, and do not store it.

Reports are deleted after 90 days, and so is our count of how many arrived each day. Only the developer can read them. The server program is in the [server](server) folder.

## Your rights

We process reports because you agreed to it (GDPR, Article 6(1)(a)).

- **Stop:** untick the boxes in the settings.
- **Delete:** press "Delete my reports" in the settings. Your computer keeps the codes of the reports it sent for this.
- **Ask:** you may ask for a copy, a correction or a limit on the use of your reports. Please send their codes, which are
  in the app's settings file, because we cannot find your reports without them.
- **Complain:** you can complain to the data protection authority of your country.

Responsible: Delyan Boychev, delyan.boychev05@gmail.com

If reports get something new to hold, the app asks you again first.
