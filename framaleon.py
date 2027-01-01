#!/usr/bin/env python3
"""Converts 30 fps game videos to 60 fps with RIFE. To play live from a capture card, start framaleon-live."""

import argparse
from collections import Counter, defaultdict
import csv
from fractions import Fraction
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parent
FFMPEG = ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-xerror"]


def rate(value):
    try:
        result = Fraction(value)
        if 1 <= result <= 240:
            return result
    except (ValueError, ZeroDivisionError):
        pass
    raise argparse.ArgumentTypeError("Enter a frame rate from 1 to 240, such as 60000/1001")


def size(value):
    try:
        width, height = (int(side) for side in value.lower().split("x"))
        if all(2 <= side <= 8192 and side % 2 == 0 for side in (width, height)):
            return width, height
    except ValueError:
        pass
    raise argparse.ArgumentTypeError("Enter even dimensions such as 1920x1080")


# The largest input, processing and output size.
MAX_SIZE = (3840, 2160)
DEFAULT_SIZE = (1920, 1080)


def describe_size(value):
    return f"{value[0]}x{value[1]}"


# --motion-detail presets in rows, as in src/rife/interpolator.h. The width follows the frame's aspect ratio.
FLOW_PRESETS = {"low": 288, "medium": 384, "high": 432, "max": 576}
OLD_PRESETS = {"performance": "low", "balanced": "medium", "quality": "high", "ultra": "max"}   # still accepted
# Replay's default display delay. Large motion sizes need more time.
DELAY_MS, DELAY_LARGE_FLOW_MS, LARGE_FLOW_ROWS = 48, 60, 576


def default_delay(spec, width, height):
    resolved = resolve_flow(spec, width, height)
    return DELAY_LARGE_FLOW_MS if resolved and resolved[0][1] >= LARGE_FLOW_ROWS else DELAY_MS


def motion_detail(value):
    """RIFE's motion size: a preset, auto, a number of rows, or WIDTHxHEIGHT."""
    value = OLD_PRESETS.get(value.lower(), value.lower())
    if value in FLOW_PRESETS or value == "auto":
        return value
    try:
        sides = [int(side) for side in value.split("x")]
        if len(sides) in (1, 2) and all(32 <= side <= 4096 for side in sides):
            return value
    except ValueError:
        pass
    raise argparse.ArgumentTypeError("Enter low, medium, high, max, auto, a number of rows such as 432, "
                                     "or WIDTHxHEIGHT such as 768x432 (32 to 4096)")


def round_to(value, step):
    """The nearest multiple of step, rounding halves up like the C++ side."""
    return math.floor(value / step + .5) * step


def resolve_flow(spec, width, height):
    """The motion size for a frame size, and the network's padded size (multiples of 32).

    Matches rife::chooseFlowSize. None for auto, which the worker decides at startup."""
    if spec == "auto":
        return None
    if spec in FLOW_PRESETS:
        flow_width, flow_height = None, FLOW_PRESETS[spec]
    elif "x" in spec:
        flow_width, flow_height = (int(side) for side in spec.split("x"))
    else:
        flow_width, flow_height = None, int(spec)
    if flow_width is None:
        flow_width = max(8, round_to(flow_height * width / height, 8))
    return (flow_width, flow_height), (-(-flow_width // 32) * 32, -(-flow_height // 32) * 32)


def number(low, high):
    def parse(value):
        result = float(value)
        if not math.isfinite(result) or not low <= result <= high:
            raise argparse.ArgumentTypeError(f"Enter a number from {low} to {high}")
        return result
    return parse


# --sharpen levels as CAS sharpness. off skips the pass.
SHARPEN_LEVELS = {"off": 0.0, "low": 0.3, "medium": 0.6, "high": 1.0}


def sharpen_level(value):
    if value.lower() in SHARPEN_LEVELS:
        return SHARPEN_LEVELS[value.lower()]
    try:
        return number(0, 1)(value)
    except argparse.ArgumentTypeError:
        raise argparse.ArgumentTypeError("Enter off, low, medium, high or a CAS sharpness from 0 to 1") from None


# Transfer functions of HDR video (PQ and HLG), as ffprobe names them.
HDR_TRANSFERS = {"smpte2084", "arib-std-b67"}
# HDR to BT.709 SDR: linear light with white at 203 nits, BT.709 primaries, then the Hable tone curve.
HDR_TO_SDR = ("zscale=t=linear:npl=203,format=gbrpf32le,zscale=p=bt709,tonemap=tonemap=hable:desat=0,"
              "zscale=t=bt709:m=bt709:r=tv,format=yuv420p,")


def transfer(path):
    """The transfer function of a file's video, as ffprobe names it. Empty when the file does not say."""
    result = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                             "stream=color_transfer", "-of", "default=noprint_wrappers=1:nokey=1", str(path)],
                            capture_output=True, text=True)
    return result.stdout.strip() if result.returncode == 0 else ""


def decoder(args):
    width, height = args.process_size or args.size
    command = FFMPEG + ["-threads", str(args.threads)]
    if args.capture:
        if not args.input.is_char_device():
            raise RuntimeError(f"No capture device at {args.input}")
        capture_width, capture_height = getattr(args, "capture_size", None) or (width, height)
        command += ["-f", "v4l2", "-framerate", str(args.fps), "-video_size", f"{capture_width}x{capture_height}"]
        if args.capture_format:
            command += ["-input_format", args.capture_format]
    elif args.start:
        command += ["-ss", str(args.start)]
    if args.hwdecode:
        command += ["-hwaccel", HWACCEL]
    command += ["-i", str(args.input.resolve())]
    # Sample the input on the output's frame grid. Repeated frames stay: the worker looks for them.
    color = ":out_color_matrix=bt709:out_range=tv" if args.input_nv12 else ""
    pixel_format = "nv12" if args.input_nv12 else "rgba"
    # The pipeline works in BT.709 SDR, so HDR files are tone-mapped first.
    tone_map = HDR_TO_SDR if not args.capture and transfer(args.input) in HDR_TRANSFERS else ""
    filters = (f"fps={args.fps}:start_time=0,{tone_map}"
               f"scale={width}:{height}:force_original_aspect_ratio=decrease:force_divisible_by=2:flags=bicubic{color},"
               f"pad={width}:{height}:(ow-iw)/2:(oh-ih)/2,setsar=1,format={pixel_format}")
    return command + ["-map", "0:v:0", "-an", "-t", str(args.seconds), "-filter_threads", str(args.threads),
                      "-vf", filters, "-threads:v", "1", "-f", "rawvideo", "pipe:1"]


