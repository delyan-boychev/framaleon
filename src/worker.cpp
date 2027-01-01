// SPDX-License-Identifier: GPL-3.0-or-later
// framaleon-worker: reads raw frames on stdin, finds the real frames, generates the ones in between and writes the
// result to stdout or a direct encoder. framaleon.py builds its command line.
#include "auto_flow.h"
#include "elapsed.h"
#include "frame_change.h"
#include "frame_io.h"
#include "frame_pipeline.h"
#include "interval_plan.h"
#include "platform.h"
#include "replay.h"
#include "resources.h"
#include "rife/model.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using namespace framaleon;

struct CadenceOptions {
    int maxGap = 4;                          // longest interval, in output ticks, that is interpolated
    float cutMean = 35;                      // mean |dRGB| at or above which a new frame is a scene cut
    int fixedGap = 0;                        // > 0: every fixedGap-th frame is real, no repeat or cut detection
};

struct Options {
    CadenceOptions cadence;
    PipelineOptions pipeline;
    bool prefetch = false;
    const char* tickLog = nullptr;           // FRAMALEON_TICK_LOG: the detector's statistics for every input tick
};

void process(const Options& options, std::ostream& report) {
    const PipelineOptions& pipeline = options.pipeline;
    const size_t bytes = pipeline.inputBytes();
    Frame left(bytes), right(bytes);
    std::unique_ptr<FrameReader> reader;
    if (options.prefetch) reader = std::make_unique<FrameReader>(bytes);
    const CadenceOptions& cadence = options.cadence;
    FrameChangeDetector detector(pipeline.width, pipeline.height, pipeline.inputNv12, cadence.cutMean);
    // cadenceTailMs is the part of the detector's time after the frame's last byte, which delays the tick.
    double inputMs = 0, cadenceMs = 0, cadenceTailMs = 0;
    const auto readInput = [&](Frame& frame, const Frame* anchor) {
        const auto started = Clock::now();
        bool available;
        if (reader || !anchor) {
            available = reader ? reader->read(frame) : readFrame(frame);
        } else {
            // Measure the frame while the rest of it is still being decoded.
            double detectorMs = 0;
            detector.begin(anchor->data(), frame.data());
            available = readFrame(frame, [&](size_t count) {
                const auto detectorStarted = Clock::now();
                detector.arrived(count);
                detectorMs += elapsedMs(detectorStarted);
            });
            cadenceMs += detectorMs;
            inputMs -= detectorMs;
        }
        inputMs += elapsedMs(started);
        return available;
    };
    if (!readInput(left, nullptr)) throw std::runtime_error("Decoder returned no frames");
    std::unique_ptr<FramePipeline> gpu;
    if (pipeline.needsGpu()) gpu = std::make_unique<FramePipeline>(pipeline);
    std::ofstream tickLog;
    if (options.tickLog) {
        tickLog.open(options.tickLog);
        if (!tickLog) throw std::runtime_error("Could not open FRAMALEON_TICK_LOG");
        tickLog << "tick,local_max,global_mean,noise_local,noise_global,new\n";
    }
    report << "anchor_tick,next_tick,gap_ticks,local_max,global_mean,noise_local,noise_global,action,generated,held,"
              "gpu_ms,worker_ms";
    if (pipeline.profile) {
        report << ",input_pipe_ms,cadence_ms,cpu_staging_ms,submit_wait_ms,output_pipe_ms"
                  ",gpu_upload_ms,gpu_input_color_ms,gpu_interpolate_ms,gpu_upscale_ms,gpu_sharpen_ms,gpu_nv12_ms"
                  ",gpu_readback_ms,gpu_encoder_copy_ms,gpu_hud_ms,encoder_wait_ms,hud_applied,cadence_tail_ms";
    }
    report << '\n';

    int64_t anchor = 0, tick = 0;
    const auto outputInterval = [&](int64_t next, const FrameChangeDetector::Decision& change,
                                    std::string_view action, int generated) {
        const int64_t gap = next - anchor;
        const auto started = Clock::now();
        const auto timing = gpu ? gpu->render(left, right, anchor, generated, gap) : FramePipeline::Result{};
        if (gpu && !cadence.fixedGap && next <= tick && change.cut) gpu->cut();
        const double workerMs = elapsedMs(started);
        const auto outputStarted = Clock::now();
        if (!pipeline.directNumerator) {
            const bool processed = gpu && pipeline.processesAnchors();
            const uint8_t* original = processed ? gpu->pixels(0) : left.data();
            for (int64_t offset = 0; offset < gap; ++offset) {
                const bool synthetic = offset > 0 && offset <= generated;
                writeFrame(synthetic ? gpu->pixels(int(offset)) : original,
                           processed || synthetic ? pipeline.outputBytes() : bytes);
            }
        }
        const double outputMs = elapsedMs(outputStarted);
        report << anchor << ',' << next << ',' << gap << ',' << change.local << ',' << change.global << ','
               << change.noiseLocal << ',' << change.noiseGlobal << ',' << action << ',' << generated << ','
               << gap - generated - 1 << ',';
        if (timing.gpuMs >= 0) report << timing.gpuMs;
        report << ',' << workerMs;
        if (pipeline.profile) {
            report << ',' << inputMs << ',' << cadenceMs << ',' << timing.stagingMs << ',' << timing.submitWaitMs << ','
                   << outputMs;
            for (double ms : timing.stageMs) {
                report << ',';
                if (timing.gpuMs >= 0) report << ms;
            }
            report << ',' << timing.encoderWaitMs << ',' << timing.hudApplied << ',' << cadenceTailMs;
        }
        report << '\n';
        inputMs = cadenceMs = cadenceTailMs = 0;
    };

    while (readInput(right, &left)) {
        ++tick;
        const auto started = Clock::now();
        const auto change = detector.next(left.data(), right.data());
        const int64_t gap = tick - anchor;
        // With a fixed cadence, the tick decides which frames are real.
        const bool real = cadence.fixedGap ? tick % cadence.fixedGap == 0 : change.changed;
        const double tailMs = elapsedMs(started);
        cadenceMs += tailMs;
        cadenceTailMs += tailMs;
        if (tickLog.is_open()) {
            tickLog << tick << ',' << change.local << ',' << change.global << ',' << change.noiseLocal << ','
                    << change.noiseGlobal << ',' << int(real) << '\n';
        }
        if (!real) continue;
        const IntervalPlan plan = planInterval(gap, change.cut, cadence.fixedGap != 0, cadence.maxGap,
                                               pipeline.interpolate);
        outputInterval(tick, change, plan.action, plan.generated);
        anchor = tick;
        left.swap(right);
    }
    outputInterval(tick + 1, {}, "end", 0);
    if (gpu) gpu->finishEncoding();
    if (std::fflush(stdout) != 0 || !report.flush() || (tickLog.is_open() && !tickLog.flush())) {
        throw std::runtime_error("Could not finish output");
    }
}

