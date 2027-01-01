// SPDX-License-Identifier: GPL-3.0-or-later
// framaleon-live: shows a capture card or a video file with frame generation, live. See usage() for the options.
#include "config.h"
#include "live/app_icon.h"
#include "live/engine.h"
#include "live/install.h"
#include "live/pacing.h"
#include "live/presenter.h"
#include "live/report.h"
#include "live/run_watch.h"
#include "live/sound.h"
#include "live/ui.h"
#include "live/ui_probe.h"
#include "platform.h"
#include "resources.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <backends/imgui_impl_sdl3.h>
#include <backends/imgui_impl_vulkan.h>
#include <imgui.h>

extern "C" {
#include <libavutil/avutil.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace framaleon;
using namespace framaleon::live;

namespace {

struct AppOptions {
    bool pattern = false;
    std::string fullscreen;          // "", borderless, exclusive
    int windowWidth = 1280, windowHeight = 720;
    double seconds = 0;              // 0: until closed (or the end of the input without --loop)
    PresenterOptions presenter;
    ContextOptions::PresentQueue presentQueue = ContextOptions::PresentQueue::Separate;
    bool overlay = true;
    std::string picture;             // --process-size by name: a PictureChoice's value
    std::string config;              // the settings file; "" the default under SDL_GetPrefPath, "none" no file
    std::set<std::string> given;     // the options on the command line (they win over the settings file)
    bool headless = false;           // --dump without a window
    double requestedRefresh = 0;     // exclusive fullscreen: the mode's refresh rate
    float uiScale = 0;               // 0: the display's content scale (its DPI)
    double latchMs = 5;              // file input: wait for a due frame until this long before its vblank
    double toggleEvery = 0;          // test only: toggle fullscreen every this many seconds (swapchain re-creation)
    double cycleEvery = 0;           // test only: change the motion detail and the HUD every this many seconds (rebuilds)
    bool openSettings = false;       // test only: start with the settings panel open
    std::string settingsTab;         // test only: and on this tab
    std::string layoutCheck;         // test only: the layout matrix's output folder (off screen)
    std::vector<float> layoutScales{1.0f, 1.25f, 1.5f, 2.0f, 3.0f, 0.0f};   // 0: auto
    std::string syncMode;            // --sync auto|refresh|vrr ("": the settings file's, else auto)
    std::string demoScript;          // scripted input (see DemoScript)
    bool demoCheck = false;          // only parse and check the demo script, print it, and exit
    SoundSettings sound;
    std::string soundLog;            // test only: CSV path; also turns the sound on off screen
    bool listDevices = false;
    std::string gpu;                 // the graphics card: a UUID, a name, or a part of one
    std::string screen;              // the display to start on: a number from 1, or part of its name
    EngineOptions engine;
};

[[noreturn]] void usage(const char* message = nullptr) {
    if (message) std::fprintf(stderr, "framaleon-live: %s\n", message);
    std::fprintf(stderr,
        "usage: framaleon-live [options]\n"
        " picture:\n"
        "  --motion-detail low|medium|high|max  RIFE's motion size: 288, 384, 432 or 576 rows, or your own as ROWS or\n"
        "                                       WxH (default high). macOS also has auto: high, and lower if\n"
        "                                       frames keep coming late\n"
        "  --rife-bits auto|16|32               RIFE's precision: 16 is faster, 32 a little more exact (default\n"
        "                                       auto: 16 on cards that calculate in 16 bits, else 32)\n"
        "  --method rife|repeat                 repeat: no generated frames (default rife)\n"
        "  --output-fps 60|120                  output frame rate: the source's, or twice it (default 60)\n"
        "  --hud, --no-hud                      HUD protection (default on)\n"
        "  --hud-strength X                     how readily text and HUD are held, -1..2 (default 0)\n"
        "  --upscale lanczos|nis|none           upscaling to the window's size; none leaves it to the display. macOS also\n"
        "                                       has metalfx (default lanczos)\n"
        "  --sharpen S                          sharpening after upscaling, 0..1 (default 0)\n"
        "  --process-size SIZE                  the size frames are generated at: auto, 720p, 1080p, 1440p or 4k, as with\n"
        "                                       Picture size in the settings, or exactly WxH (default 1080p)\n"
        "  --gpu NAME|UUID                      the graphics card to use; a part of the name is enough (default: the one\n"
        "                                       in the settings, else a separate card before a built-in one)\n"
        " delay:\n"
        "  --display-delay auto|MS              how far behind the source frames are shown (default auto: the least this\n"
        "                                       computer can keep, 30 to 75)\n"
        "  --soft-landing, --no-soft-landing    slow down for a moment when the game drops a frame, which allows a shorter\n"
        "                                       delay (default on)\n"
        " display:\n"
        "  --fullscreen borderless|exclusive    (default: a window; F11 toggles borderless)\n"
        "  --window WxH                         window size (default 1280x720)\n"
        "  --screen N|NAME                      the screen to start on, from --list-devices (default: the desktop's\n"
        "                                       choice); F11 uses the screen the window is on\n"
        "  --refresh HZ                         exclusive fullscreen: the mode's refresh rate\n"
        "  --sync auto|refresh|vrr              present every refresh, or once per frame for VRR (G-Sync/FreeSync);\n"
        "                                       auto: VRR pacing where the output rate does not divide the refresh\n"
        " overlay:\n"
        "  --no-overlay                         start with the overlay off (F1 cycles its levels)\n"
        "  --ui-scale S                         size of the overlay and settings, 0.75..3 (default: the display's)\n"
        " input:\n"
        "  --list-devices                       print the capture cards, sound devices and screens, then exit\n"
        "  --device NAME                        the capture card, by name or by its id (default: the first)\n"
        "  --capture-mode MODE                  its mode: any of a size, a rate and a format, such as\n"
        "                                       \"1920x1080@60 nv12\" or \"@120\" (default: chosen automatically)\n"
        "  --capture-matrix auto|709|601        the card's colour matrix (default auto)\n"
        "  --capture-range auto|limited|full    its colour range (default auto)\n"
        "  --repeats auto|exact|compressed      how repeated frames are told from new ones (default auto)\n"
        "  --input FILE                         play a video file instead, as if it came from a card\n"
        "  --fps RATE                           the file is read at this rate (default 60000/1001)\n"
        "  --start S, --input-seconds S         start at S seconds; read at most S seconds\n"
        "  --loop                               start the file again at its end\n"
        "  --threads N                          decoder threads (default 4)\n"
        " sound:\n"
        "  --sound-input NAME|none              the device to record (default: the card's own)\n"
        "  --sound-output NAME                  the device to play on (default: the system's)\n"
        "  --volume V, --mute                   0..1 (default 1)\n"
        "  --sound-offset MS                    play the sound this much later, or earlier when negative\n"
        " other:\n"
        "  --config FILE|none                   the settings file (default: live.cfg in SDL's preferences folder)\n"
        "  --seconds S                          stop after S seconds\n"
        "  --version                            print the version, then exit\n"
        "\n"
        "For testing:\n"
        "  --pattern                            a moving test pattern instead of a video, for judging judder\n"
        "  --fake-capture FAULTS                play --input as a capture card with faults (src/live/fake_capture.h)\n"
        "  --sound-log FILE.csv                 one row per block of sound; also plays sound off screen\n"
        "  --warp-sampler NAME                  bilinear|catmull|keys|keys5|sharp5 (default sharp5)\n"
        "  --max-gap N                          longest gap in source frames that is filled, 2..4 (default 2, 3 for a\n"
        "                                       capture card, 4 at 120 fps)\n"
        "  --cut-mean M                         mean difference that counts as a scene cut (default 35)\n"
        "  --latch-ms MS                        wait for a due frame until this long before its vblank (default 5)\n"
        "  --queued N                           presents queued ahead of the screen, 1-3 (default 1)\n"
        "  --present-queue separate|shared      the presenter's queue (default separate when the GPU has one)\n"
        "  --timing-log FILE.csv                one row per present (see src/live/presenter.h)\n"
        "  --processing-log FILE.csv            one row per interval, the worker's cadence CSV columns\n"
        "  --dump FILE [--headless]             the output frames as raw NV12, --output-size WxH\n"
        "  --render-to FILE.mp4|none            off screen (needs --seconds): the presented frames, overlay included,\n"
        "                                       as H.264 video, one per vblank of a simulated display\n"
        "  --render-size WxH                    its window size (default 1920x1080); --refresh HZ (default 60);\n"
        "                                       --render-vrr on|off: try VRR with it\n"
        "  --render-qp N, --render-preset P     H.264 constant QP (default 18), NVENC preset p1..p7 (default p5)\n"
        "  --demo-script FILE                   drive the UI from a timed script (DemoScript in src/live/live_app.cpp)\n"
        "  --demo-check                         only check and print the --demo-script, then exit (1: mistakes)\n"
        "  --layout-check DIR                   off screen: every overlay state at each UI scale, DIR/WxH_*.png and\n"
        "                                       DIR/WxH-violations.txt (exit 2 on any); --layout-scales LIST\n"
        "                                       (default 1.0,1.25,1.5,2.0,3.0,0; 0: auto)\n");
    std::exit(2);
}

bool parseSize(const char* text, uint32_t& width, uint32_t& height) {
    char extra;
    return std::sscanf(text, "%ux%u%c", &width, &height, &extra) == 2 && width > 0 && height > 0;
}

// Options that were renamed. The old names still work.
std::string_view currentName(std::string_view arg) {
    if (arg == "--flow-size") return "--motion-detail";
    if (arg == "--lookahead-ms") return "--display-delay";
    if (arg == "--hud-looseness") return "--hud-strength";
    if (arg == "--hud-net") return "--hud";
    if (arg == "--no-hud-net") return "--no-hud";
    return arg;
}

AppOptions parseOptions(int argc, char** argv) {
    AppOptions options;
    EngineOptions& engine = options.engine;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = currentName(argv[i]);
        options.given.insert(std::string(arg));
        const auto value = [&]() -> const char* {
            if (i + 1 >= argc) usage(("missing value for " + std::string(arg)).c_str());
            return argv[++i];
        };
        if (arg == "--pattern") options.pattern = true;
        else if (arg == "--input") engine.input = value();
        else if (arg == "--device") engine.capture.device = value();
        else if (arg == "--capture-mode") engine.capture.mode = value();
        else if (arg == "--capture-matrix") engine.capture.matrix = value();
        else if (arg == "--capture-range") engine.capture.range = value();
        else if (arg == "--list-devices") options.listDevices = true;
        else if (arg == "--sound-input") options.sound.input = value();
        else if (arg == "--sound-output") options.sound.output = value();
        else if (arg == "--volume") options.sound.volume = float(std::atof(value()));
        else if (arg == "--mute") options.sound.mute = true;
        else if (arg == "--sound-offset") options.sound.offsetMs = std::atof(value());
        else if (arg == "--sound-log") options.soundLog = value();
        else if (arg == "--fake-capture") engine.fakeCapture = value();
        else if (arg == "--fullscreen") {
            options.fullscreen = value();
            if (options.fullscreen != "borderless" && options.fullscreen != "exclusive") usage("bad --fullscreen");
        } else if (arg == "--window") {
            uint32_t w = 0, h = 0;
            if (!parseSize(value(), w, h)) usage("bad --window");
            options.windowWidth = int(w);
            options.windowHeight = int(h);
        } else if (arg == "--refresh") options.requestedRefresh = std::atof(value());
        else if (arg == "--output-fps") {
            const int fps = std::atoi(value());
            if (fps != 60 && fps != 120) usage("--output-fps must be 60 or 120");
            engine.outputMultiple = fps / 60;
        } else if (arg == "--sync") {
            options.syncMode = value();
            SyncMode mode;
            if (!parseSyncMode(options.syncMode, mode)) usage("bad --sync");
        }
        else if (arg == "--seconds") options.seconds = std::atof(value());
        else if (arg == "--timing-log") options.presenter.timingLog = value();
        else if (arg == "--queued") options.presenter.queued = std::atoi(value());
        else if (arg == "--no-vsync") options.presenter.vsync = false;
        else if (arg == "--present-queue") {
            const std::string_view mode = value();
            if (mode == "shared") options.presentQueue = ContextOptions::PresentQueue::Shared;
            else if (mode != "separate") usage("bad --present-queue");
        } else if (arg == "--no-overlay") options.overlay = false;
        else if (arg == "--motion-detail") {
            engine.flowSize = value();
            engine.autoFlow = engine.flowSize == "auto";
            if (engine.autoFlow) engine.flowSize = "high";
        }
        else if (arg == "--rife-bits") engine.rifeBits = value();
        else if (arg == "--method") {
            const std::string_view method = value();
            if (method != "rife" && method != "repeat") usage("bad --method");
            engine.interpolate = method == "rife";
        } else if (arg == "--soft-landing") engine.softLanding = true;
        else if (arg == "--no-soft-landing") engine.softLanding = false;
        else if (arg == "--no-hud") engine.hudNet = false;
        else if (arg == "--hud") engine.hudNet = true;
        else if (arg == "--hud-strength") engine.hudLooseness = float(std::atof(value()));
        else if (arg == "--warp-sampler") engine.warpSampler = value();
        else if (arg == "--max-gap") engine.maxGap = std::atoi(value());
        else if (arg == "--cut-mean") engine.cutMean = float(std::atof(value()));
        else if (arg == "--upscale") engine.upscale = value();
        else if (arg == "--repeats") engine.repeats = value();
        else if (arg == "--screen") options.screen = value();
        else if (arg == "--gpu") options.gpu = value();
        else if (arg == "--sharpen") engine.sharpen = float(std::atof(value()));
        else if (arg == "--fps") engine.fps = value();
        else if (arg == "--process-size") {
            const std::string size = value();
            options.picture = pictureOption(size);
            if (options.picture.empty() && !parseSize(size.c_str(), engine.width, engine.height)) usage("bad --process-size");
        } else if (arg == "--start") engine.start = std::atof(value());
        else if (arg == "--threads") engine.threads = std::atoi(value());
        else if (arg == "--display-delay") {
            const std::string delay = value();
            engine.autoDelay = delay == "auto";
            if (!engine.autoDelay) engine.lookaheadMs = std::atof(delay.c_str());
        }
        else if (arg == "--loop") engine.loop = true;
        else if (arg == "--processing-log") engine.processingLog = value();
        else if (arg == "--dump") engine.dump = value();
        else if (arg == "--output-size") {
            if (!parseSize(value(), engine.outputWidth, engine.outputHeight)) usage("bad --output-size");
        }
        else if (arg == "--input-seconds") engine.inputSeconds = std::atof(value());
        else if (arg == "--ui-scale") options.uiScale = float(std::atof(value()));
        else if (arg == "--config") options.config = value();
        else if (arg == "--render-to") options.presenter.renderTo = value();
        else if (arg == "--render-vrr") options.presenter.renderVrr = std::string_view(value()) == "on";
        else if (arg == "--render-size") {
            if (!parseSize(value(), options.presenter.renderWidth, options.presenter.renderHeight)) {
                usage("bad --render-size");
            }
        } else if (arg == "--render-qp") options.presenter.renderQp = std::atoi(value());
        else if (arg == "--render-preset") options.presenter.renderPreset = value();
        else if (arg == "--latch-ms") engine.latchMs = options.latchMs = std::atof(value());
        else if (arg == "--test-toggle-fullscreen") options.toggleEvery = std::atof(value());
        else if (arg == "--test-cycle-settings") options.cycleEvery = std::atof(value());
        else if (arg == "--test-open-settings") options.openSettings = true;
        else if (arg == "--test-settings-tab") {
            options.openSettings = true;
            options.settingsTab = value();
        }
        else if (arg == "--layout-check") options.layoutCheck = value();
        else if (arg == "--layout-scales") {
            options.layoutScales.clear();
            std::stringstream list(value());
            for (std::string item; std::getline(list, item, ',');) options.layoutScales.push_back(std::stof(item));
        } else if (arg == "--demo-script") options.demoScript = value();
        else if (arg == "--demo-check") options.demoCheck = true;
        else if (arg == "--headless") options.headless = true;
        else if (arg == "--help" || arg == "-h") usage();
        else if (arg == "--version") {
            const int sdl = SDL_GetVersion();
            std::printf("framaleon-live %s (SDL %d.%d.%d, FFmpeg %s)\n", FRAMALEON_VERSION, SDL_VERSIONNUM_MAJOR(sdl),
                        SDL_VERSIONNUM_MINOR(sdl), SDL_VERSIONNUM_MICRO(sdl), av_version_info());
            std::exit(0);
        }
        else usage(("unknown option " + std::string(arg)).c_str());
    }
    if (options.demoCheck) {
        if (options.demoScript.empty()) usage("--demo-check needs --demo-script");
        return options;
    }
    if (options.listDevices) return options;
    if (options.pattern && !engine.input.empty()) usage("give one of --pattern and --input");
    if (!engine.fakeCapture.empty() && engine.input.empty()) usage("--fake-capture needs --input");
    if (!engine.dump.empty() && (engine.input.empty() || !engine.fakeCapture.empty())) usage("--dump needs --input");
    ModeWish wish;
    const CaptureSettings& capture = engine.capture;
    if (!parseModeWish(capture.mode, wish)) usage("bad --capture-mode");
    if (capture.matrix != "auto" && capture.matrix != "709" && capture.matrix != "601") usage("bad --capture-matrix");
    if (capture.range != "auto" && capture.range != "limited" && capture.range != "full") usage("bad --capture-range");
    if (!(options.sound.volume >= 0 && options.sound.volume <= 1)) usage("--volume must be 0..1");
    if (options.headless && engine.dump.empty()) usage("--headless is for --dump");
    if (!engine.dump.empty() && engine.outputMultiple != 1) usage("--dump writes the worker's 60 fps frames");
    if (!options.layoutCheck.empty()) {
        if (options.presenter.renderTo.empty()) options.presenter.renderTo = "none";
        if (!(options.seconds > 0)) options.seconds = 600;
    }
    if (!options.presenter.renderTo.empty()) {
        if (!(options.seconds > 0)) usage("--render-to needs --seconds");
        options.presenter.renderRefresh = options.requestedRefresh > 0 ? options.requestedRefresh : 60.0;
    }
    // The default gap is 33 ms, so a 120 Hz source needs 4 ticks. Console games often miss their 30 fps for a frame or
    // two, so a card's gaps are filled up to 50 ms.
    if (!options.given.count("--max-gap")) {
        if (engine.input.empty() || !engine.fakeCapture.empty()) engine.maxGap = 3;
        int numerator = 0, denominator = 1;
        if (parseRate(engine.fps, numerator, denominator) && double(numerator) / denominator > 90) engine.maxGap = 4;
    }
    if (engine.repeats != "auto" && engine.repeats != "exact" && engine.repeats != "compressed") usage("bad --repeats");
    if (options.uiScale != 0 && !(options.uiScale >= 0.75f && options.uiScale <= 3)) usage("--ui-scale must be 0.75..3");
    if (engine.rifeBits != "auto" && engine.rifeBits != "16" && engine.rifeBits != "32") {
        usage("--rife-bits must be auto, 16 or 32");
    }
    if (engine.maxGap < 2 || engine.maxGap > 4) usage("--max-gap must be 2..4");
    if (!(engine.sharpen >= 0 && engine.sharpen <= 1)) usage("--sharpen must be 0..1");
    if (!(engine.lookaheadMs >= 0 && engine.lookaheadMs <= 500)) usage("--display-delay must be auto or 0..500");
    if (engine.upscale != "lanczos" && engine.upscale != "nis" && engine.upscale != "none" &&
        !(kHasMetalFx && engine.upscale == "metalfx")) {
        usage(kHasMetalFx ? "--upscale must be lanczos, nis, metalfx or none" : "--upscale must be lanczos, nis or none");
    }
    return options;
}

double refreshOf(const SDL_DisplayMode& mode) {
    if (mode.refresh_rate_numerator > 0 && mode.refresh_rate_denominator > 0) {
        return double(mode.refresh_rate_numerator) / double(mode.refresh_rate_denominator);
    }
    return double(mode.refresh_rate);
}

// The rates that the window's screen has at its size.
std::vector<double> offeredRefreshes(SDL_Window* window) {
    std::vector<double> rates;
    const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    const SDL_DisplayMode* now = display ? SDL_GetDesktopDisplayMode(display) : nullptr;
    int count = 0;
    SDL_DisplayMode** modes = now ? SDL_GetFullscreenDisplayModes(display, &count) : nullptr;
    for (int i = 0; i < count; ++i) {
        const SDL_DisplayMode& mode = *modes[i];
        if (mode.w == now->w && mode.h == now->h && mode.pixel_density == now->pixel_density) rates.push_back(refreshOf(mode));
    }
    SDL_free(modes);
    return rates;
}

// Exact when SDL knows the fraction.
double displayRefresh(SDL_Window* window) {
    const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    const SDL_DisplayMode* mode = display ? SDL_GetCurrentDisplayMode(display) : nullptr;
    if (!mode) return 60;
    const double hz = refreshOf(*mode);
    return hz > 0 ? hz : 60;
}

// The size of the window's screen in pixels.
PictureSize screenSize(SDL_Window* window) {
    const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    const SDL_DisplayMode* mode = display ? SDL_GetCurrentDisplayMode(display) : nullptr;
    if (!mode) return {};
    const auto pixels = [&](int points) { return uint32_t(std::lround(float(points) * mode->pixel_density)); };
    return {pixels(mode->w), pixels(mode->h)};
}

// A moving test pattern: a missed or doubled frame shows as a jump. The green cell counts vblanks, the red one
// presents.
void drawPattern(int64_t frame, double fps, int64_t targetVblank, int64_t presentIndex) {
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const ImVec2 size = ImGui::GetIO().DisplaySize;
    const double vblank = double(frame) * 60.0 / fps;   // in 60 fps frames
    draw->AddRectFilled(ImVec2(0, 0), size, IM_COL32(24, 24, 24, 255));
    const float barWidth = 48;
    const float span = size.x + barWidth;
    const float x = float(std::fmod(vblank * 8.0, double(span))) - barWidth;
    draw->AddRectFilled(ImVec2(x, size.y * 0.15f), ImVec2(x + barWidth, size.y * 0.55f), IM_COL32(240, 240, 240, 255));
    const float fastX = float(std::fmod(vblank * 24.0, double(span))) - barWidth;
    draw->AddRectFilled(ImVec2(fastX, size.y * 0.58f), ImVec2(fastX + barWidth, size.y * 0.72f),
                        IM_COL32(255, 200, 40, 255));
    const int cells = 60;
    const float cell = size.x / float(cells);
    const int lit = int(targetVblank % cells);
    const int presented = int(presentIndex % cells);
    for (int i = 0; i < cells; ++i) {
        const ImU32 colour = i == lit ? IM_COL32(60, 220, 90, 255) : i == presented ? IM_COL32(220, 60, 60, 255)
                                                                                    : IM_COL32(70, 70, 70, 255);
        draw->AddRectFilled(ImVec2(i * cell + 1, size.y * 0.76f), ImVec2((i + 1) * cell - 1, size.y * 0.80f), colour);
    }
    const float square = 32;
    const float offset = float(std::fmod(vblank * 4.0, 2.0 * square));
    for (float sx = -2 * square + offset; sx < size.x; sx += square) {
        const bool light = int(std::floor((sx - offset) / square)) % 2 == 0;
        draw->AddRectFilled(ImVec2(sx, size.y * 0.84f), ImVec2(sx + square, size.y * 0.84f + square),
                            light ? IM_COL32(200, 200, 200, 255) : IM_COL32(40, 40, 40, 255));
    }
}

void checkVk(VkResult result) {
    if (result != VK_SUCCESS) std::fprintf(stderr, "framaleon-live: ImGui Vulkan call failed: %d\n", int(result));
}

int runHeadless(const AppOptions& options) {
    // Runs the engine without a window, as fast as it goes.
    VkContext context;
    std::string error;
    ContextOptions contextOptions;
    contextOptions.gpu.given = options.gpu;
    if (!context.init(contextOptions, error)) throw std::runtime_error(error);
    Engine engine(context, options.engine, /*paced=*/false);
    engine.runToEnd();
    return 0;
}

// Scripted input for demo recordings (--demo-script FILE), one action per line: "SECONDS ACTION [ARGS] [| caption]".
//   key NAME                   press a key (F1, F2, F11, Escape, R, H, F, L, Space)
//   move X Y [SECONDS]         move the pointer; values up to 1 are fractions of the window
//   click [@WINDOW] TARGET...  click the widget with this label or ID
//   wait                       change only the caption
// '#' starts a comment.
class DemoScript {
public:
    explicit DemoScript(const std::string& path) {
        std::ifstream in(path);
        if (!in) throw std::runtime_error("Cannot read the demo script " + path);
        int number = 0;
        for (std::string line; std::getline(in, line);) {
            ++number;
            std::string caption;
            bool hasBar = false;
            if (const auto bar = line.find('|'); bar != std::string::npos) {
                hasBar = true;
                caption = line.substr(bar + 1);
                line.resize(bar);
                caption.erase(0, caption.find_first_not_of(' '));
                caption.erase(caption.find_last_not_of(' ') + 1);
            }
            if (const auto hash = line.find('#'); hash != std::string::npos) line.resize(hash);
            std::istringstream words(line);
            Action action;
            if (!(words >> action.time >> action.verb)) continue;
            for (std::string word; words >> word;) action.args.push_back(word);
            action.caption = caption;
            action.hasCaption = hasBar;
            action.line = number;
            actions_.push_back(action);
        }
        std::fprintf(stderr, "Framaleon live: demo script %s, %zu actions\n", path.c_str(), actions_.size());
    }

    // Mistakes in the script, one per line.
    std::vector<std::string> problems() const {
        std::vector<std::string> found;
        double last = 0;
        for (const Action& action : actions_) {
            const auto problem = [&](const std::string& what) {
                found.push_back("line " + std::to_string(action.line) + ": " + what);
            };
            if (action.time < last) problem("the time goes backwards");
            last = std::max(last, action.time);
            if (action.verb == "key") {
                if (action.args.size() != 1) problem("key needs one key name");
                else if (SDL_GetKeyFromName(action.args[0].c_str()) == SDLK_UNKNOWN) problem("unknown key " + action.args[0]);
            } else if (action.verb == "move") {
                char* end = nullptr;
                bool numbers = action.args.size() == 2 || action.args.size() == 3;
                for (const auto& arg : action.args) {
                    std::strtod(arg.c_str(), &end);
                    numbers &= end && *end == '\0';
                }
                if (!numbers) problem("move needs X Y [SECONDS]");
            } else if (action.verb == "click") {
                if (action.args.empty() || (action.args.size() == 1 && action.args[0][0] == '@')) problem("click needs a target");
            } else if (action.verb != "wait") {
                problem("unknown action " + action.verb);
            }
        }
        return found;
    }

    void print(FILE* out) const {
        for (const Action& action : actions_) {
            std::string args;
            for (const auto& arg : action.args) args += " " + arg;
            std::fprintf(out, "%.2f %s%s%s%s\n", action.time, action.verb.c_str(), args.c_str(),
                         action.hasCaption ? " | " : "", action.caption.c_str());
        }
    }

    bool done() const { return next_ >= actions_.size() && !moving_ && releaseAt_ < 0; }
    bool over(double t) {
        if (!done()) return false;
        if (doneAt_ < 0) doneAt_ = t;
        return t - doneAt_ > 2.0;
    }

    // Pushes the events due at script time t. The size is in pointer coordinates.
    void update(double t, SDL_Window* window, Ui& ui, float width, float height) {
        const SDL_WindowID id = window ? SDL_GetWindowID(window) : 0;
        if (moving_) {
            const double f = std::clamp((t - move_.t0) / std::max(1e-3, move_.t1 - move_.t0), 0.0, 1.0);
            const double e = f * f * (3 - 2 * f);   // ease in and out
            motion(id, float(move_.x0 + (move_.x1 - move_.x0) * e), float(move_.y0 + (move_.y1 - move_.y0) * e));
            if (f >= 1) {
                moving_ = false;
                if (move_.click) {
                    button(id, true);
                    releaseAt_ = t + 0.12;
                }
            }
        }
        if (releaseAt_ >= 0 && t >= releaseAt_) {
            button(id, false);
            releaseAt_ = -1;
        }
        // One action per frame, so each one sees the effect of the last.
        if (next_ < actions_.size() && actions_[next_].time <= t && !moving_ && releaseAt_ < 0) {
            const Action& action = actions_[next_];
            const bool first = waitingSince_ < 0;
            std::string rest;
            for (const auto& arg : action.args) rest += (rest.empty() ? "" : " ") + arg;
            if (first) {
                if (action.hasCaption) ui.test().caption = action.caption;
                std::fprintf(stderr, "Framaleon live: demo %.2f s: %s %s\n", t, action.verb.c_str(), rest.c_str());
            }
            if (action.verb == "key" && !action.args.empty()) {
                key(id, action.args[0]);
            } else if (action.verb == "move" && action.args.size() >= 2) {
                float x = std::stof(action.args[0]), y = std::stof(action.args[1]);
                if (x <= 1 && y <= 1) {
                    x *= width;
                    y *= height;
                }
                startMove(t, x, y, action.args.size() >= 3 ? std::stod(action.args[2]) : 0.5, false);
            } else if (action.verb == "click" && !rest.empty()) {
                // Only look in this window, if set.
                std::string place;
                if (rest[0] == '@') {
                    const auto space = rest.find(' ');
                    place = rest.substr(1, space - 1);
                    rest = space == std::string::npos ? std::string() : rest.substr(space + 1);
                }
                float x = 0, y = 0;
                if (probe::find(rest, x, y, place)) {
                    std::fprintf(stderr, "Framaleon live: demo: \"%s\" at %.0f,%.0f\n", rest.c_str(), x, y);
                    startMove(t, x, y, 0.5, true);
                } else if (first || t - waitingSince_ < clickWait || waitedFrames_ < clickWaitFrames) {
                    // The widget may not be drawn yet, so keep looking for a while.
                    if (first) {
                        waitingSince_ = t;
                        waitedFrames_ = 0;
                    }
                    ++waitedFrames_;
                    return;
                } else {
                    std::fprintf(stderr, "Framaleon live: demo script: no widget \"%s\" on screen\n", rest.c_str());
                }
            } else if (action.verb != "wait") {
                std::fprintf(stderr, "Framaleon live: demo script: unknown action \"%s\"\n", action.verb.c_str());
            }
            waitingSince_ = -1;
            ++next_;
        }
    }

    // Called after the backend's NewFrame, which may queue the real pointer's position. The script's position must win.
    void beforeNewFrame() {
        if (x_ >= 0) ImGui::GetIO().AddMousePosEvent(x_, y_);
    }

private:
    struct Action {
        double time = 0;
        std::string verb;
        std::vector<std::string> args;
        std::string caption;
        bool hasCaption = false;
        int line = 0;
    };
    struct Move {
        double t0 = 0, t1 = 0;
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        bool click = false;
    };

    void startMove(double t, float x, float y, double seconds, bool click) {
        move_ = Move{t, t + seconds, x_ < 0 ? x : x_, y_ < 0 ? y : y_, x, y, click};
        moving_ = true;
    }
    void motion(SDL_WindowID id, float x, float y) {
        SDL_Event event{};
        event.type = SDL_EVENT_MOUSE_MOTION;
        event.motion.timestamp = SDL_GetTicksNS();
        event.motion.windowID = id;
        event.motion.x = x;
        event.motion.y = y;
        event.motion.xrel = x_ < 0 ? 0 : x - x_;
        event.motion.yrel = y_ < 0 ? 0 : y - y_;
        x_ = x;
        y_ = y;
        SDL_PushEvent(&event);
    }
    void button(SDL_WindowID id, bool down) {
        SDL_Event event{};
        event.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        event.button.timestamp = SDL_GetTicksNS();
        event.button.windowID = id;
        event.button.button = SDL_BUTTON_LEFT;
        event.button.down = down;
        event.button.clicks = 1;
        event.button.x = x_;
        event.button.y = y_;
        SDL_PushEvent(&event);
    }
    void key(SDL_WindowID id, const std::string& name) {
        const SDL_Keycode keycode = SDL_GetKeyFromName(name.c_str());
        if (keycode == SDLK_UNKNOWN) {
            std::fprintf(stderr, "Framaleon live: demo script: unknown key \"%s\"\n", name.c_str());
            return;
        }
        for (const bool down : {true, false}) {
            SDL_Event event{};
            event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            event.key.timestamp = SDL_GetTicksNS();
            event.key.windowID = id;
            event.key.key = keycode;
            event.key.scancode = SDL_GetScancodeFromKey(keycode, nullptr);
            event.key.down = down;
            SDL_PushEvent(&event);
        }
    }

    std::vector<Action> actions_;
    size_t next_ = 0;
    float x_ = -1, y_ = -1;
    Move move_;
    bool moving_ = false;
    double releaseAt_ = -1;
    double doneAt_ = -1;
    double waitingSince_ = -1;   // script time a click started waiting for its widget
    int waitedFrames_ = 0;       // frames it has waited
    static constexpr double clickWait = 1.5;
    static constexpr int clickWaitFrames = 10;
};

UpdateStatus exampleUpdate(const std::string& state) {
    using Step = UpdateStatus::Step;
    using Way = UpdateStatus::Way;
    UpdateStatus update;
    update.version = "1.2.0";
    update.current = "1.1.0";
    update.megabytes = 96;
    update.loaded = 0.42;
    update.command = "sudo apt install ~/Downloads/framaleon_1.2.0_amd64.deb";
    update.problem = "There is no internet connection.";
    update.news = {{"1.2.0", "The capture card's sound starts faster."}, {"1.2.0", "New: a lower delay on 120 Hz screens."},
                   {"1.1.1", "Fixed: the picture stopped after the console had slept."}};
    if (state != "update-command" && state != "update-page") update.way = Way::Install;
    if (state == "update-news" || state == "update-available" || state == "update-badge") update.step = Step::Available;
    if (state == "update-command" || state == "update-page") {
        update.step = Step::Available;
        update.way = state == "update-page" ? Way::Page : Way::Command;
    }
    if (state == "update-loading") update.step = Step::Loading;
    if (state == "update-ready") update.step = Step::Ready;
    if (state == "update-failed") update.step = Step::Failed;
    return update;
}

// --layout-check: draws every overlay level and settings tab at several UI scales and reports anything cut off.
class LayoutCheck {
public:
    LayoutCheck(const std::string& folder, const std::vector<float>& scales, uint32_t width, uint32_t height)
        : folder_(folder), width_(width), height_(height) {
        static const char* const kStates[] = {"pill", "pill-controls", "bar", "compact", "controls", "detailed",
                                              "detailed-all", "settings-Picture",
                                              "settings-Display", "settings-Overlay", "settings-Input", "settings-Reports",
                                              "settings-Picture-end", "settings-Display-end", "settings-Input-end",
                                              "settings-Reports-end", "no-picture", "toast", "quit-confirm",
                                              "reports", "reports-data", "crash", "crash-data",
                                              "update-question", "update-news", "update-toast", "update-available",
                                              "update-command", "update-page", "update-loading", "update-ready",
                                              "update-failed", "update-badge"};
        for (float scale : scales) {
            for (const char* state : kStates) states_.push_back({scale, state});
        }
        log_.open(folder_ + "/" + std::to_string(width) + "x" + std::to_string(height) + "-violations.txt");
    }

    bool finished() const { return index_ >= states_.size() && tail_ <= 0; }
    int64_t violations() const { return violations_; }

    // Returns whether this frame is to be checked.
    bool beforeFrame(Ui& ui, bool ready) {
        running_ = false;
        if (!ready || index_ >= states_.size()) {
            if (index_ >= states_.size()) --tail_;
            return false;
        }
        running_ = true;
        if (frame_ == 0) apply(ui, states_[index_]);
        return frame_ == kSettle;
    }
    // Call after ImGui::Render.
    void afterFrame(Presenter& presenter, const Ui& ui, bool checked) {
        if (!running_) return;
        if (checked) {
            const State& state = states_[index_];
            std::string name = state.name;
            for (char& c : name) {
                if (c == ' ' || c == '/') c = '_';
            }
            char file[256];
            char scale[16] = "auto";
            if (state.scale > 0) std::snprintf(scale, sizeof scale, "s%.2f", double(state.scale));
            std::snprintf(file, sizeof file, "%s/%ux%u_%s_%s.png", folder_.c_str(), width_, height_, scale,
                          name.c_str());
            presenter.captureNext(file);
            for (const std::string& line : probe::takeViolations()) {
                char prefix[96];
                std::snprintf(prefix, sizeof prefix, "%ux%u scale %s (%.2f) %s: ", width_, height_,
                              state.scale > 0 ? "set" : "auto", double(ui.scale()), state.name);
                log_ << prefix << line << '\n';
                std::fprintf(stderr, "Framaleon live: layout: %s%s\n", prefix, line.c_str());
                ++violations_;
            }
            log_.flush();
        }
        if (++frame_ > kSettle) {
            frame_ = 0;
            ++index_;
        }
    }

private:
    struct State {
        float scale;
        const char* name;
    };
    static constexpr int kSettle = 4;   // frames for auto-sized windows and the new scale to settle

    void apply(Ui& ui, const State& state) {
        const std::string name = state.name;
        ui.config().scale = state.scale;
        ui.config().bar = name == "bar";
        ui.test().stress = true;
        ui.test().openAll = name == "detailed-all" || name.rfind("settings-", 0) == 0;
        ui.test().tab.clear();
        ui.test().noPicture = name == "no-picture";
        ui.test().scrollDown = name.size() > 4 && name.compare(name.size() - 4, 4, "-end") == 0;
        ui.hideToast();
        ui.closeSettings();
        ui.showQuitConfirm(name == "quit-confirm");
        ui.test().askReports = name.rfind("reports", 0) == 0;
        ui.test().askCrash = name.rfind("crash", 0) == 0;
        ui.test().reportData = name == "reports-data" || name == "crash-data";
        ui.test().controls = name == "controls" || name == "pill-controls";
        ui.test().askUpdates = name == "update-question";
        ui.test().news = name == "update-news";
        ui.setUpdate(exampleUpdate(name));
        int level = 1;
        if (name == "compact" || name == "controls" || name == "quit-confirm") level = 2;
        if (name.rfind("detailed", 0) == 0) level = 3;
        if (name.rfind("settings-", 0) == 0) {
            level = 2;
            ui.test().tab = name.substr(9, name.find('-', 9) - 9);
            ui.openSettings();
        }
        if (exampleUpdate(name).step != UpdateStatus::Step::None && name != "update-news" &&
            name != "update-badge") {
            level = 2;
            ui.test().tab = "Picture";
            ui.openSettings();
        }
        if (name == "toast") level = 0;
        ui.config().level = level;
        if (name == "toast") ui.showToast();
        if (name == "update-toast") ui.showMessage("Framaleon 1.2.0 is available. Press F2 to get it.");
    }

    std::string folder_;
    uint32_t width_, height_;
    std::vector<State> states_;
    size_t index_ = 0;
    bool running_ = false;   // this frame shows a state of the matrix
    int frame_ = 0, tail_ = 8;   // tail: frames after the last state, for the last capture to be read back
    int64_t violations_ = 0;
    std::ofstream log_;
};

struct Screen {
    SDL_DisplayID id;
    std::string name;
};

std::vector<Screen> screens() {
    std::vector<Screen> found;
    int count = 0;
    SDL_DisplayID* const ids = SDL_GetDisplays(&count);
    for (int i = 0; i < count; ++i) {
        const char* const name = SDL_GetDisplayName(ids[i]);
        found.push_back({ids[i], name ? name : "Unknown"});
    }
    SDL_free(ids);
    return found;
}

SDL_DisplayID findScreen(const std::string& wanted) {
    const auto all = screens();
    for (size_t i = 0; i < all.size(); ++i) {
        if (wanted == std::to_string(i + 1) || all[i].name.find(wanted) != std::string::npos) return all[i].id;
    }
    throw std::runtime_error("no screen \"" + wanted + "\" (see --list-devices)");
}

RunMarker runMarker;

const char* accessName(Access access) {
    return access == Access::Allowed ? "allowed" : access == Access::Denied ? "not allowed" : "not asked yet";
}

// Where reports go. The environment variable is for tests with a server on this computer.
std::string reportUrl() {
    const char* const given = std::getenv("FRAMALEON_REPORT_URL");
    if (given && std::string_view(given).rfind("http://127.0.0.1:", 0) == 0) return given;
    return FRAMALEON_REPORT_URL;
}

// Where a downloaded version is kept: beside the settings.
std::string updateFolder(const std::string& configPath) { return configPath + ".update"; }

// Where the newest release's update.txt is. The environment variables are for tests with a server on this computer.
std::unique_ptr<Updater> makeUpdater(const std::map<std::string, std::string>& config, const std::string& configPath) {
    const char* const given = std::getenv("FRAMALEON_UPDATE_URL");
    const bool test = given && std::string_view(given).rfind("http://127.0.0.1:", 0) == 0;
    const char* const every = std::getenv("FRAMALEON_UPDATE_EVERY");
    const char* const key = std::getenv("FRAMALEON_UPDATE_KEY");
    const char* const downloads = SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS);
    const std::string folder = !configPath.empty() && canInstall() ? updateFolder(configPath) : "";
    return std::make_unique<Updater>(test ? given : FRAMALEON_UPDATE_URL, test && key ? key : kUpdateKey, FRAMALEON_VERSION,
                                     downloads ? downloads : "", folder, config,
                                     test && every ? std::chrono::milliseconds(std::atoi(every)) : std::chrono::hours(2));
}

