# Privacy

Framaleon works entirely on your computer. It sends nothing unless you allow it.

On the first start the app asks what you want to share, and every box is empty. You can change your choice at any time
in the settings (F2), under Reports, and see the exact data there. Everything in the app works the same without it.

**Never sent:** gameplay, pictures, sound, file names, folders, your name, your computer's name, or serial numbers.

## What you can share

Every report has the app's version, Windows, macOS or Linux, and a random code that is new for each report. We store the
day it arrived. Reports have no user ID, so we cannot tell which of them come from the same person.

| Box | When | What |
|---|---|---|
| Problems | when something fails, each problem at most once a day; after a crash, at the next start | the error's text without names and files, and the settings |
| Speed | after ten minutes, at most once a day | the speed and the settings |
| My computer | together with the others, or after ten minutes, at most once a day | the computer |

**Settings:** `frame_generation`, `motion_detail`, `motion_detail_auto`, `hud_protection`, `hud_strength`, `upscaling`,
`sharpening`, `output_fps`, `rife_precision`, `delay_auto`, `sync`, `repeated_frames`

**Speed:** `minutes` played, `source` (a capture card or a video file), `picture` size, `game_fps`, `output_fps`,
`gpu_ms` and `gpu_ms_slowest` (the graphics card's time), `delay_ms`, `delay_setting_ms`, `frames_real`,
`frames_generated`, `frames_late`, `stalls`, `refreshes_missed`

**My computer:** `system` and its version, `processor`, `processor_threads`, `memory_gb`, `graphics_card`, `driver`,
`graphics_memory_gb`, `screen` size, `refresh_hz`, `capture_card` (its model) and `capture_mode`

If the app did not close normally and you do not share problems, it asks at the next start whether to send this one
report, with the error's text and the settings. It asks at most once a day, and you can turn the question off and
on in the settings.

"Copy report" is separate. It only copies this information as text, and you decide who gets it.

## What it is for

To find and fix problems, and to learn which computers Framaleon runs well on. We may publish totals, such as the
average speed on a graphics card. We do not sell reports or use them for advertising.

## Where reports go

To a server program that we run at [Cloudflare](https://www.cloudflare.com/cloudflare-customer-dpa/), which works for us
as a processor. The database is in the EU. Cloudflare is an American company and may handle the connection outside the
EU, under the EU's standard contract terms. As with every internet connection, it sees your IP address. We use the
address for a moment to stop floods of reports, and do not store it.

Reports are deleted after 90 days. Only the developer can read them. The server program is in the [server](server) folder.

## Your rights

We process reports because you agreed to it (GDPR, Article 6(1)(a)).

- **Stop:** untick the boxes in the settings.
- **Delete:** press "Delete my reports" in the settings. Your computer keeps the codes of the reports it sent for this.
- **Ask:** you may ask for a copy, a correction or a limit on the use of your reports. Please send their codes, which are
  in the app's settings file, because we cannot find your reports without them.
- **Complain:** you can complain to the data protection authority of your country.

Responsible: Delyan Boychev, delyan.boychev05@gmail.com

If reports get something new to hold, the app asks you again first.