def videotoolbox_quality(qp):
    """Apple's encoder has a quality from 1 to 100 (best) instead of a quantizer from 51 to 0 (best)."""
    return max(1, round(100 - qp * 100 / 51))


def encoder(args, output, nv12):
    width, height = args.size
    command = FFMPEG + ["-f", "rawvideo", "-pixel_format", "nv12" if nv12 else "rgba",
                        "-video_size", f"{width}x{height}", "-framerate", str(args.fps), "-i", "pipe:0",
                        "-an", "-c:v", args.encoder, "-colorspace", "bt709", "-color_primaries", "bt709",
                        "-color_trc", "bt709", "-color_range", "tv", "-bf", "0"]
    if not nv12:
        command += ["-filter_threads", "2", "-vf", "scale=out_color_matrix=bt709:out_range=tv,format=yuv420p"]
    bitrate = None if args.bitrate is None else round(args.bitrate * 1e6)
    if args.encoder.endswith("_nvenc"):
        command += ["-preset", "p4", "-tune", "ll", "-rc", args.rate_control]
        if args.rate_control == "constqp":
            command += ["-qp", str(args.qp)]
        else:
            peak = bitrate if args.rate_control == "cbr" else 2 * bitrate
            command += ["-b:v", str(bitrate), "-maxrate", str(peak), "-bufsize", str(peak)]
    elif args.encoder.endswith("_videotoolbox"):
        if args.rate_control == "constqp":
            command += ["-q:v", str(videotoolbox_quality(args.qp))]
        else:
            command += ["-b:v", str(bitrate)]
            command += ["-constant_bit_rate", "1"] if args.rate_control == "cbr" else ["-maxrate", str(2 * bitrate)]
    else:
        command += ["-preset", "veryfast"]
        if args.rate_control == "constqp":
            command += ["-crf", str(args.qp)]
        elif args.rate_control == "vbr":
            command += ["-b:v", str(bitrate), "-maxrate", str(2 * bitrate), "-bufsize", str(2 * bitrate)]
        else:
            command += ["-b:v", str(bitrate), "-minrate", str(bitrate), "-maxrate", str(bitrate),
                        "-bufsize", str(bitrate), "-x264-params", "nal-hrd=cbr"]
        command += ["-threads", str(args.threads)]
    if args.encoder in ("hevc_nvenc", "hevc_videotoolbox"):
        command += ["-tag:v", "hvc1"]
    return command + ["-movflags", "+faststart", str(output)]


# The direct encoder's elementary streams, as FFmpeg's raw demuxers name them.
DIRECT_STREAMS = {"h264_nvenc": "h264", "hevc_nvenc": "hevc", "av1_nvenc": "obu"}


def direct_muxer(args, output):
    numerator, denominator = args.fps.numerator, args.fps.denominator
    # The stream has no B-frames, so its frames are in order. Number them on a time base that holds the exact rate.
    clock = f"setts=pts=N*{denominator}:dts=N*{denominator}:duration={denominator}:time_base=1/{numerator}"
    tag = ["-tag:v", "hvc1"] if args.encoder == "hevc_nvenc" else []
    return FFMPEG + ["-f", DIRECT_STREAMS[args.encoder], "-framerate", str(args.fps), "-i", "pipe:0", "-map", "0:v:0",
                     "-c:v", "copy", "-bsf:v", clock, *tag, "-video_track_timescale", str(numerator),
                     "-movflags", "+faststart", str(output)]


def rate_spec(args):
    """FRAMALEON_NVENC_RATE: constqp:QP, or vbr:/cbr: with bits per second."""
    if args.rate_control == "constqp":
        return f"constqp:{args.qp}"
    return f"{args.rate_control}:{round(args.bitrate * 1e6)}"


HWACCEL = "videotoolbox" if sys.platform == "darwin" else "cuda"   # FFmpeg's name for decoding on the GPU
CUDA = "nvcuda.dll" if os.name == "nt" else "libcuda.so.1"
NVENC = "nvEncodeAPI64.dll" if os.name == "nt" else "libnvidia-encode.so.1"


def load_library(name):
    import ctypes
    try:
        return ctypes.CDLL(name)
    except OSError:
        return None


def cuda_ready():
    """Whether the CUDA driver works. GPU decoding and direct NVENC need it."""
    cuda = load_library(CUDA)
    return cuda is not None and cuda.cuInit(0) == 0


def probe_cuda_decode(path, start=0):
    """Tries to decode two frames of a file on the GPU. Returns (works, reason).

    FFmpeg falls back to the CPU with a message when the GPU cannot decode a format, so any message counts as no."""
    if not cuda_ready():
        return False, "no CUDA driver"
    command = ["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-hwaccel", "cuda",
               "-hwaccel_output_format", "cuda"]
    if start:
        command += ["-ss", str(start)]
    command += ["-i", str(path), "-map", "0:v:0", "-frames:v", "2", "-f", "null", "-"]
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        return False, "the trial decode timed out"
    message = result.stderr.strip().splitlines()
    if result.returncode == 0 and not message:
        return True, "the GPU decodes this file"
    detail = message[0].split("] ", 1)[-1] if message else f"ffmpeg exited with code {result.returncode}"
    return False, f"the GPU cannot decode this file ({detail})"