// Names that a message may hold, but a report must not.
std::vector<std::string> secretNames(const AppOptions& options, const std::string& configPath) {
    std::vector<std::string> names{options.engine.input, configPath};
    if (const size_t slash = options.engine.input.find_last_of("/\\"); slash != std::string::npos) {
        names.push_back(options.engine.input.substr(slash + 1));
    }
    for (const char* name : {"HOME", "USERPROFILE", "USER", "USERNAME", "COMPUTERNAME", "HOSTNAME"}) {
        if (const char* value = std::getenv(name)) names.push_back(value);
    }
    return names;
}

void addGpu(ReportFields& computer, const VkContext& context) {
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    vkGetPhysicalDeviceProperties2(context.physical(), &properties);
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(context.physical(), &memory);
    VkDeviceSize largest = 0;
    for (uint32_t i = 0; i < memory.memoryHeapCount; ++i) {
        if (memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) largest = std::max(largest, memory.memoryHeaps[i].size);
    }
    computer.emplace_back("graphics_card", context.deviceName());
    computer.emplace_back("driver", std::string(driver.driverName) + " " + driver.driverInfo);
    computer.emplace_back("graphics_memory_gb", std::round(double(largest) / (1 << 30)));
}

ReportFields computerFacts() {
    ReportFields facts;
    facts.emplace_back("system", systemName());
    facts.emplace_back("processor", processorName());
    facts.emplace_back("processor_threads", double(SDL_GetNumLogicalCPUCores()));
    facts.emplace_back("memory_gb", std::round(SDL_GetSystemRAM() / 1024.0));
    return facts;
}

