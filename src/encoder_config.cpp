// SPDX-License-Identifier: GPL-3.0-or-later
#include "direct_encoder.h"

#include <cstdio>
#include <stdexcept>

namespace framaleon {

EncoderConfig EncoderConfig::parse(const char* codec, const char* rate) {
    EncoderConfig config;
    if (codec) {
        const std::string name = codec;
        if (name == "h264") config.codec = Codec::H264;
        else if (name == "hevc") config.codec = Codec::Hevc;
        else if (name == "av1") config.codec = Codec::Av1;
        else throw std::runtime_error("Unknown NVENC codec " + name + " (h264, hevc or av1)");
    }
    if (rate) {
        char mode[16] = {};
        unsigned value = 0;
        char extra;
        if (std::sscanf(rate, "%15[a-z]:%u%c", mode, &value, &extra) != 2) {
            throw std::runtime_error(std::string("Invalid NVENC rate control ") + rate);
        }
        const std::string kind = mode;
        if (kind == "constqp" && value <= 51) {
            config.rate = Rate::ConstQp;
            config.qp = value;
        } else if ((kind == "vbr" || kind == "cbr") && value >= 100'000 && value <= 1'000'000'000) {
            config.rate = kind == "vbr" ? Rate::Vbr : Rate::Cbr;
            config.bitrate = value;
        } else {
            throw std::runtime_error(std::string("Invalid NVENC rate control ") + rate +
                                     " (constqp:0..51, vbr:BITS or cbr:BITS per second)");
        }
    }
    return config;
}

const char* EncoderConfig::codecName() const {
    return codec == Codec::Hevc ? "HEVC" : codec == Codec::Av1 ? "AV1" : "H.264";
}

} // namespace framaleon