def probe_direct_nvenc(worker):
    """Asks the worker what direct NVENC can do. Returns (interop, codecs, error).

    interop: the Vulkan device shares memory with CUDA. codecs: {encoder: (max width, max height, rate controls)}."""
    if not worker.is_file():
        return False, {}, "the worker is not built"
    if load_library(NVENC) is None:
        return False, {}, f"no {NVENC} (NVIDIA driver)"
    if not cuda_ready():
        return False, {}, "no CUDA driver"
    try:
        result = subprocess.run([str(worker), "nvenc-caps"], capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        return False, {}, "the NVENC query timed out"
    names = {"H.264": "h264_nvenc", "HEVC": "hevc_nvenc", "AV1": "av1_nvenc"}
    interop, codecs = False, {}
    for line in result.stdout.splitlines()[1:]:
        name, _, detail = (part.strip() for part in line.partition(":"))
        if name == "interop":
            interop = detail == "yes"
        elif name in names and detail.startswith("yes"):
            fields = detail.split()   # "yes, up to WxH, rate control constqp [vbr] [cbr]"
            width, height = (int(side) for side in fields[3].rstrip(",").split("x"))
            codecs[names[name]] = (width, height, set(fields[6:]))
    error = None if result.returncode == 0 else (result.stderr.strip().splitlines() or ["the NVENC query failed"])[-1]
    return interop, codecs, error


def choose_encoder(args):
    """--encoder auto: NVIDIA's H.264 encoder where it works, else libx264 on the CPU."""
    works = args.gpu_encode or try_encoder("h264_nvenc", None)[0]
    return "h264_nvenc" if works else "libx264"


def resolve_paths(args, plan):
    """Turns on GPU decoding, NV12 transfer and direct NVENC where this machine and run support them.

    Explicit choices stay. Sets plan.paths to the (decode, transfer, encode) descriptions, with the reason when one was
    left off."""
    replay = not hasattr(args, "gpu_encode")
    if getattr(args, "gpu_encode", None) and args.input_nv12 is False:
        raise RuntimeError("--gpu-encode needs NV12 input: leave out --input-rgba")
    notes = {}
    if not replay and args.gpu_encode is None:
        reasons = []
        if args.input_nv12 is False:
            reasons.append("--input-rgba")
        wanted = "h264_nvenc" if args.encoder == "auto" else args.encoder
        if wanted not in DIRECT_STREAMS:
            reasons.append(f"{wanted} is not an NVENC encoder")
        if args.fps not in (Fraction(60), Fraction(60000, 1001)):
            reasons.append("direct NVENC needs --fps 60 or 60000/1001")
        if not reasons:
            interop, codecs, error = probe_direct_nvenc(args.worker)
            caps = codecs.get(wanted)
            if error:
                reasons.append(error)
            elif not interop:
                reasons.append("the Vulkan device cannot share memory with CUDA")
            elif caps is None:
                reasons.append(f"this GPU's NVENC has no {wanted.removesuffix('_nvenc').upper()}")
            elif plan.output[0] > caps[0] or plan.output[1] > caps[1]:
                reasons.append(f"NVENC encodes up to {caps[0]}x{caps[1]}")
            elif args.rate_control not in caps[2]:
                reasons.append(f"NVENC has no {args.rate_control} rate control")
        args.gpu_encode = not reasons
        notes["encode"] = "; ".join(reasons)
    if not replay and args.encoder == "auto":
        args.encoder = choose_encoder(args)
    if args.input_nv12 is None:
        args.input_nv12 = True
    if args.gpu_encode:
        args.input_nv12 = True
    if args.hwdecode is None:
        if getattr(args, "capture", False):
            args.hwdecode, notes["decode"] = False, "capture input"
        elif getattr(args, "input", None) is None or not args.input.is_file():
            args.hwdecode, notes["decode"] = False, "no input file to try: doctor --input FILE"
        elif sys.platform == "darwin":
            args.hwdecode, notes["decode"] = False, "--hwdecode uses the video chip"
        else:
            args.hwdecode, reason = probe_cuda_decode(args.input, getattr(args, "start", 0))
            notes["decode"] = "" if args.hwdecode else reason
    off = lambda key: f" (auto: {notes[key]})" if notes.get(key) else ""
    chip = "VideoToolbox" if HWACCEL == "videotoolbox" else "CUDA"
    plan.paths = ((f"GPU ({chip}, --hwdecode)" if args.hwdecode else "CPU (FFmpeg)" + off("decode")),
                  "NV12 (--input-nv12)" if args.input_nv12 else "RGBA (--input-rgba)",
                  None if replay else "" if args.gpu_encode else off("encode"))
    return plan


def probe_size(path):
    """The width and height of a file's first video stream, or None."""
    result = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "stream=width,height",
                             "-of", "csv=p=0", str(path)], capture_output=True, text=True)
    try:
        width, height = (int(side) for side in result.stdout.strip().split(",")[:2])
        return width, height
    except ValueError:
        return None


def check_size(option, value):
    if value[0] > MAX_SIZE[0] or value[1] > MAX_SIZE[1]:
        raise RuntimeError(f"{option} {describe_size(value)} is larger than {describe_size(MAX_SIZE)}")


def resolve_plan(args):
    """Checks a run's sizes and encoder together and returns its plan. Raises RuntimeError when they cannot work."""
    output = args.size
    processing = args.process_size or output
    check_size("The output size (--size)", output)
    check_size("The processing size (--process-size)", processing)
    plan = SimpleNamespace(output=output, processing=processing, upscale=output != processing, input=None,
                           input_size=None, shrunk=False, flow=None, padded=None)
    capture_size = getattr(args, "capture_size", None)
    if getattr(args, "capture", False):
        plan.input_size = capture_size or processing
        check_size("The capture size (--capture-size)", plan.input_size)
        plan.input = f"V4L2 capture {describe_size(plan.input_size)} at {args.fps} fps"
    elif capture_size:
        raise RuntimeError("--capture-size applies to --capture")
    elif getattr(args, "input", None) is not None and args.input.is_file():
        plan.input_size = probe_size(args.input)
        if plan.input_size:
            check_size(f"The input video {args.input.name}", plan.input_size)
        plan.input = f"file {args.input.name}" + (f", {describe_size(plan.input_size)}" if plan.input_size else "")
        plan.shrunk = bool(plan.input_size) and processing == output == DEFAULT_SIZE and (
            plan.input_size[0] > output[0] or plan.input_size[1] > output[1])

    if plan.upscale:
        if output[0] < processing[0] or output[1] < processing[1]:
            raise RuntimeError(f"The output size {describe_size(output)} is smaller than the processing size "
                               f"{describe_size(processing)}. Lower --process-size instead.")
        if output[0] > 2 * processing[0] or output[1] > 2 * processing[1]:
            raise RuntimeError(f"The output size {describe_size(output)} is more than 2x the processing size "
                               f"{describe_size(processing)}: the upscaler goes up to 2x per axis.")
        if processing[0] * output[1] != processing[1] * output[0]:
            raise RuntimeError(f"The output size {describe_size(output)} and the processing size "
                               f"{describe_size(processing)} have different aspect ratios.")
    elif args.upscale is not None:
        raise RuntimeError("--upscale applies when the output (--size) is larger than the processing size "
                           "(--process-size)")
    if args.nis_strength is not None and args.upscale != "nis":
        raise RuntimeError("--nis-strength requires --upscale nis")
    plan.filter = args.upscale or "lanczos"
    plan.strength = .35 if args.nis_strength is None else args.nis_strength

    plan.interpolate = getattr(args, "method", "rife") == "rife"
    if plan.interpolate and (resolved := resolve_flow(args.motion_detail, *processing)):
        (flow_width, flow_height), plan.padded = resolved
        plan.flow = flow_width, flow_height
        name = f"--motion-detail {args.motion_detail}" + (
            "" if args.motion_detail == describe_size(plan.flow) else f" ({describe_size(plan.flow)})")
        if not (32 <= flow_width <= 4096 and 32 <= flow_height <= 4096):
            raise RuntimeError(f"{name} is outside 32..4096")
        if flow_width > processing[0] or flow_height > processing[1]:
            raise RuntimeError(f"{name} is larger than the processing size {describe_size(processing)}. "
                               "Choose a lower motion detail.")
        if processing[0] > 16 * flow_width or processing[1] > 16 * flow_height:
            raise RuntimeError(f"The processing size {describe_size(processing)} is more than 16x {name} per axis. "
                               "Choose a higher motion detail.")

    if args.rate_control == "constqp":
        if args.bitrate is not None:
            raise RuntimeError("--bitrate applies to --rate-control vbr or cbr")
        if args.qp is None:
            args.qp = 16
    else:
        if args.bitrate is None:
            raise RuntimeError(f"--rate-control {args.rate_control} needs --bitrate")
        if args.qp is not None:
            raise RuntimeError("--qp applies to --rate-control constqp")
    if args.gpu_encode:
        if args.encoder != "auto" and args.encoder not in DIRECT_STREAMS:
            raise RuntimeError("--gpu-encode needs an NVENC encoder: h264_nvenc, hevc_nvenc or av1_nvenc")
        if args.fps not in (Fraction(60), Fraction(60000, 1001)):
            raise RuntimeError("--gpu-encode needs --fps 60 or 60000/1001")
    return plan