ReportFields reportedSettings(const LiveSettings& settings, const Ui& ui) {
    return {{"frame_generation", settings.rife},
            {"motion_detail", settings.flow},
            {"motion_detail_auto", settings.autoFlow},
            {"hud_protection", settings.hud},
            {"hud_strength", double(settings.hudLooseness)},
            {"upscaling", settings.upscale},
            {"sharpening", double(settings.sharpen)},
            {"output_fps", 60.0 * settings.outputMultiple},
            {"rife_precision", settings.rifeBits},
            {"delay_auto", settings.autoDelay},
            {"sync", std::string(syncModeName(ui.config().sync))},
            {"repeated_frames", settings.repeats}};
}

std::string soundState(const SoundStatus& sound, const std::string& wanted) {
    if (sound.problem.empty()) return wanted == "none" ? "none chosen" : sound.playing ? "playing" : "waiting";
    if (sound.page == kSoundPage) return "turned off";
    if (sound.page == kMicrophonePage) return "blocked";
    return sound.problem.find("not found") != std::string::npos ? "not found" : "failed";
}

// What the app is doing. The run's marker keeps this part for a report about a crash.
ReportFields reportedState(Engine& engine, const Sound* sound, const Presenter& presenter, const Ui& ui, bool fullscreen,
                           const std::string& lastAction) {
    ReportFields state;
    if (engine.capturing()) {
        const CaptureStatus card = engine.captureStatus();
        const std::string reason = stopReason(card);
        state.emplace_back("picture_now", reason.empty() ? std::string("running") : reason);
        if (!card.mode.empty()) state.emplace_back("capture_mode", card.mode);
    }
    if (sound) state.emplace_back("sound", soundState(sound->status(), ui.input().sound.input));
    state.emplace_back("full_screen", fullscreen);
    state.emplace_back("refresh_hz", presenter.refreshHz());
    state.emplace_back("build", std::string(FRAMALEON_REPORT_URL[0] ? "download" : "own"));
    state.emplace_back("last_action", lastAction);
    return state;
}