void processReplay(const Options& options, const ReplayConfig& config, double injectedDelay, std::ostream& report) {
    const PipelineOptions& pipeline = options.pipeline;
    auto first = std::make_shared<Frame>(pipeline.inputBytes());
    if (!readFrame(*first)) throw std::runtime_error("Decoder returned no frames");
    GenerateFrames generate;
    std::unique_ptr<FramePipeline> gpu;
    if (pipeline.interpolate) {
        const auto started = Clock::now();
        gpu = std::make_unique<FramePipeline>(pipeline);
        // Warm up the pipelines before the clocks start. Negative ticks keep these frames apart from the real ones.
        gpu->render(*first, *first, -5, 1);
        if (pipeline.hudNet) gpu->render(*first, *first, -3, 1);
        std::fprintf(stderr, "Replay GPU startup and warm-up: %.2f ms\n", elapsedMs(started));
        generate = [&, previousScene = uint64_t(-1)](const Frame& left, const Frame& right, int64_t tick,
                                                    int count, uint64_t scene) mutable {
            if (previousScene != scene) gpu->cut();
            previousScene = scene;
            std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(injectedDelay));
            gpu->render(left, right, tick, count, count + 1);
            std::vector<FramePtr> frames;
            frames.reserve(size_t(count));
            for (int i = 1; i <= count; ++i) {
                const auto* pixels = gpu->pixels(i);
                frames.push_back(std::make_shared<const Frame>(pixels, pixels + pipeline.outputBytes()));
            }
            return frames;
        };
    }
    FrameChangeDetector detector(pipeline.width, pipeline.height, pipeline.inputNv12, options.cadence.cutMean);
    const auto read = [](Frame& frame) { return readFrame(frame); };
    replay(config, std::move(first), read, [&](const Frame& left, const Frame& right, int64_t) {
        const auto change = detector.next(left.data(), right.data());
        if (!change.changed) return FrameChange::Duplicate;
        return change.cut ? FrameChange::Cut : FrameChange::Motion;
    }, generate, report);
}

bool interpolates(std::string_view method) {
    if (method == "rife") return true;
    if (method == "repeat") return false;
    throw std::runtime_error("Unknown method " + std::string(method) + " (rife or repeat)");
}