def describe_rate(args):
    if args.rate_control == "constqp" and args.encoder.endswith("_videotoolbox"):
        return f"quality {videotoolbox_quality(args.qp)} of 100"
    if args.rate_control == "constqp":
        return f"constant QP {args.qp}" if args.encoder.endswith("_nvenc") else f"CRF {args.qp}"
    return f"{args.rate_control.upper()} {args.bitrate:g} Mbit/s"


def describe_plan(plan, args):
    """The plan as framaleon.py doctor prints it."""
    lines = ["Plan (framaleon.py run with these options)"]
    lines.append(f"  Input:       {plan.input or 'none given (--input FILE or --capture)'}"
                 + (f", scaled to {describe_size(plan.processing)}" if plan.input_size and
                    plan.input_size != plan.processing else ""))
    if plan.shrunk:
        width, height = (side & ~1 for side in plan.input_size)
        lines.append(f"               larger than the default output: --size {width}x{height} keeps its size")
    lines.append(f"  Processing:  {describe_size(plan.processing)}, "
                 + ("RIFE 4.6 frame generation" if plan.interpolate else "real frames repeated (--method repeat)"))
    if plan.interpolate and plan.flow:
        lines.append(f"  Motion:      {args.motion_detail}: {describe_size(plan.flow)} (network {describe_size(plan.padded)})")
    elif plan.interpolate:
        budget = 2000 / float(args.fps)
        lines.append(f"  Motion:      auto: at startup, the largest preset that fits {describe_size(plan.processing)} "
                     f"and needs at most {.75 * budget:.2f} ms (75 % of the {budget:.2f} ms frame pair)"
                     + {(True, True): ", upscaling and sharpening of both output frames included",
                        (True, False): ", upscaling of both output frames included",
                        (False, True): ", sharpening of both output frames included",
                        (False, False): ""}[(bool(plan.upscale), args.sharpen > 0)])
    if plan.upscale:
        factor = plan.output[0] / plan.processing[0]
        lines.append(f"  Upscaling:   {plan.filter.upper() if plan.filter == 'nis' else 'Lanczos'} {factor:g}x"
                     + (f", strength {plan.strength:g}" if plan.filter == "nis" else ""))
    else:
        lines.append("  Upscaling:   none")
    if plan.interpolate:
        lines.append(f"  HUD:         {'on' if args.hud else 'off'}")
        lines.append(f"  Synthesis:   {args.warp_sampler} warp, sharpen {args.sharpen:g}")
        if hasattr(args, "max_gap"):
            lines.append(f"  Cadence:     repeats found against the stream's measured noise, interpolate gaps up to "
                         f"{args.max_gap} ticks")
    lines.append(f"  Output:      {describe_size(plan.output)} at {args.fps} fps")
    paths = getattr(plan, "paths", None)
    if paths:
        lines.append(f"  Decoding:    {paths[0]}")
        lines.append(f"  Transfer:    {paths[1]} to the worker")
    if args.gpu_encode:
        codec = {"h264_nvenc": "H.264", "hevc_nvenc": "HEVC", "av1_nvenc": "AV1"}[args.encoder]
        lines.append(f"  Encoder:     direct NVENC {codec} from GPU surfaces (--gpu-encode), {describe_rate(args)}")
    else:
        lines.append(f"  Encoder:     ffmpeg {args.encoder}, {describe_rate(args)}" + (paths[2] or "" if paths else ""))
    return "\n".join(lines)


def pipeline(stages, env):
    children = []
    try:
        for index, (name, command) in enumerate(stages):
            upstream = children[-1][1].stdout if children else None
            child = subprocess.Popen(command, stdin=upstream, env=env,
                                     stdout=subprocess.PIPE if index < len(stages) - 1 else None)
            children.append((name, child))
            if upstream is not None:
                upstream.close()
        failures = []
        for name, child in reversed(children):
            if code := child.wait():
                failures.append(f"{name} exited with code {code}")
        if failures:
            raise RuntimeError("; ".join(failures))
    finally:
        for _, child in children:
            if child.stdout is not None:
                child.stdout.close()
            if child.poll() is None:
                child.kill()
            child.wait()


def percentile(samples, fraction):
    ordered = sorted(samples)
    return ordered[math.ceil(fraction * len(ordered)) - 1]


def describe_timings(samples):
    return "/".join(f"{value:.2f}" for value in [
        percentile(samples, .50), percentile(samples, .95), percentile(samples, .99), max(samples)
    ])


