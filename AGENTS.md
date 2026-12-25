# Setting up Framaleon, for AI agents

Follow these steps in order. Run every command in the repository's folder. Ask the user before anything that needs `sudo`, an
administrator or a new program.

1. **Install the tools and build.** Use the commands for the user's system under "Build from source" in [README.md](README.md).
   On Linux and macOS the build itself is `python3 scripts/build.py`. It downloads nothing. The programs are then in `build/`.
   If the user only wants to play, the README's ready-made downloads need no build.
2. **Check the graphics card:** `python3 framaleon.py doctor`. It must exit with 0 and mark one card as chosen. A card of the
   type "CPU (software)" is far too slow to play with: the graphics driver is missing.
3. **Check the live app without a screen or a card.** This must end by itself with exit code 0:

   ```sh
   build/framaleon-live --config none --pattern --render-to none --seconds 2
   ```

4. **Look for the capture card:** `build/framaleon-live --list-devices` prints the capture cards, sound devices and screens.
5. **Hand over to the user:** they start `build/framaleon-live` and press F11 for fullscreen and F2 for the settings. The
   defaults are right for most computers.

On Windows the programs are `build\framaleon-live.exe` and so on, and Python is `python`.

Only the user can do these:

- turn off HDCP in the console's settings (else the picture stays black),
- allow the camera and the microphone on macOS and Windows, because a capture card counts as both,
- log in again on Linux after joining the `video` group.

If something fails, see "Troubleshooting" in the README. If `build/framaleon-live` is missing after the build, SDL 3 or FFmpeg's
development files were not found: install them and build again.

## Changing the code

[docs/development.md](docs/development.md) describes the tests and the folders. Before a commit, run the tests for the part you
changed and `python3 scripts/check_repo.py`. Do not add recordings of games.