bool validSize(uint32_t width, uint32_t height) { return width > 0 && width <= 8192 && height > 0 && height <= 8192; }

// NUMERATOR/DENOMINATOR or a number, from 1 to 240.
double frameRate(const char* text) {
    unsigned numerator = 0, denominator = 1;
    char extra;
    const int fields = std::sscanf(text, "%u/%u%c", &numerator, &denominator, &extra);
    const double fps = denominator ? double(numerator) / denominator : 0;
    if ((fields != 1 && fields != 2) || !(fps >= 1 && fps <= 240)) {
        throw std::runtime_error(std::string("Invalid frame rate ") + text);
    }
    return fps;
}

// framaleon-worker nvenc-caps: whether the device can share memory with CUDA, and the codecs NVENC offers.
void nvencCapsCommand() {
    VkContext context;
    std::string error;
    if (!context.init(error)) throw std::runtime_error(error);
    std::printf("Direct NVENC on %s:\n", context.deviceName().c_str());
    const std::vector<NvencCodec> codecs = DirectEncoder::probe(context.physical());
    const auto first = std::ranges::find_if(codecs, &NvencCodec::supported);
    std::string problem = context.externalMemory() && first != codecs.end() ? "" : "not offered";
    if (problem.empty()) {
        // Sets everything up once, so that a run does not stop at it.
        EncoderConfig config;
        config.codec = first->codec;
        try {
            DirectEncoder(context.device(), context.physical(), 640, 360, 60, 1, config).finish();
        } catch (const std::exception& failed) {
            problem = failed.what();
        }
    }
    std::printf("  interop: %s\n", problem.empty() ? "yes" : ("no, " + problem).c_str());
    for (const NvencCodec& codec : codecs) {
        EncoderConfig config;
        config.codec = codec.codec;
        if (!codec.supported) {
            std::printf("  %s: no\n", config.codecName());
            continue;
        }
        std::printf("  %s: yes, up to %dx%d, rate control constqp%s%s\n", config.codecName(), codec.maxWidth,
                    codec.maxHeight, codec.vbr ? " vbr" : "", codec.cbr ? " cbr" : "");
    }
}

// framaleon-worker auto-flow WIDTH HEIGHT FPS [hud-net]
//                             [upscale=OUT_WIDTHxOUT_HEIGHT:{lanczos|nis}:STRENGTH] [sharpen=STRENGTH]
void autoFlowCommand(int argc, char** argv) {
    const char* usage = "usage: framaleon-worker auto-flow WIDTH HEIGHT FPS [hud-net] "
                        "[upscale=OUT_WIDTHxOUT_HEIGHT:{lanczos|nis}:STRENGTH] [sharpen=STRENGTH]";
    if (argc < 5) throw std::runtime_error(usage);
    const uint32_t width = uint32_t(std::stoul(argv[2])), height = uint32_t(std::stoul(argv[3]));
    if (!validSize(width, height)) throw std::runtime_error("Invalid frame size");
    bool hudNet = false, upscale = false;
    uint32_t outWidth = width, outHeight = height;
    UpscaleFilter filter = UpscaleFilter::Lanczos;
    float strength = 0, sharpen = 0;
    for (int i = 5; i < argc; ++i) {
        const std::string_view arg = argv[i];
        char name[16] = {}, extra = 0;
        if (arg == "hud-net") {
            hudNet = true;
        } else if (arg.starts_with("upscale=") &&
                   std::sscanf(argv[i], "upscale=%ux%u:%15[a-z]:%f%c", &outWidth, &outHeight, name, &strength,
                               &extra) == 4 && (std::string_view(name) == "nis" || std::string_view(name) == "lanczos") &&
                   validSize(outWidth, outHeight)) {
            upscale = outWidth != width || outHeight != height;
            filter = std::string_view(name) == "nis" ? UpscaleFilter::Nis : UpscaleFilter::Lanczos;
        } else if (arg.starts_with("sharpen=") && std::sscanf(argv[i], "sharpen=%f%c", &sharpen, &extra) == 1 &&
                   sharpen >= 0 && sharpen <= 1) {
        } else {
            throw std::runtime_error(usage);
        }
    }
    VkContext context;
    std::string error;
    if (!context.init(error)) throw std::runtime_error(error);
    const bool half = rife::halfStorage("auto", context.halfMaths());
    const auto weights = std::make_shared<const rife::Weights>(context, rife::loadModel(rifeModelFolder(), half));
    std::unique_ptr<Upscaler> upscaler;
    std::unique_ptr<Sharpener> sharpener;
    if (upscale) {
        upscaler = std::make_unique<Upscaler>(context, shaderFolder(), filter, strength, width, height, outWidth,
                                              outHeight);
    }
    if (sharpen > 0) sharpener = std::make_unique<Sharpener>(context, shaderFolder(), sharpen, outWidth, outHeight);
    OutputWork outputWork;
    if (upscaler || sharpener) {
        outputWork = [&](const ImageRes& frame) {
            const ImageRes* source = &frame;
            if (upscaler) source = &upscaler->record(*source);
            if (sharpener) sharpener->record(*source);
        };
    }
    const AutoFlow choice = chooseAutoFlow(context, weights, width, height, frameRate(argv[4]), hudNet, outputWork);
    const auto& chosen = choice.candidates[choice.chosen];
    std::string extras = hudNet ? ", with the bundled HUD at 540 rows" : "";
    if (upscaler) extras += ", upscaled to " + std::to_string(outWidth) + "x" + std::to_string(outHeight);
    if (sharpener) extras += ", sharpened";
    std::printf("Device: %s\nFrames: %ux%u at %s fps%s\n%s\nChosen: %s %ux%u\n", context.deviceName().c_str(), width,
                height, argv[4], extras.c_str(), choice.describe().c_str(), chosen.preset.c_str(), chosen.size.width,
                chosen.size.height);
}