def worker_environment(args):
    env = dict(os.environ)
    env["FRAMALEON_HUD"] = str(int(args.hud and getattr(args, "method", "rife") == "rife"))
    env["FRAMALEON_FLOW_SIZE"] = args.motion_detail
    env["FRAMALEON_WARP_SAMPLER"] = args.warp_sampler
    if args.rife_bits != "auto":
        env["FRAMALEON_RIFE_BITS"] = args.rife_bits
    env["FRAMALEON_OUTPUT_FPS"] = f"{args.fps.numerator}/{args.fps.denominator}"
    return env


def summarize(report, fps=None, wall_seconds=None):
    gaps = Counter()
    actions = Counter()
    timings = defaultdict(list)
    anchor_times = []
    stage_times = defaultdict(list)
    count = generated = held = 0
    with report.open(newline="") as stream:
        for row in csv.DictReader(stream):
            gap = int(row["gap_ticks"])
            count += gap
            generated += int(row["generated"])
            held += int(row["held"])
            actions[row["action"]] += 1
            if row["action"] != "end":
                gaps[gap] += 1
            if row["gpu_ms"]:
                if row["action"] == "interpolate":
                    timings[gap].append((float(row["gpu_ms"]), float(row["worker_ms"])))
                else:
                    anchor_times.append(float(row["gpu_ms"]))
            if row["action"] == "interpolate":
                for stage in (
                    "input_pipe_ms", "cadence_ms", "cadence_tail_ms", "cpu_staging_ms", "gpu_upload_ms",
                    "gpu_input_color_ms", "gpu_interpolate_ms", "gpu_upscale_ms", "gpu_sharpen_ms", "gpu_nv12_ms",
                    "gpu_readback_ms", "gpu_encoder_copy_ms", "gpu_hud_ms", "encoder_wait_ms", "submit_wait_ms",
                    "output_pipe_ms",
                ):
                    if row.get(stage):
                        stage_times[stage].append(float(row[stage]))
    source_updates = sum(actions.values())
    print(f"{count} output ticks · {source_updates} detected source frames · {generated} generated · {held} held")
    if fps is not None and count:
        seconds = count / float(fps)
        print(f"Detected source updates: {source_updates / seconds:.2f} fps · "
              f"Non-held output: {(source_updates + generated) / seconds:.2f} fps · "
              f"Output grid: {float(fps):.2f} fps")
    if wall_seconds is not None and wall_seconds > 0:
        print(f"End-to-end processing throughput: {count / wall_seconds:.2f} output frames/s")
    print("Source intervals (ticks → count):", dict(sorted(gaps.items())))
    print("Interval actions:", dict(actions))
    for gap, samples in sorted(timings.items()):
        gpu, worker = zip(*samples)
        print(f"{gap}× ({len(samples)} intervals)  GPU p50/p95/p99/max {describe_timings(gpu)} ms  "
              f"worker {describe_timings(worker)} ms")
    if anchor_times:
        print(f"Original-frame-only GPU p95 {percentile(anchor_times, .95):.2f} ms ({len(anchor_times)} intervals)")
    for stage, samples in stage_times.items():
        if any(samples):
            print(f"{stage} ({len(samples)} warm intervals) p50/p95/p99/max {describe_timings(samples)}")


def run(args):
    if not args.worker.is_file():
        raise RuntimeError(f"Worker missing at {args.worker}. Build it with CMake first.")
    if args.capture and args.start:
        raise RuntimeError("--start applies to file input")
    if args.capture and args.prefetch:
        raise RuntimeError("--prefetch currently applies to file input")
    if not args.capture and not args.input.is_file():
        raise RuntimeError(f"Input file missing at {args.input}")
    plan = resolve_plan(args)
    output = args.output.resolve()
    if output.suffix.lower() != ".mp4":
        raise RuntimeError("The output filename must end in .mp4")
    report = output.with_suffix(".csv")
    if os.path.lexists(output) or os.path.lexists(report):
        raise RuntimeError("Output MP4 or CSV already exists. Choose a new output name.")
    resolve_paths(args, plan)
    output.parent.mkdir(parents=True, exist_ok=True)
    print(describe_plan(plan, args), flush=True)
    started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix=".framaleon-", dir=output.parent) as temp:
        staged_video = Path(temp) / "video.mp4"
        staged_report = Path(temp) / "cadence.csv"
        width, height = plan.processing
        worker = [str(args.worker.resolve()), str(width), str(height), str(args.sharpen), str(args.max_gap),
                  str(args.cut_mean), args.method, str(staged_report)]
        nv12 = args.input_nv12 or (args.encoder.endswith("_nvenc") and (
            args.method != "repeat" or args.sharpen > 0 or plan.upscale
        ))
        if plan.upscale:
            transport = "nv12-in-out" if args.input_nv12 else "nv12" if nv12 else "rgba"
            worker += [transport, *map(str, plan.output), str(plan.strength), plan.filter]
        elif nv12:
            worker.append("nv12-in-out" if args.input_nv12 else "nv12")
        env = worker_environment(args)
        if args.profile:
            env["FRAMALEON_PROFILE"] = "1"
        if args.gpu_encode:
            env["FRAMALEON_DIRECT_NVENC"] = f"{args.fps.numerator}/{args.fps.denominator}"
            env["FRAMALEON_NVENC_CODEC"] = args.encoder.removesuffix("_nvenc")
            env["FRAMALEON_NVENC_RATE"] = rate_spec(args)
        if args.prefetch:
            env["FRAMALEON_PREFETCH"] = "1"
        sink = direct_muxer(args, staged_video) if args.gpu_encode else encoder(args, staged_video, nv12)
        pipeline([("decoder", decoder(args)), ("Vulkan worker", worker),
                  ("muxer" if args.gpu_encode else "encoder", sink)], env)
        os.link(staged_report, report)
        try:
            os.link(staged_video, output)
        except OSError:
            report.unlink()
            raise
    elapsed = time.monotonic() - started
    summarize(report, args.fps, elapsed)
    print(f"Finished in {elapsed:.2f} s")
    print(output)
    print(report)


