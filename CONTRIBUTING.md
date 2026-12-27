# Contributing

Thank you for helping. You do not have to write code: a test on a computer or capture card that we do not have helps just as
much.

## Problems and test results

[Open an issue](https://github.com/delyan-boychev/framaleon/issues/new/choose). The form asks for what we need. For a security
problem, see [SECURITY.md](SECURITY.md).

## Changes to the code

1. For anything bigger than a small fix, please open an issue first, so that you do not work on something we cannot take.
2. Build Framaleon as the [README](README.md#build-from-source) says. [docs/development.md](docs/development.md) describes the
   tests and the source folders.
3. Run the tests that belong to your change, `python3 scripts/check_repo.py` and `python3 scripts/lint.py`.
4. Open a pull request to `main`. We have to start GitHub's tests for it, so this can take a while. It can be merged when they
   all pass on Linux, macOS and Windows.

What we look for:

- **One change per pull request**, with a test if it can be tested without a capture card.
- **The same code for all systems.** Only what really differs between Linux, macOS and Windows has its own part.
- **Speed on slow computers.** A GTX 1050 Ti has 33 ms for each frame of a 30 fps game. If your change costs time there or
  on your own graphics card, please say how much.
- **Nothing recorded from games**: no pictures, video or sound. The tests draw their own scenes with `tests/make_scene.py`.
- **A line in `CHANGELOG.md`** if players notice the change, in words they understand.

Your change is published under the same licence as Framaleon, [GPL-3.0 or later](LICENSE). Code from other projects needs a licence
that fits it, and its origin has to be named.