// framaleon-worker replay WIDTH HEIGHT FPS_NUM FPS_DEN LOOKAHEAD_MS MAX_GAP CUT_MEAN METHOD REPORT INJECTED_DELAY_MS
//                          [nv12]
void replayCommand(int argc, char** argv) {
    if (argc != 12 && argc != 13) throw std::runtime_error("Run replay through framaleon.py replay");
    Options options;
    PipelineOptions& pipeline = options.pipeline;
    pipeline.width = pipeline.outWidth = uint32_t(std::stoul(argv[2]));
    pipeline.height = pipeline.outHeight = uint32_t(std::stoul(argv[3]));
    const ReplayConfig config{std::stoll(argv[4]), std::stoll(argv[5]), std::stod(argv[6]), std::stoi(argv[7])};
    options.cadence = {config.maxGap, std::stof(argv[8])};
    pipeline.interpolate = interpolates(argv[9]);
    if (const char* hud = std::getenv("FRAMALEON_HUD")) pipeline.hudNet = std::string_view(hud) == "1";
    if (const char* sharpen = std::getenv("FRAMALEON_REPLAY_SHARPEN")) pipeline.sharpen = std::stof(sharpen);
    const double injectedDelay = std::stod(argv[11]);
    pipeline.inputNv12 = pipeline.outputNv12 = argc == 13 && std::string_view(argv[12]) == "nv12";
    if (const char* flow = std::getenv("FRAMALEON_FLOW_SIZE")) pipeline.flowSize = flow;
    pipeline.outputFps = double(config.fpsNumerator) / double(config.fpsDenominator);
    if (!validSize(pipeline.width, pipeline.height) || (pipeline.inputNv12 && (pipeline.width % 2 || pipeline.height % 2)) ||
        !((config.fpsNumerator == 60 && config.fpsDenominator == 1) ||
          (config.fpsNumerator == 60000 && config.fpsDenominator == 1001)) ||
        !std::isfinite(config.lookaheadMs) || config.lookaheadMs < 1 || config.lookaheadMs > 250 ||
        !(pipeline.sharpen >= 0 && pipeline.sharpen <= 1) ||
        !std::isfinite(injectedDelay) || injectedDelay < 0 || injectedDelay > 1000 || config.maxGap < 2 ||
        config.maxGap > 4 || !(options.cadence.cutMean >= 0)) {
        throw std::runtime_error("Invalid replay options");
    }
    std::ofstream report(argv[10]);
    if (!report) throw std::runtime_error("Could not open replay report");
    processReplay(options, config, injectedDelay, report);
}