def run_replay(args):
    if not args.input.is_file():
        raise RuntimeError(f"Input file missing at {args.input}")
    if not args.worker.is_file():
        raise RuntimeError(f"Worker missing at {args.worker}. Run scripts/build.py first.")
    if args.fps not in (Fraction(60), Fraction(60000, 1001)):
        raise RuntimeError("Replay supports output rates of 60 and 60000/1001")
    report = args.report.absolute()
    if os.path.lexists(report):
        raise RuntimeError("Replay report already exists. Choose a new report name.")
    report.parent.mkdir(parents=True, exist_ok=True)
    if args.display_delay is None:
        args.display_delay = default_delay(args.motion_detail, *args.size)
    paths = resolve_paths(args, SimpleNamespace()).paths
    print(f"Decoding: {paths[0]} · Transfer: {paths[1]}", flush=True)
    with tempfile.TemporaryDirectory(prefix=".framaleon-", dir=report.parent) as temp:
        staged = Path(temp) / "replay.csv"
        worker = [str(args.worker.resolve()), "replay", *map(str, args.size), str(args.fps.numerator),
                  str(args.fps.denominator), str(args.display_delay), str(args.max_gap), str(args.cut_mean),
                  args.method, str(staged), str(args.inference_delay_ms)]
        if args.input_nv12:
            worker.append("nv12")
        env = worker_environment(args)
        env["FRAMALEON_REPLAY_SHARPEN"] = str(args.sharpen if args.method == "rife" else 0)
        if args.method == "rife":
            earliest_ms = (args.max_gap - 1) * 1000 / args.fps
            if args.display_delay <= earliest_ms:
                print(f"At max gap {args.max_gap}, the first generated frame needs more than "
                      f"{float(earliest_ms):.1f} ms of display delay before any GPU work.", flush=True)
        pipeline([("decoder", decoder(args)), ("replay scheduler", worker)], env)
        with staged.open(newline="") as stream:
            rows = list(csv.DictReader(stream))
        if not rows:
            raise RuntimeError("The replay scheduler returned no output ticks")
        os.link(staged, report)
    counts = Counter(row["decision"] for row in rows)
    wake_times = [float(row["wake_late_ms"]) for row in rows]
    inference_times = [float(row["inference_ms"]) for row in rows if row["inference_ms"]]
    print(f"{len(rows)} presentation decisions at {args.fps} Hz with {args.display_delay:g} ms display delay")
    print("Decisions:", dict(counts))
    print("Scheduler wake lateness p50/p95/p99/max:", describe_timings(wake_times), "ms")
    if inference_times:
        print("Inference for selected generated frames p50/p95/p99/max:", describe_timings(inference_times), "ms")
    print(report)


def connectors():
    return sorted(Path("/sys/class/drm").glob("card*-HDMI-*/status"))


def devices(_args):
    for port in connectors():
        print(f"{port.parent.name}: {port.read_text().strip()}")
    capture = sorted(Path("/dev").glob("video*"))
    print("V4L2 capture:", ", ".join(map(str, capture)) or "no /dev/video devices")


def ffmpeg_encoders():
    """Names of the encoders this ffmpeg was built with."""
    result = subprocess.run(["ffmpeg", "-hide_banner", "-encoders"], capture_output=True, text=True)
    return {fields[1] for fields in map(str.split, result.stdout.splitlines())
            if len(fields) >= 2 and len(fields[0]) == 6 and fields[0][0] == "V"}


def try_encoder(name, render_node):
    """Encodes a few blank frames with an ffmpeg encoder: (works, error text)."""
    source = ["-f", "lavfi", "-i", "color=c=gray:s=256x144:r=30:d=0.2"]
    if name.endswith("_vaapi"):
        if render_node is None:
            return False, "no /dev/dri render node"
        command = FFMPEG + ["-vaapi_device", str(render_node)] + source + ["-vf", "format=nv12,hwupload"]
    else:
        command = FFMPEG + source
    try:
        result = subprocess.run(command + ["-c:v", name, "-f", "null", "-"], capture_output=True, text=True, timeout=30)
    except subprocess.TimeoutExpired:
        return False, "timed out"
    # The first message names the cause ("No capable devices found", "No VA display found ...").
    lines = result.stderr.strip().splitlines()
    return result.returncode == 0, lines[0].split("] ", 1)[-1] if lines else ""


def doctor(args):
    if not args.tool.is_file():
        raise RuntimeError(f"Diagnostics tool missing at {args.tool}. Build it with CMake first.")
    result = subprocess.run([str(args.tool)], capture_output=True, text=True)
    print(result.stdout, end="")
    if result.stderr:
        print(result.stderr, end="")
    # The chosen device's block of the report says whether its Vulkan driver can share memory with CUDA.
    chosen = next((block for block in result.stdout.split("\nDevice ") if "<- Framaleon uses this one" in block), "")
    interop = "[yes] Direct NVENC interop" in chosen

    print("\nEncoders")
    cuda, nvenc = load_library(CUDA), load_library(NVENC)
    cuda_ready = cuda is not None and cuda.cuInit(0) == 0
    direct = args.worker.is_file() and interop and cuda_ready and nvenc is not None
    print(f"  [{'yes' if direct else 'no '}] direct NVENC (--gpu-encode): worker built "
          f"{'yes' if args.worker.is_file() else 'no'}, Vulkan-CUDA interop {'yes' if interop else 'no'}, "
          f"CUDA {'yes' if cuda_ready else 'no'}, NVENC {'yes' if nvenc is not None else 'no'}")
    if direct:
        # The worker opens an NVENC session on the chosen GPU and lists its codecs.
        caps = subprocess.run([str(args.worker), "nvenc-caps"], capture_output=True, text=True, timeout=60)
        names = {"H.264": "h264_nvenc", "HEVC": "hevc_nvenc", "AV1": "av1_nvenc"}
        for line in caps.stdout.splitlines()[1:]:
            codec, detail = (part.strip() for part in line.split(":", 1))
            if codec not in names:
                continue
            works = detail.startswith("yes")
            print(f"    [{'yes' if works else 'no '}] {codec} (--gpu-encode --encoder {names[codec]})"
                  + (detail[3:] if works else ""))
        if caps.returncode:
            print(f"    [no ] could not query NVENC: {caps.stderr.strip()}")
    built = ffmpeg_encoders()
    nodes = sorted(Path("/dev/dri").glob("renderD*"))
    render_node = nodes[0] if nodes else None
    for api in ("videotoolbox",) if sys.platform == "darwin" else ("nvenc", "vaapi"):
        for codec in ("h264", "hevc") if api == "videotoolbox" else ("h264", "hevc", "av1"):
            name = f"{codec}_{api}"
            if name not in built:
                print(f"  [no ] ffmpeg {name}: not built into ffmpeg")
                continue
            works, detail = try_encoder(name, render_node)
            where = f" on {render_node}" if api == "vaapi" and render_node else ""
            print(f"  [{'yes' if works else 'no '}] ffmpeg {name}{where}" + ("" if works else f": {detail}"))
    print(f"  [{'yes' if 'libx264' in built else 'no '}] ffmpeg libx264 (CPU, --encoder libx264)")

    print()
    plan_error = None
    try:
        plan = resolve_paths(args, resolve_plan(args))
        print(describe_plan(plan, args))
    except RuntimeError as error:
        plan, plan_error = None, error
        print(f"Plan: not possible: {error}")
    if args.benchmark and plan and plan.interpolate and args.motion_detail == "auto":
        command = [str(args.worker), "auto-flow", *map(str, plan.processing), str(args.fps)]
        if args.hud:
            command.append("hud-net")
        if plan.upscale:
            command.append(f"upscale={plan.output[0]}x{plan.output[1]}:{plan.filter}:{plan.strength}")
        command += [f"sharpen={args.sharpen}"] if args.sharpen > 0 else []
        benchmark = subprocess.run(command, capture_output=True, text=True)
        print("\nStartup benchmark of --motion-detail auto (framaleon-worker auto-flow)")
        print("  " + (benchmark.stdout + benchmark.stderr).strip().replace("\n", "\n  "))
    if result.returncode:
        raise RuntimeError("No usable Vulkan device or context (see above)")
    if plan_error:
        raise plan_error


