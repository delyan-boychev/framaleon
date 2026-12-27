# Building and tests

`python3 scripts/build.py --help` shows the build options. Plain CMake works too:

```sh
cmake -S . -B build -G Ninja && cmake --build build
```

`python3 scripts/package.py` makes the ready-made download for your system from the finished build, in `dist/`. GitHub makes
them for all systems for a release.

The tests need numpy, FFmpeg and a Vulkan device. Some also need Mesa's software Vulkan driver (`mesa-vulkan-drivers`) or
`xvfb-run`, and are skipped without them:

```sh
python3 -m unittest discover -s tests
```

The live app's tests run on the software driver. `FRAMALEON_TEST_GPU=1` runs them on the graphics card instead, and adds
the ones that need real time.

GitHub runs the tests on every push, and `scripts/check_repo.py`, which checks the files themselves: every file that is not
text has to be listed there, and the test pictures have to be the ones that `tests/make_scene.py` draws. A pull request that
changes only `.md` files gets a short run: the build on Debian and the tests that read these files.

`python3 scripts/lint.py` finds unused includes and imports, wrong order and bad practices in the C++ and Python code. It needs
clang-tidy, [ruff](https://docs.astral.sh/ruff/) and a finished build. `--fix` repairs the order.

Changes that players notice go into `CHANGELOG.md`, below New, Better or Fixed, in words they understand.

For a release, `python3 scripts/release.py prepare VERSION` sets the version and the date, in a pull request like any other. Then
start "Release" under Actions with that version. It builds and tries the downloads and makes a draft, with a page from the
changelog and `.github/release.md`. After the owner's approval it publishes the draft and sets the tag.

| Folder | |
|---|---|
| `src/live` | the live app: capture, sound, timing, display, settings |
| `src/rife`, `src/enhance` | frame generation and HUD protection, with their shaders |
| `src/post`, `src/color`, `src/vk` | upscaling and sharpening, colour conversion, Vulkan helpers |
| `src/worker.cpp`, `framaleon.py` | video files |
| `models` | the networks' weights |
| `tests` | tests, and their data |
| `server` | receives the reports that users agree to send |
| `third_party` | code from other projects |

These environment variables help with testing:

| Variable | |
|---|---|
| `FRAMALEON_VK_VALIDATION=PREFIX` | write Vulkan validation messages to `PREFIX-<pid>.log` |
| `FRAMALEON_HUD_PATH=native\|virtual\|shared` | how the HUD network uses the GPU's subgroups |
| `FRAMALEON_HUD_WEIGHTS=FILE` | other HUD network weights |
| `FRAMALEON_RIFE_KERNELS=N` | always use RIFE's kernel option N instead of timing them at startup |
| `FRAMALEON_RIFE_BITS=16\|32` | what RIFE precision Auto means, also for the test tools |
| `FRAMALEON_PROFILE_RIFE=1` | print the times and the choice of RIFE's kernels |
| `FRAMALEON_VRAM_CHECK=0` | start even if the video memory looks too small |
| `FRAMALEON_REPORT_URL=http://127.0.0.1:PORT` | send reports to a server on this computer |
| `FRAMALEON_REPORT_AFTER=SECONDS` | send the speed report earlier than after ten minutes |
| `FRAMALEON_ALLOW_SOFTWARE=1` | accept a software Vulkan device |