// What a report says about the running app. `facts`: the parts of the computer that do not change.
Report makeReport(const ReportFields& facts, Engine* engine, const Sound* sound, const Presenter& presenter, const Ui& ui,
                  SDL_Window* window, const RunWatch& watch, bool fullscreen, const std::string& lastAction) {
    Report report;
    report.computer = facts;
    const SDL_DisplayMode* const mode = window ? SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(window)) : nullptr;
    if (mode) {
        report.computer.emplace_back("screen", std::to_string(std::lround(float(mode->w) * mode->pixel_density)) + "x" +
                                                   std::to_string(std::lround(float(mode->h) * mode->pixel_density)));
    }
    if (!engine) return report;
    const EngineSnapshot now = engine->snapshot();
    if (now.capturing && !now.capture.model.empty()) {
        report.computer.emplace_back("capture_card", cleanModel(now.capture.model));
    }
    report.settings = reportedSettings(engine->settings(), ui);
    report.state = reportedState(*engine, sound, presenter, ui, fullscreen, lastAction);
    if (now.capturing) {
        for (const auto& [name, access] : {std::pair{"camera_access", cameraAccess()}, {"microphone_access", microphoneAccess()}}) {
            if (access != Access::Unknown) report.state.emplace_back(name, std::string(accessName(access)));
        }
        if (watch.firstPictureSec() >= 0) report.state.emplace_back("first_picture_s", watch.firstPictureSec());
        report.state.emplace_back("picture_stops", double(watch.stops()));
        if (watch.stops()) {
            report.state.emplace_back("picture_stopped_s", std::round(watch.stoppedSec()));
            report.state.emplace_back("picture_stop_reason", watch.stopReason());
        }
    }
    const auto usual = [](double median, double current) { return median >= 0 ? median : current; };
    using Stage = FramePipeline;
    report.speed = {{"minutes", std::round(watch.pictureSec() / 60)},
                    {"source", std::string(now.capturing ? "capture card" : "video file")},
                    {"picture", std::to_string(now.outWidth) + "x" + std::to_string(now.outHeight)},
                    {"game_fps", usual(watch.usualFpsIn(), now.fpsIn)},
                    {"output_fps", usual(watch.usualFpsOut(), now.fpsOut)},
                    {"gpu_ms", now.gpuP50},
                    {"gpu_ms_slowest", now.gpuP99},
                    {"gpu_ms_frame_generation", now.stageMs[Stage::Interpolate]},
                    {"gpu_ms_hud", now.stageMs[Stage::HudPass]},
                    {"gpu_ms_upscaling", now.stageMs[Stage::Upscale] + now.stageMs[Stage::Sharpen]},
                    {"delay_ms", usual(watch.usualDelayMs(), now.latencyMs)},
                    {"delay_setting_ms", now.lookaheadMs},
                    {"frames_real", double(now.real)},
                    {"frames_generated", double(now.generated)},
                    {"frames_late", double(now.late)},
                    {"stalls", double(now.stalls)},
                    {"refreshes_missed", double(presenter.stats().missed - watch.missedWithout())}};
    if (watch.gpuMsAtStart() >= 0) report.speed.emplace_back("gpu_ms_at_start", watch.gpuMsAtStart());
    if (now.capturing) {
        report.speed.emplace_back("card_frames_lost", double(now.capture.missing));
        report.speed.emplace_back("card_frames_skipped", double(now.capture.skipped));
    }
    return report;
}