def play_hdmi(args):
    if not args.input.is_file():
        raise RuntimeError(f"Input file missing at {args.input}")
    connected = []
    for status in connectors():
        card, connector = status.parent.name.split("-", 1)
        if status.read_text().strip() == "connected" and (args.connector is None or connector == args.connector):
            connected.append((card, connector))
    if len(connected) != 1:
        raise RuntimeError("Select one connected HDMI display. Run framaleon.py devices to list ports.")
    card, connector = connected[0]
    drm = Path("/dev/dri") / card
    if not drm.is_char_device():
        raise RuntimeError(f"DRM device {drm} is unavailable. Run playback from a local console with DRM access.")
    if not shutil.which("mpv"):
        raise RuntimeError("Install Debian's mpv package to use DRM/HDMI playback.")
    subprocess.run(["mpv", "--no-config", "--vo=gpu", "--gpu-context=drm", f"--drm-device={drm}",
                    f"--drm-connector={connector}", f"--drm-mode={args.mode}", "--video-sync=display-resample",
                    "--", str(args.input.resolve())], check=True)


def flow_option(parser):
    parser.add_argument("--motion-detail", "--flow-size", dest="motion_detail", type=motion_detail, default="high",
                        help="the size RIFE estimates motion at: low (288 rows), medium (384), high (432), max (576), "
                             "auto (the largest that a startup benchmark finds fast enough), a number of rows, or "
                             "WIDTHxHEIGHT (default: high)")
    parser.add_argument("--rife-bits", choices=("auto", "16", "32"), default="auto",
                        help="RIFE's precision: 16 is faster, 32 a little more exact (default: auto, 16 on cards that "
                             "calculate in 16 bits, else 32)")
    parser.add_argument("--warp-sampler", choices=("bilinear", "catmull", "keys", "keys5", "sharp5"),
                        default="sharp5",
                        help="for testing: the filter that warps the generated frame (default: sharp5)")
    parser.add_argument("--gpu", metavar="NAME", help="the graphics card to use, by name, part of a name or UUID; doctor "
                                                      "lists them (default: a separate card before a built-in one)")


def hud_option(parser):
    parser.add_argument("--hud", "--hud-net", dest="hud", action=argparse.BooleanOptionalAction, default=True,
                        help="keep on-screen text and HUD steady in generated frames (default: on)")


def output_options(parser):
    """The sizes and encoding of a run. doctor takes them too, to show the plan."""
    parser.add_argument("--size", type=size, default=DEFAULT_SIZE,
                        help="output dimensions, up to 3840x2160 (default: 1920x1080)")
    parser.add_argument("--fps", type=rate, default=Fraction(60000, 1001))
    parser.add_argument("--process-size", type=size,
                        help="frame generation dimensions, up to 3840x2160; the output is upscaled "
                             "from them by up to 2x per axis (default: the output size)")
    parser.add_argument("--capture-size", type=size,
                        help="V4L2 capture dimensions with --capture, up to 3840x2160 (default: the processing size)")
    parser.add_argument("--upscale", choices=("lanczos", "nis"),
                        help="upscaler when the output is larger than --process-size (default: lanczos)")
    parser.add_argument("--nis-strength", type=number(0, 1), help="NIS edge enhancement strength (default: 0.35)")
    parser.add_argument("--method", choices=("rife", "repeat"), default="rife",
                        help="rife: RIFE 4.6 frame generation (motion at --motion-detail); repeat: hold real frames")
    parser.add_argument("--encoder", choices=("auto", "h264_nvenc", "hevc_nvenc", "av1_nvenc", "h264_videotoolbox",
                                                "hevc_videotoolbox", "libx264"),
                        default="auto", help="(default: auto, h264_nvenc on NVIDIA cards, else libx264 on the CPU; "
                                             "videotoolbox is the Mac's video chip; doctor lists what works)")
    parser.add_argument("--gpu-encode", action=argparse.BooleanOptionalAction, default=None,
                        help="encode NV12 directly from shared GPU surfaces with NVENC, at the output size, with no "
                             "encoder pipe (default: on when the GPU, the encoder and --fps allow it; doctor shows "
                             "the choice)")
    parser.add_argument("--rate-control", choices=("constqp", "vbr", "cbr"), default="constqp",
                        help="constqp: constant quantizer (--qp; CRF for libx264, a quality for videotoolbox); vbr or cbr: "
                             "--bitrate (default: constqp)")
    parser.add_argument("--qp", type=int, choices=range(52), metavar="0-51",
                        help="quantizer for --rate-control constqp (default: 16)")
    parser.add_argument("--bitrate", type=number(.1, 1000), help="Mbit/s for --rate-control vbr or cbr")


def input_options(process, *, default_max_gap=4):
    process.add_argument("input", type=Path)
    flow_option(process)
    process.add_argument("--worker", type=Path, default=program("framaleon-worker"))
    process.add_argument("--start", type=number(0, 1e9), default=0)
    process.add_argument("--seconds", type=number(.01, 1e9), default=20)
    process.add_argument("--max-gap", type=int, choices=(2, 3, 4), default=default_max_gap)
    process.add_argument("--cut-mean", type=number(0, 255), default=35,
                         help="a new frame whose mean |RGB difference| to the last real frame is at least this is a "
                              "scene cut: held, not interpolated (default: 35)")
    process.add_argument("--threads", type=int, choices=range(1, 17), default=4)
    decode_options(process)