// framaleon-worker WIDTH HEIGHT SHARPEN MAX_GAP CUT_MEAN METHOD REPORT
//                  [nv12 | nv12-in-out |
//                   {rgba | nv12 | nv12-in-out} OUT_WIDTH OUT_HEIGHT NIS_STRENGTH {lanczos | nis}]
// docs/development.md lists the environment variables.
void runCommand(int argc, char** argv) {
    if (argc != 8 && argc != 9 && argc != 13) throw std::runtime_error("Run the worker through framaleon.py run");
    Options options;
    PipelineOptions& pipeline = options.pipeline;
    pipeline.width = pipeline.outWidth = uint32_t(std::stoul(argv[1]));
    pipeline.height = pipeline.outHeight = uint32_t(std::stoul(argv[2]));
    pipeline.sharpen = std::stof(argv[3]);
    options.cadence = {std::stoi(argv[4]), std::stof(argv[5])};
    pipeline.interpolate = interpolates(argv[6]);
    const char* reportPath = argv[7];
    if (argc == 9) {
        const std::string_view format = argv[8];
        if (format != "nv12" && format != "nv12-in-out") throw std::runtime_error("Unknown frame format");
        pipeline.outputNv12 = true;
        pipeline.inputNv12 = format == "nv12-in-out";
    } else if (argc == 13) {
        const std::string_view format = argv[8];
        if (format != "rgba" && format != "nv12" && format != "nv12-in-out") throw std::runtime_error("Unknown frame format");
        pipeline.outputNv12 = format != "rgba";
        pipeline.inputNv12 = format == "nv12-in-out";
        pipeline.outWidth = uint32_t(std::stoul(argv[9]));
        pipeline.outHeight = uint32_t(std::stoul(argv[10]));
        pipeline.nisStrength = std::stof(argv[11]);
        pipeline.upscale = std::string_view(argv[12]) == "nis" ? UpscaleFilter::Nis : UpscaleFilter::Lanczos;
    }
    pipeline.profile = std::getenv("FRAMALEON_PROFILE") != nullptr;
    options.prefetch = std::getenv("FRAMALEON_PREFETCH") != nullptr;
    options.tickLog = std::getenv("FRAMALEON_TICK_LOG");
    if (const char* hud = std::getenv("FRAMALEON_HUD")) pipeline.hudNet = std::string_view(hud) == "1";
    if (const char* flow = std::getenv("FRAMALEON_FLOW_SIZE")) pipeline.flowSize = flow;
    if (const char* fps = std::getenv("FRAMALEON_OUTPUT_FPS")) pipeline.outputFps = frameRate(fps);
    if (const char* rate = std::getenv("FRAMALEON_DIRECT_NVENC")) {
        unsigned numerator = 0, denominator = 0;
        char extra;
        if (std::sscanf(rate, "%u/%u%c", &numerator, &denominator, &extra) != 2 ||
            !((numerator == 60 && denominator == 1) || (numerator == 60000 && denominator == 1001)) ||
            !pipeline.inputNv12 || !pipeline.outputNv12) {
            throw std::runtime_error("Invalid direct NVENC configuration");
        }
        pipeline.directNumerator = numerator;
        pipeline.directDenominator = denominator;
        pipeline.encoder = EncoderConfig::parse(std::getenv("FRAMALEON_NVENC_CODEC"), std::getenv("FRAMALEON_NVENC_RATE"));
    }
    if (const char* fixed = std::getenv("FRAMALEON_FIXED_CADENCE")) {
        options.cadence.fixedGap = std::stoi(fixed);
        if (options.cadence.fixedGap < 2 || options.cadence.fixedGap > options.cadence.maxGap) {
            throw std::runtime_error("FRAMALEON_FIXED_CADENCE must be 2..MAX_GAP");
        }
    }
    const uint32_t w = pipeline.width, h = pipeline.height, ow = pipeline.outWidth, oh = pipeline.outHeight;
    const CadenceOptions& cadence = options.cadence;
    if (!validSize(w, h) || !validSize(ow, oh) || ow < w || ow > 2 * w || oh < h || oh > 2 * h ||
        (pipeline.inputNv12 && (w % 2 || h % 2)) || (pipeline.outputNv12 && (ow % 2 || oh % 2)) ||
        !std::isfinite(pipeline.nisStrength) || pipeline.nisStrength < 0 || pipeline.nisStrength > 1 ||
        cadence.maxGap < 2 || cadence.maxGap > 4 || !(cadence.cutMean >= 0) ||
        !(pipeline.sharpen >= 0 && pipeline.sharpen <= 1)) {
        throw std::runtime_error("Invalid worker options");
    }
    std::ofstream report(reportPath);
    if (!report) throw std::runtime_error("Could not open cadence report");
    process(options, report);
}
} // namespace

int main(int argc, char** argv) {
    useOwnVulkanDriver();
    useBinaryPipes();
    writeMessagesAtOnce();
    try {
        if (argc > 1 && std::string_view(argv[1]) == "replay") replayCommand(argc, argv);
        else if (argc > 1 && std::string_view(argv[1]) == "auto-flow") autoFlowCommand(argc, argv);
        else if (argc == 2 && std::string_view(argv[1]) == "nvenc-caps") nvencCapsCommand();
        else runCommand(argc, argv);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Framaleon: %s\n", error.what());
        return 1;
    }
}