// A missing card is no fault, and neither is a question of the system's.
bool worthReporting(const std::string& problem) {
    const auto ends = [&](std::string_view end) {
        return problem.size() >= end.size() && problem.compare(problem.size() - end.size(), end.size(), end) == 0;
    };
    const auto begins = [&](std::string_view start) { return problem.rfind(start, 0) == 0; };
    return !problem.empty() && !begins("no capture card found") && !begins("macOS asks") && !begins("Windows asks") &&
           !ends("not found") && !ends("unplugged");
}

std::string settingsPath(const AppOptions& options) {
    if (options.config == "none") return {};
    if (!options.config.empty()) return options.config;
    char* const folder = SDL_GetPrefPath("framaleon", "live");
    if (!folder) return {};
    const std::string path = std::string(folder) + "live.cfg";
    SDL_free(folder);
    return path;
}

int runWindowed(const AppOptions& options) {
    const bool render = !options.presenter.renderTo.empty();
    SDL_SetAppMetadata("Framaleon", nullptr, "framaleon");
    if (!SDL_Init(render ? SDL_INIT_EVENTS : SDL_INIT_VIDEO)) {
        throw std::runtime_error(std::string("SDL_Init: ") + SDL_GetError());
    }
    const std::string configPath = settingsPath(options);
    if (!configPath.empty() && installing(updateFolder(configPath))) {
        // Starting now would delete the downloaded version, and this one is about to be replaced.
        const char* const text = "The new version is still being installed. Please open Framaleon again in a few seconds.";
        std::fprintf(stderr, "%s\n", text);
        if (!render) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Framaleon is being updated", text, nullptr);
        SDL_Quit();
        return 0;
    }
    SDL_Window* window = nullptr;
    if (!render) {
        SDL_WindowFlags flags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
        const SDL_PropertiesID wanted = SDL_CreateProperties();
        SDL_SetStringProperty(wanted, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Framaleon live");
        SDL_SetNumberProperty(wanted, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, options.windowWidth);
        SDL_SetNumberProperty(wanted, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, options.windowHeight);
        SDL_SetNumberProperty(wanted, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, Sint64(flags));
        if (!options.screen.empty()) {
            const Sint64 position = SDL_WINDOWPOS_CENTERED_DISPLAY(findScreen(options.screen));
            SDL_SetNumberProperty(wanted, SDL_PROP_WINDOW_CREATE_X_NUMBER, position);
            SDL_SetNumberProperty(wanted, SDL_PROP_WINDOW_CREATE_Y_NUMBER, position);
        }
        window = SDL_CreateWindowWithProperties(wanted);
        SDL_DestroyProperties(wanted);
        if (!window) {
            const std::string why = SDL_GetError();
            const bool vulkan = why.find("ulkan") != std::string::npos;   // SDL asks the driver first
            throw std::runtime_error(vulkan ? kNoGraphicsCard : "SDL_CreateWindow: " + why);
        }
        setAppIcon(window);
        SDL_SetWindowMinimumSize(window, std::min(options.windowWidth, 640), std::min(options.windowHeight, 360));
    }
    if (render) {
    } else if (options.fullscreen == "exclusive") {
        SDL_DisplayMode mode{};
        const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
        const SDL_DisplayMode* desktop = SDL_GetDesktopDisplayMode(display);
        // Default to the desktop's rate, so the display mode does not change.
        const float refresh = options.requestedRefresh > 0 ? float(options.requestedRefresh)
                                                           : desktop ? desktop->refresh_rate : 0.0f;
        if (desktop && SDL_GetClosestFullscreenDisplayMode(display, desktop->w, desktop->h, refresh, false, &mode)) {
            std::fprintf(stderr, "Framaleon live: exclusive fullscreen %dx%d at %.3f Hz\n", mode.w, mode.h,
                         double(mode.refresh_rate));
            SDL_SetWindowFullscreenMode(window, &mode);
        } else {
            std::fprintf(stderr, "framaleon-live: no exclusive mode found (%s); borderless instead\n", SDL_GetError());
        }
        SDL_SetWindowFullscreen(window, true);
    } else if (options.fullscreen == "borderless") {
        SDL_SetWindowFullscreenMode(window, nullptr);
        SDL_SetWindowFullscreen(window, true);
    }
    if (window) SDL_SyncWindow(window);

    // The command line wins over the settings file.
    std::map<std::string, std::string> config = configPath.empty() ? std::map<std::string, std::string>{}
                                                                    : loadConfig(configPath);
    UiConfig uiConfig;
    readUiConfig(config, uiConfig);

    showThatItRuns();
    Reporter reporter(reportUrl(), config);
    const std::unique_ptr<Updater> updater = makeUpdater(config, configPath);
    const std::vector<std::string> secrets = secretNames(options, configPath);
    Report lastRun;   // its problem, or none
    if (reporter.available() && !configPath.empty()) {
        lastRun = runMarker.start(configPath + ".running", secrets);
    }

    ContextOptions contextOptions;
    contextOptions.offscreenPresenter = render;
    contextOptions.gpu = {options.gpu, -1, uiConfig.gpuUuid, uiConfig.gpuName, false};
    Uint32 count = 0;
    const char* const* names = render ? nullptr : SDL_Vulkan_GetInstanceExtensions(&count);
    if (!render && !names) {
        throw std::runtime_error(std::string("SDL_Vulkan_GetInstanceExtensions: ") + SDL_GetError());
    }
    for (Uint32 i = 0; i < count; ++i) contextOptions.instanceExtensions.emplace_back(names[i]);
    if (!render) contextOptions.createSurface = [window](VkInstance instance) {
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        if (!SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface)) {
            std::fprintf(stderr, "framaleon-live: SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
            return VkSurfaceKHR(VK_NULL_HANDLE);
        }
        return surface;
    };
    contextOptions.presentQueue = options.presentQueue;
    int status = 0;
    std::string failure;
    {
        VkContext context;
        std::string error;
        if (!context.init(contextOptions, error)) throw std::runtime_error(error);
        std::fprintf(stderr, "Framaleon live: %s, present queue %s (family %u), present wait %s\n",
                     context.deviceName().c_str(), context.presentSharesQueue() ? "shared with compute" : "separate",
                     context.presentFamily(),
                     context.displayTiming() ? "no, display timing" : context.presentWait() ? "yes" : "no");
        std::mutex deviceLock;
        RunStats stats;
        Presenter presenter(context, window, options.presenter, deviceLock);
        presenter.setStats(&stats);
        if (!render) presenter.setRefresh(displayRefresh(window));
        std::fprintf(stderr, "Framaleon live: display refresh %.3f Hz%s\n", presenter.refreshHz(),
                     render ? " (simulated present clock)" : "");
        // For matching the timing log with other logs.
        std::fprintf(stderr, "Framaleon live: clock host %.6f = unix %.6f\n", hostSeconds(),
                     std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count());

        if (!options.syncMode.empty()) parseSyncMode(options.syncMode, uiConfig.sync);
        if (options.uiScale > 0) uiConfig.scale = options.uiScale;
        if (!options.overlay) uiConfig.level = 0;
        if (!options.picture.empty()) uiConfig.picture = options.picture;
        EngineOptions engineOptions = options.engine;
        LiveSettings defaults;   // the command line's (or the built-in) choices: "Reset all settings"
        defaults.rife = engineOptions.interpolate;
        defaults.hud = engineOptions.hudNet;
        defaults.hudLooseness = engineOptions.hudLooseness;
        defaults.softLanding = engineOptions.softLanding;
        defaults.flow = engineOptions.flowSize;
        defaults.autoFlow = engineOptions.autoFlow;
        defaults.rifeBits = engineOptions.rifeBits;
        defaults.lookaheadMs = engineOptions.lookaheadMs;
        defaults.autoDelay = engineOptions.autoDelay;
        defaults.upscale = engineOptions.upscale;
        defaults.sharpen = engineOptions.sharpen;
        defaults.outputMultiple = engineOptions.outputMultiple;
        defaults.repeats = engineOptions.repeats;
        {
            LiveSettings saved = defaults;
            readLiveSettings(config, saved);
            const auto given = [&](const char* option) { return options.given.count(option) > 0; };
            if (!given("--method")) engineOptions.interpolate = saved.rife;
            if (!given("--hud") && !given("--no-hud")) engineOptions.hudNet = saved.hud;
            if (!given("--hud-strength")) engineOptions.hudLooseness = saved.hudLooseness;
            if (!given("--soft-landing") && !given("--no-soft-landing")) engineOptions.softLanding = saved.softLanding;
            if (!given("--motion-detail")) {
                engineOptions.flowSize = saved.flow;
                engineOptions.autoFlow = saved.autoFlow;
            }
            if (!given("--rife-bits")) engineOptions.rifeBits = saved.rifeBits;
            if (!given("--display-delay")) {
                engineOptions.lookaheadMs = saved.lookaheadMs;
                engineOptions.autoDelay = saved.autoDelay;
            }
            if (!given("--upscale")) engineOptions.upscale = saved.upscale;
            if (!given("--sharpen")) engineOptions.sharpen = saved.sharpen;
            if (!given("--repeats")) engineOptions.repeats = saved.repeats;
            if (!given("--output-fps")) engineOptions.outputMultiple = saved.outputMultiple;
        }
        // A saved 120 fps choice falls back to 60 on a slower display. A faster one may have VRR (Ui::watchOutputBudget).
        if (engineOptions.outputMultiple > 1 && !options.given.count("--output-fps") &&
            presenter.refreshHz() < 0.99 * 60 * engineOptions.outputMultiple) {
            std::fprintf(stderr, "Framaleon live: %.0f fps output is too much for %.3f Hz: starting at 60 fps\n",
                         60.0 * engineOptions.outputMultiple, presenter.refreshHz());
            engineOptions.outputMultiple = 1;
        }
        if (!configPath.empty()) std::fprintf(stderr, "Framaleon live: settings file %s\n", configPath.c_str());

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
        const float dpiScale = render ? 1.5f : SDL_GetWindowDisplayScale(window);
        Ui ui(window, uiConfig, dpiScale);
        ui.setDefaults(defaults);
        ui.setStats(&stats);
        ui.setGpus(context.gpus(), !options.gpu.empty() || std::getenv("FRAMALEON_VK_DEVICE"),
                   context.halfMaths());
        if (context.savedGpuMissing()) {
            const std::string text = "Graphics card not found: " + uiConfig.gpuName + ". Using " + context.deviceName() + ".";
            std::fprintf(stderr, "Framaleon live: %s\n", text.c_str());
            ui.showMessage(text);
        }
        ui.setOutputFallback(!options.given.count("--output-fps"));
        if (!render) ui.setOfferedHz(offeredRefreshes(window));
        const bool pictureGiven = options.given.count("--process-size") > 0 && options.picture.empty();
        PictureSize screen{options.presenter.renderWidth, options.presenter.renderHeight};
        if (!render) screen = screenSize(window);
        ui.setScreen(screen);
        ui.setPictureGiven(pictureGiven);
        if (!pictureGiven) {
            // What the card can send is not known yet. The size of the last run is most likely right again.
            const auto last = config.find("picture.last");
            const PictureSize source = pictureChoice(last == config.end() ? "" : last->second).size;
            const PictureSize size = usedPictureSize(pictureChoice(uiConfig.picture), source, screen);
            engineOptions.width = size.width;
            engineOptions.height = size.height;
        }
        ui.setUp();
        if (options.openSettings) ui.openSettings();
        ui.test().tab = options.settingsTab;
        std::unique_ptr<DemoScript> demo;
        if (!options.demoScript.empty()) {
            demo = std::make_unique<DemoScript>(options.demoScript);
            ui.test().demo = true;
        }
        std::unique_ptr<LayoutCheck> layout;
        if (!options.layoutCheck.empty()) {
            layout = std::make_unique<LayoutCheck>(options.layoutCheck, options.layoutScales,
                                                   options.presenter.renderWidth, options.presenter.renderHeight);
        }
        probe::enable(demo || layout);
        double demoStart = -1, firstContent = -1;
        std::fprintf(stderr, "Framaleon live: overlay scale %.2f\n",
                     uiConfig.scale > 0 ? uiConfig.scale : dpiScale);
        if (window) ImGui_ImplSDL3_InitForVulkan(window);
        ImGui_ImplVulkan_InitInfo init{};
        init.ApiVersion = VK_API_VERSION_1_2;
        init.Instance = context.instance();
        init.PhysicalDevice = context.physical();
        init.Device = context.device();
        init.QueueFamily = context.presentFamily();
        init.Queue = context.presentQueue();
        init.DescriptorPoolSize = IMGUI_IMPL_VULKAN_MINIMUM_SAMPLED_IMAGE_POOL_SIZE + 8;
        init.MinImageCount = presenter.minImageCount();
        init.ImageCount = std::max(presenter.imageCount(), presenter.minImageCount());
        init.PipelineInfoMain.RenderPass = presenter.renderPass();
        init.CheckVkResultFn = checkVk;
        if (!ImGui_ImplVulkan_Init(&init)) throw std::runtime_error("ImGui_ImplVulkan_Init failed");

        InputConfig inputConfig;
        readInputConfig(config, inputConfig);
        {
            const auto given = [&](const char* option) { return options.given.count(option) > 0; };
            const CaptureSettings& capture = options.engine.capture;
            if (given("--device")) inputConfig.capture.device = capture.device;
            if (given("--capture-mode")) inputConfig.capture.mode = capture.mode;
            if (given("--capture-matrix")) inputConfig.capture.matrix = capture.matrix;
            if (given("--capture-range")) inputConfig.capture.range = capture.range;
            if (given("--sound-input")) inputConfig.sound.input = options.sound.input;
            if (given("--sound-output")) inputConfig.sound.output = options.sound.output;
            if (given("--volume")) inputConfig.sound.volume = options.sound.volume;
            if (given("--mute")) inputConfig.sound.mute = true;
            if (given("--sound-offset")) inputConfig.sound.offsetMs = options.sound.offsetMs;
        }
        engineOptions.capture = inputConfig.capture;
        ui.setInput(inputConfig);

        std::unique_ptr<Engine> engine;
        std::unique_ptr<Sound> sound;
        const double started = hostSeconds();
        ReportFields facts = computerFacts();
        addGpu(facts, context);
        bool running = true, fullscreen = !options.fullscreen.empty();
        RunWatch watch(started);
        std::string lastAction = "started the app";
        const auto report = [&] {
            return makeReport(facts, engine.get(), sound.get(), presenter, ui, window, watch, fullscreen, lastAction);
        };
        const auto keepState = [&] {
            if (engine) runMarker.doing(reportedState(*engine, sound.get(), presenter, ui, fullscreen, lastAction));
        };
        const auto did = [&](const std::string& action) {
            lastAction = action;
            keepState();
        };
        ui.setReports(&reporter, report, !configPath.empty());
        ui.setUpdater(updater.get(), !configPath.empty());
        const auto problemReport = [&](const std::string& problem) {
            Report made = report();
            std::vector<std::string> hidden = secrets;
            if (engine) {
                const CaptureStatus card = engine->captureStatus();
                hidden.insert(hidden.end(), {card.device, card.tried});
            }
            const SoundStatus used = sound ? sound->status() : SoundStatus{};
            for (const std::string& name : {used.input, used.output, used.tried, ui.input().capture.device, ui.input().sound.input,
                                            ui.input().sound.output}) {
                hidden.push_back(name);
            }
            made.problem = cleanMessage(problem, hidden);
            return made;
        };
        // Of the run before, with what the app was doing then.
        const auto crashReport = [&] {
            Report made = problemReport(lastRun.problem);
            made.state = lastRun.state;
            return made;
        };
        // A problem waits a moment before it is sent, to tell whether it went away.
        struct Waiting {
            Report report;
            bool ofSound = false;
            double since = 0;
        };
        std::vector<Waiting> waiting;
        std::set<std::string> seen;
        const auto watchProblem = [&](const std::string& problem, bool ofSound) {
            const std::string text = (ofSound ? "sound: " : "") + problem;
            if (worthReporting(problem) && seen.insert(text).second) {
                waiting.push_back({problemReport(text), ofSound, hostSeconds()});
            }
        };
        const bool answeredBefore = !reporter.choice().open();   // who says no to the first question is not asked again
        // The usual report comes after ten minutes, when the numbers have settled.
        const char* const early = std::getenv("FRAMALEON_REPORT_AFTER");
        const double usualAfter = early ? std::atof(early) : 600;
        const auto sendWaiting = [&](bool all) {
            if (reporter.choice().open()) return;
            std::erase_if(waiting, [&](Waiting& one) {
                const double passed = hostSeconds() - one.since;
                const bool solved = one.ofSound ? sound && sound->status().problem.empty()
                                                : engine->captureStatus().state == CaptureState::Running;
                if (!solved && !all && passed < std::min(60.0, usualAfter)) return false;
                if (solved) one.report.state.emplace_back("solved_after_s", std::round(passed));
                reporter.sendProblem(one.report);
                return true;
            });
        };
        double reportsChecked = started, updateRead = 0;
        std::string updateSeen;   // the version already mentioned
        std::string soundProblem;   // the last one shown
        const auto startEngine = [&] {
            engineOptions.stats = &stats;
            engineOptions.outputWidth = presenter.width();
            engineOptions.outputHeight = presenter.height();
            engineOptions.capture = ui.input().capture;
            engine = std::make_unique<Engine>(context, engineOptions, /*paced=*/true, &deviceLock);
            engine->start();
            // Off screen, sound is only of use to its log. A fake card has none.
            if (!render || !options.soundLog.empty()) {
                if (SDL_InitSubSystem(SDL_INIT_AUDIO)) {
                    sound = std::make_unique<Sound>(*engine, ui.input().sound,
                                                    options.engine.fakeCapture.empty() ? options.engine.input : "",
                                                    options.engine.start, options.soundLog);
                } else {
                    std::fprintf(stderr, "Framaleon live: no sound: %s\n", SDL_GetError());
                }
            }
        };
        const auto stopEngine = [&] {
            sound.reset();
            engine->stop();
            std::lock_guard lock(deviceLock);
            vkDeviceWaitIdle(context.device());
        };
        // Starts again with another picture size when the setting, the source or the screen asks for one.
        const auto followPictureSize = [&] {
            if (!engine || pictureGiven || engine->failed()) return;
            const EngineSnapshot now = engine->snapshot();
            if (!now.largest.known()) return;
            const PictureSize wanted = usedPictureSize(pictureChoice(ui.config().picture), now.largest, screen);
            if (wanted == PictureSize{now.width, now.height}) return;
            std::fprintf(stderr, "Framaleon live: picture size %ux%u\n", wanted.width, wanted.height);
            Engine::useSettings(engine->settings(), engineOptions);
            engineOptions.width = wanted.width;
            engineOptions.height = wanted.height;
            stopEngine();
            engine.reset();
            startEngine();
            for (const PictureChoice& choice : kPictureChoices) {
                if (choice.size == wanted) config["picture.last"] = choice.value;
            }
            if (!configPath.empty()) saveConfig(configPath, config);
        };
        if (!options.pattern) startEngine();
        // A busy CPU should not make the presenter miss a vblank.
        if (!SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH)) {
            std::fprintf(stderr, "Framaleon live: presenter thread priority unchanged (%s)\n", SDL_GetError());
        }
        const auto setFullscreen = [&](bool on) {
            fullscreen = on;
            did(on ? "went full screen" : "left full screen");
            SDL_SetWindowFullscreenMode(window, nullptr);
            SDL_SetWindowFullscreen(window, fullscreen);
        };
        ReportFields lastSettings;
        if (engine) lastSettings = reportedSettings(engine->settings(), ui);
        keepState();
        const auto saveSettings = [&] {
            if (configPath.empty()) return;
            writeUiConfig(ui.config(), config);
            writeInputConfig(ui.input(), config);
            if (engine) writeLiveSettings(engine->settings(), config);
            reporter.write(config);
            updater->write(config);
            if (!saveConfig(configPath, config)) {
                std::fprintf(stderr, "Framaleon live: cannot write %s\n", configPath.c_str());
            }
        };
        const auto apply = [&](const UiActions& actions) {
            if (actions.quit) running = false;
            if (actions.installUpdate && updater->install(true)) {
                saveSettings();
                running = false;
            }
            if (actions.toggleFullscreen) setFullscreen(!fullscreen);
            if (engine && (actions.configChanged || actions.inputChanged)) {
                const ReportFields settings = reportedSettings(engine->settings(), ui);
                for (size_t i = 0; i < settings.size() && i < lastSettings.size(); ++i) {
                    if (settings[i] != lastSettings[i]) did("changed " + settings[i].first);
                }
                lastSettings = settings;
                if (actions.inputChanged) did("changed the input");
            }
            if (actions.inputChanged) {
                if (engine) engine->setCapture(ui.input().capture);
                if (sound) sound->configure(ui.input().sound);
            }
            if (actions.configChanged) saveSettings();
        };
        int64_t presents = 0, toggles = 0, cycles = 0;
        // Detect VRR again after any change of refresh rate, output rate or fullscreen.
        const double patternFps = 60.0 * options.engine.outputMultiple;
        double patternStart = -1, pacingSince = hostSeconds(), lastDesired = -1;
        VrrState vrr = VrrState::Unknown;
        struct PacingKey {
            double refresh = 0, output = 0;
            bool fullscreen = false;
            SyncMode mode = SyncMode::Auto;
            bool operator==(const PacingKey&) const = default;
        } pacingKey;
        while (running) {
            SDL_Event event;
            UiActions actions;
            while (SDL_PollEvent(&event)) {
                if (window) {
                    ImGui_ImplSDL3_ProcessEvent(&event);
                } else if (event.type == SDL_EVENT_MOUSE_MOTION) {
                    io.AddMousePosEvent(event.motion.x, event.motion.y);   // off screen: the demo's pointer
                } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                    io.AddMouseButtonEvent(event.button.button == SDL_BUTTON_LEFT ? 0 : 1, event.button.down);
                }
                ui.handleEvent(event, engine.get(), actions);
                switch (event.type) {
                case SDL_EVENT_QUIT:
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED: running = false; break;
                case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                case SDL_EVENT_WINDOW_RESIZED:
                case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
                case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: presenter.invalidate(); break;
                case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
                case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
                    presenter.setRefresh(displayRefresh(window));
                    ui.setOfferedHz(offeredRefreshes(window));
                    screen = screenSize(window);
                    ui.setScreen(screen);
                    presenter.invalidate();
                    did("moved to another screen");
                    break;
                case SDL_EVENT_AUDIO_DEVICE_ADDED:
                    if (sound) sound->deviceAdded();
                    break;
                case SDL_EVENT_AUDIO_DEVICE_REMOVED:
                    if (sound) sound->deviceRemoved(event.adevice.which);
                    break;
                default: break;
                }
            }
            apply(actions);
            if (options.seconds > 0 && hostSeconds() - started >= options.seconds) running = false;
            if (options.toggleEvery > 0 && hostSeconds() - started >= options.toggleEvery * double(toggles + 1)) {
                ++toggles;
                setFullscreen(!fullscreen);
            }
            if (engine && options.cycleEvery > 0 && hostSeconds() - started >= options.cycleEvery * double(cycles + 1)) {
                ++cycles;
                if (cycles % 2) cycleMotionDetail(*engine);
                else toggleHud(*engine);
            }
            if (engine && engine->finished()) running = false;
            if (const double now = hostSeconds(); now - updateRead >= 0.1 && !layout) {   // the layout check shows examples
                updateRead = now;
                ui.setUpdate(updater->status());
            }
            if (const double now = hostSeconds(); engine && now - reportsChecked >= 1) {
                reportsChecked = now;
                const UpdateStatus update = updater->status();
                if (const std::string version = updater->justInstalled(); !version.empty()) {
                    ui.showMessage("Framaleon is now " + version + ".");
                    saveSettings();   // forgets the installation
                }
                if (update.step != UpdateStatus::Step::None && update.version != updateSeen) {
                    updateSeen = update.version;
                    std::fprintf(stderr, "Framaleon %s is available: %s\n", update.version.c_str(), update.link.c_str());
                    if (!update.skipped) ui.showMessage("Framaleon " + update.version + " is available. F2 shows more.");
                }
                if (!lastRun.problem.empty() && !reporter.choice().open()) {
                    if (answeredBefore && reporter.mayAsk()) {
                        ui.askAboutCrash(crashReport());
                        reporter.asked();
                    } else {
                        reporter.sendProblem(crashReport());
                    }
                    lastRun = {};
                }
                const EngineSnapshot state = engine->snapshot();
                watch.add({now, state.capturing ? &state.capture : nullptr, state.fpsIn, state.fpsOut, state.latencyMs,
                           state.gpuP50, presenter.stats().missed});
                keepState();
                watchProblem(state.capture.problem, false);
                if (sound) watchProblem(sound->status().problem, true);
                sendWaiting(false);
                // The numbers settle within ten minutes. The last seconds had a picture, too.
                if (watch.pictureSec() >= usualAfter && watch.steadySec() >= std::min(5.0, usualAfter) && reporter.usualDue()) {
                    reporter.sendUsual(report());
                }
                if (reporter.takeChanged()) saveSettings();
                followPictureSize();
            }
            if (!running) break;
            if (window && (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)) {
                SDL_Delay(10);
                continue;
            }

            const double outputFps = engine ? engine->outputFps() : patternFps;
            const PacingKey key{presenter.refreshHz(), outputFps, fullscreen, ui.config().sync};
            if (!(key == pacingKey)) {
                const bool sameScreen = PacingKey{key.refresh, pacingKey.output, key.fullscreen, key.mode} == pacingKey;
                if (!sameScreen) vrr = VrrState::Unknown;   // another output rate does not change what the screen can do
                pacingKey = key;
                pacingSince = hostSeconds();
            }
            const RefreshFit fit = fitRefresh(presenter.refreshHz(), outputFps);
            presenter.setSync(chooseSync(ui.config().sync, fit, vrr), outputFps);
            const double lead = presenter.handOverLead();
            if (engine) {
                engine->setRefreshesPerFrame(presenter.sync() == Sync::Refresh && fit.even ? fit.whole : 0);
                engine->setHandOver(lead * 1e3, fullscreen && presenter.earlyWorks());
            }
            if (presenter.sync() == Sync::Frame && vrr == VrrState::Unknown && hostSeconds() - pacingSince > 1.0) {
                std::vector<double> intervals;
                for (const PresentSample& sample : presenter.history(10)) {
                    if (sample.time > pacingSince + 1.0) intervals.push_back(sample.intervalMs);
                }
                vrr = detectVrr(intervals, outputFps, presenter.refreshHz());
                if (vrr != VrrState::Unknown) {
                    std::fprintf(stderr, "Framaleon live: VRR %s (%zu frames at %.2f fps on %.3f Hz)\n",
                                 vrr == VrrState::Active ? "active" : "not active", intervals.size(), outputFps,
                                 presenter.refreshHz());
                }
            }
            double desired = -1;
            if (presenter.sync() == Sync::Frame) {
                // VRR: the display refreshes when the frame comes.
                const double after = std::max(lastDesired, hostSeconds() - 0.5 / outputFps);
                if (engine) {
                    desired = engine->nextDue(after);
                } else {
                    if (patternStart < 0) patternStart = hostSeconds();
                    desired = patternStart + (std::floor((after - patternStart) * patternFps + 1e-3) + 1) / patternFps;
                }
            }
            const double target = presenter.beginFrame(desired);
            if (desired > 0) lastDesired = target;
            if (sound) {
                const SoundStatus heard = sound->status();
                if (engine->capturing() && !heard.problem.empty() && heard.problem != soundProblem) {
                    ui.showMessage("No sound. The settings say why: F2, Input.");
                }
                soundProblem = heard.problem;
                ui.setSound(heard);
            }
            const double finishMs = engine ? engine->finishMs() : options.latchMs + lead * 1e3;
            ui.setPacing(PacingInfo{presenter.sync(), vrr, outputFps, finishMs});
            PresentContent content;
            if (!engine) content.kind = "pattern";
            if (demo && demoStart >= 0) {
                demo->update(hostSeconds() - demoStart, window, ui, window ? io.DisplaySize.x : float(presenter.width()),
                             window ? io.DisplaySize.y : float(presenter.height()));
            }
            // Give the statistics a second to fill in.
            const bool checked = layout && layout->beforeFrame(ui, firstContent >= 0 && hostSeconds() - firstContent > 1.0);
            if (demo || layout) probe::beginFrame(checked);
            ui.beforeFrame();
            ImGui_ImplVulkan_NewFrame();
            if (window) {
                ImGui_ImplSDL3_NewFrame();
            } else {
                io.DisplaySize = ImVec2(float(presenter.width()), float(presenter.height()));
                io.DisplayFramebufferScale = ImVec2(1, 1);
                io.DeltaTime = float(presenter.period());
            }
            if (demo) demo->beforeNewFrame();
            ImGui::NewFrame();
            if (options.pattern) {
                int64_t frame = 0;
                if (presenter.sync() == Sync::Frame && patternStart >= 0) {
                    frame = std::llround((target - patternStart) * patternFps);
                } else if (fit.even) {
                    frame = presenter.targetVblank() / fit.whole;
                } else {
                    frame = int64_t(std::floor(double(presenter.targetVblank()) * patternFps / presenter.refreshHz() + 1e-6));
                }
                content.tick = frame;
                drawPattern(frame, patternFps, presenter.targetVblank(), presents);
            }
            apply(ui.draw(context, presenter, engine.get(), fullscreen));
            ImGui::Render();
            if (demo || layout) probe::endFrame();
            if (layout) layout->afterFrame(presenter, ui, checked);
            if (engine) {
                // If the frame due at this vblank is still rendering, wait for it until shortly before the vblank.
                const double waited = hostSeconds();
                if (engine->waitDue(target, target - engine->pickMs() / 1e3)) {
                    presenter.addLatch((hostSeconds() - waited) * 1e3);
                }
                content = engine->pick(target);
                engine->setWindowSize(presenter.width(), presenter.height());
            }
            presenter.endFrame(content);
            if (engine && context.presentSharesQueue()) {
                engine->setLastDraw(presenter.drawnAt(), presenter.drawnFor(),
                                    presenter.sync() == Sync::Refresh ? presenter.period() : 0);
            }
            if (content.image && firstContent < 0) firstContent = hostSeconds();
            if (demo && demoStart < 0 && firstContent >= 0) demoStart = hostSeconds();
            if (demo && demoStart >= 0 && demo->over(hostSeconds() - demoStart)) running = false;
            if (layout && layout->finished()) running = false;
            ++presents;
        }
        if (engine) {
            did("closed the app");
            sendWaiting(true);
        }
        if (reporter.takeChanged()) saveSettings();
        sound.reset();
        if (engine) {
            // The next start begins with the delay that Auto found.
            const EngineSnapshot last = engine->snapshot();
            if (engine->settings().autoDelay && last.delaySettled && !configPath.empty()) {
                config["latency.auto"] = "1";
                config["latency.lookahead_ms"] = std::to_string(std::lround(last.lookaheadMs));
                saveConfig(configPath, config);
            }
            engine->printSummary();
            engine->stop();
            failure = engine->failure();
            if (!failure.empty() && !pictureGiven && engineOptions.height > 1080 && !configPath.empty()) {
                config["picture.size"] = config["picture.last"] = "1080";   // the larger size may be the reason
                saveConfig(configPath, config);
            }
            if (layout && layout->violations() > 0) {
                std::fprintf(stderr, "Framaleon live: layout check: %lld violations\n", (long long)layout->violations());
                status = 2;
            }
        }
        {
            std::lock_guard lock(deviceLock);
            vkDeviceWaitIdle(context.device());
        }
        ImGui_ImplVulkan_Shutdown();
        if (window) ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        const PresentStats shown = presenter.stats();
        std::fprintf(stderr, "Framaleon live: %lld presents, %lld missed vblanks, interval p50 %.3f ms p99 %.3f ms\n",
                     (long long)shown.presents, (long long)shown.missed, shown.intervalP50, shown.intervalP99);
        engine.reset();
    }
    if (window) {
        SDL_ShowCursor();   // the overlay may have hidden it
        // Leave fullscreen while the window still exists. Otherwise SDL 3.2's X11 backend may query a window that the
        // window manager has already destroyed, and the X error ends the process.
        if (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) {
            SDL_SetWindowFullscreen(window, false);
            SDL_SyncWindow(window);
        }
        SDL_PumpEvents();
        SDL_DestroyWindow(window);
    }
    SDL_Quit();
    if (failure.empty()) runMarker.closed();
    if (updater->atClose() && updater->install(false)) {
        updater->write(config);
        saveConfig(configPath, config);
    }
    reporter.finish(3);
    if (!failure.empty()) throw std::runtime_error(failure);
    return status;
}