def decode_options(parser):
    """How frames reach the worker. resolve_paths decides what is left out."""
    parser.add_argument("--hwdecode", action=argparse.BooleanOptionalAction, default=None,
                        help="decode the input on the GPU with CUDA, or on a Mac with its video chip (default: on when a "
                             "trial decode with CUDA works, off on a Mac)")
    parser.add_argument("--input-nv12", dest="input_nv12", action="store_const", const=True, default=None,
                        help="transfer limited-range BT.709 NV12 from the decoder to the worker (the default)")
    parser.add_argument("--input-rgba", dest="input_nv12", action="store_const", const=False,
                        help="transfer RGBA instead (2.7x the bytes; the colour conversion is then FFmpeg's, and "
                             "--gpu-encode is off)")


def version():
    """The version in CMakeLists.txt, which the programs are built with. A ready-made folder has it in a file."""
    if (ROOT / "VERSION").is_file():
        return (ROOT / "VERSION").read_text().strip()
    build = (ROOT / "CMakeLists.txt").read_text()
    number = re.search(r"project\(Framaleon VERSION ([\d.]+)", build)[1]
    return number + re.search(r'set\(FRAMALEON_VERSION "\$\{PROJECT_VERSION\}(.*?)"\)', build)[1]


def build_parser():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", action="version", version=f"Framaleon {version()}")
    commands = parser.add_subparsers(dest="command", required=True)
    process = commands.add_parser("run", help="Render a video and write a cadence CSV")
    input_options(process, default_max_gap=2)
    output_options(process)
    process.add_argument("-o", "--output", required=True, type=Path)
    process.add_argument("--sharpen", type=sharpen_level, default=0.0,
                         help="final contrast-adaptive sharpening (CAS): off, low, medium, high or a sharpness "
                              "from 0 to 1 (default: off)")
    process.add_argument("--prefetch", action="store_true", help="read ahead with four reusable decoder buffers")
    process.add_argument("--profile", action="store_true", help="record host and Vulkan stage timings")
    process.add_argument("--capture", action="store_true", help="Read a V4L2 device instead of a file")
    process.add_argument("--capture-format", help="V4L2 input format, for example nv12 or mjpeg")
    hud_option(process)
    process.set_defaults(action=run)
    replay = commands.add_parser("replay", help="Exercise a paced headless frame scheduler and write a decision CSV")
    input_options(replay, default_max_gap=2)
    replay.add_argument("--size", type=size, default=(1920, 1080), help="output dimensions (default: 1920x1080)")
    replay.add_argument("--fps", type=rate, default=Fraction(60000, 1001))
    replay.add_argument("--report", required=True, type=Path)
    replay.add_argument("--method", choices=("rife", "repeat"), default="rife")
    replay.add_argument("--sharpen", type=sharpen_level, default=0.0, help="as run's --sharpen (default: off)")
    hud_option(replay)
    replay.add_argument("--display-delay", "--lookahead-ms", dest="display_delay", type=number(1, 250), default=None,
                        help="how far behind the source frames are shown, in ms (default: 48, or 60 from 576 rows)")
    replay.add_argument("--inference-delay-ms", type=number(0, 1000), default=0, help="inject inference delay to test fallback")
    replay.set_defaults(action=run_replay, process_size=None, capture=False, capture_format=None)
    stats = commands.add_parser("summary", help="Summarize an existing cadence CSV")
    stats.add_argument("report", type=Path)
    stats.add_argument("--fps", type=rate, help="output grid used by the run, for detected and non-held FPS")
    stats.set_defaults(action=lambda args: summarize(args.report, args.fps))
    commands.add_parser("devices", help="Show HDMI connector status and capture devices").set_defaults(action=devices)
    check = commands.add_parser("doctor", help="Show the Vulkan devices, what Framaleon can use on them, the encoders, "
                                               "and the plan a run with the given options resolves to")
    check.add_argument("--tool", type=Path, default=program("framaleon-doctor"))
    check.add_argument("--worker", type=Path, default=program("framaleon-worker"))
    check.add_argument("--input", type=Path, help="a video file, to include its size in the plan")
    check.add_argument("--capture", action="store_true", help="plan a V4L2 capture")
    hud_option(check)
    check.add_argument("--sharpen", type=sharpen_level, default=0.0,
                       help="run's --sharpen; --benchmark times it too (default: off)")
    check.add_argument("--benchmark", action="store_true",
                       help="with --motion-detail auto: run the startup benchmark now and show its choice")
    flow_option(check)
    output_options(check)
    decode_options(check)
    check.set_defaults(action=doctor)
    play = commands.add_parser("play-hdmi", help="Play a rendered file to an HDMI display through DRM")
    play.add_argument("input", type=Path)
    play.add_argument("--connector", help="HDMI connector name, for example HDMI-A-1")
    play.add_argument("--mode", default="preferred", help="DRM display mode, for example 1920x1080@60")
    play.set_defaults(action=play_hdmi)
    return parser


def program(name):
    """One of our programs: next to this file in a ready-made folder, in the Mac app, or where it is built."""
    name += ".exe" if os.name == "nt" else ""
    built = ROOT / "build" / name
    return next((file for file in (ROOT / name, ROOT.parent / "MacOS" / name) if file.is_file()), built)


def main():
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(errors="replace")   # Windows may send the output to a file that has no "·"
    parser = build_parser()
    args = parser.parse_args()
    if getattr(args, "gpu", None):
        os.environ["FRAMALEON_GPU"] = args.gpu   # for every program started from here
    if program("ffmpeg").is_file():   # the downloads for Windows and macOS bring it along
        os.environ["PATH"] = str(program("ffmpeg").parent) + os.pathsep + os.environ.get("PATH", "")
    try:
        if args.command in ("run", "replay", "doctor") and not (shutil.which("ffmpeg") and shutil.which("ffprobe")):
            raise RuntimeError("FFmpeg is missing. Install it with " + {
                "darwin": "Homebrew: brew install ffmpeg", "win32": "winget install Gyan.FFmpeg, then open a new terminal",
            }.get(sys.platform, "your package manager, on Debian: sudo apt install ffmpeg"))
        args.action(args)
    except (RuntimeError, OSError, subprocess.SubprocessError) as error:
        parser.exit(1, f"Framaleon: {error}\n")
    except KeyboardInterrupt:
        parser.exit(130, "Framaleon interrupted\n")


if __name__ == "__main__":
    main()