int listDevices() {
    const auto cards = listCaptureDevices();
    for (const auto& [name, access] : {std::pair{"Camera", cameraAccess()}, {"Microphone", microphoneAccess()}}) {
        if (access != Access::Unknown) std::printf("%s: %s\n", name, accessName(access));
    }
    std::printf("Capture cards:%s\n", cards.empty() ? " none found" : "");
    for (const CaptureDevice& card : cards) {
        std::printf("  %s (%s)\n", card.name.c_str(), card.id.c_str());
        ModeWish automatic;
        const CaptureMode* chosen = chooseMode(card.modes, automatic, 1920, 1080);
        for (const CaptureMode& mode : card.modes) {
            std::printf("    %s%s\n", mode.name().c_str(), &mode == chosen ? "   (automatic)" : "");
        }
    }
    if (!SDL_Init(SDL_INIT_AUDIO)) {
        std::printf("Sound: %s\n", SDL_GetError());
        return 0;
    }
    const auto inputs = Sound::inputs(), outputs = Sound::outputs();
    std::printf("Sound inputs:%s\n", inputs.empty() ? " none found" : "");
    for (const std::string& name : inputs) {
        std::string owner;
        for (const CaptureDevice& card : cards) {
            if (matchSoundDevice(inputs, card.soundName, card.name) == name) owner = "   (" + card.name + ")";
        }
        std::printf("  %s%s\n", name.c_str(), owner.c_str());
    }
    std::printf("Sound outputs:%s\n", outputs.empty() ? " none found" : "");
    for (const std::string& name : outputs) std::printf("  %s\n", name.c_str());
    if (SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        std::printf("Screens:\n");
        int number = 0;
        for (const Screen& screen : screens()) {
            const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(screen.id);
            std::printf("  %d: %s, %dx%d, %.0f Hz\n", ++number, screen.name.c_str(), mode ? mode->w : 0, mode ? mode->h : 0,
                        mode ? double(mode->refresh_rate) : 0.0);
        }
    }
    SDL_Quit();
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    writeMessagesAtOnce();
    useOwnVulkanDriver();
    bool played = false;   // in a window, by a person
    try {
        const AppOptions options = parseOptions(argc, argv);
        if (options.demoCheck) {
            const DemoScript script(options.demoScript);
            script.print(stdout);
            const auto problems = script.problems();
            for (const auto& problem : problems) std::fprintf(stderr, "Framaleon live: demo script: %s\n", problem.c_str());
            return problems.empty() ? 0 : 1;
        }
        if (options.listDevices) return listDevices();
        if (options.headless) return runHeadless(options);
#ifdef _WIN32
        // Started with a double click, Windows opens a console just for this program.
        DWORD process;
        if (GetConsoleProcessList(&process, 1) == 1) FreeConsole();
#endif
        played = options.presenter.renderTo.empty() && options.seconds <= 0;
#ifdef _WIN32
        if (!LoadLibraryW(L"vulkan-1.dll")) throw std::runtime_error(kNoGraphicsCard);
#endif
        return runWindowed(options);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Framaleon live: %s\n", error.what());
        runMarker.failed(error.what());
        if (played) {
            SDL_Quit();   // a fullscreen window would cover the message
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Framaleon has to close", error.what(), nullptr);
        }
        return 1;
    }
}
