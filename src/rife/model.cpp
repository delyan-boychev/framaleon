// SPDX-License-Identifier: GPL-3.0-or-later
#include "rife/model.h"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>

namespace framaleon::rife {
namespace {

struct LayerSpec {
    std::string type;
    std::map<int, std::string> params;   // ncnn "key=value" pairs (array parameters keep their raw text)

    int integer(int key, int fallback) const {
        const auto it = params.find(key);
        return it == params.end() ? fallback : std::stoi(it->second);
    }
};

std::vector<LayerSpec> weightedLayers(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("Cannot open " + path.string());
    std::string magic;
    int layers = 0, blobs = 0;
    if (!(file >> magic >> layers >> blobs) || magic != "7767517") {
        throw std::runtime_error(path.string() + " is not an ncnn param file");
    }
    std::vector<LayerSpec> result;
    std::string line;
    std::getline(file, line);
    while (std::getline(file, line)) {
        std::istringstream fields(line);
        LayerSpec layer;
        std::string name;
        int bottoms = 0, tops = 0;
        if (!(fields >> layer.type >> name >> bottoms >> tops)) continue;
        for (int i = 0; i < bottoms + tops; ++i) fields >> name;
        for (std::string pair; fields >> pair;) {
            const auto equals = pair.find('=');
            if (equals == std::string::npos) throw std::runtime_error("Malformed parameter in " + path.string());
            layer.params[std::stoi(pair.substr(0, equals))] = pair.substr(equals + 1);
        }
        if (layer.type == "Convolution" || layer.type == "Deconvolution") result.push_back(std::move(layer));
    }
    return result;
}

float halfToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000) << 16;
    uint32_t exponent = (h >> 10) & 0x1f, mantissa = h & 0x3ff, bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {   // subnormal: normalise
            exponent = 127 - 15 + 1;
            while (!(mantissa & 0x400)) {
                mantissa <<= 1;
                --exponent;
            }
            bits = sign | (exponent << 23) | ((mantissa & 0x3ff) << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7f800000 | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 127 - 15) << 23) | (mantissa << 13);
    }
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

class WeightReader {
public:
    explicit WeightReader(const std::filesystem::path& path) : path_(path) {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) throw std::runtime_error("Cannot open " + path.string());
        data_.resize(size_t(file.tellg()));
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(data_.data()), std::streamsize(data_.size()))) {
            throw std::runtime_error("Cannot read " + path.string());
        }
    }

    // A 4-byte tag, then FP16 values (padded to 4 bytes) or FP32 values.
    std::vector<float> tagged(size_t count) {
        const uint32_t tag = word();
        std::vector<float> values(count);
        if (tag == 0x01306B47) {
            const uint8_t* halves = take((count * 2 + 3) & ~size_t(3));
            for (size_t i = 0; i < count; ++i) {
                uint16_t h;
                std::memcpy(&h, halves + i * 2, 2);
                values[i] = halfToFloat(h);
            }
        } else if (tag == 0) {
            std::memcpy(values.data(), take(count * 4), count * 4);
        } else {
            throw std::runtime_error(path_.string() + ": unsupported weight storage (quantised models are not supported)");
        }
        return values;
    }

    // Untagged FP32 values.
    std::vector<float> raw(size_t count) {
        std::vector<float> values(count);
        std::memcpy(values.data(), take(count * 4), count * 4);
        return values;
    }

    bool finished() const { return offset_ == data_.size(); }

private:
    uint32_t word() {
        uint32_t value;
        std::memcpy(&value, take(4), 4);
        return value;
    }

    const uint8_t* take(size_t bytes) {
        if (offset_ + bytes > data_.size()) throw std::runtime_error(path_.string() + " ends early");
        const uint8_t* result = data_.data() + offset_;
        offset_ += bytes;
        return result;
    }

    std::filesystem::path path_;
    std::vector<uint8_t> data_;
    size_t offset_ = 0;
};

Conv readConv(const LayerSpec& spec, WeightReader& reader, const char* expectedType, uint32_t kernel, uint32_t stride,
              uint32_t inputs, uint32_t outputs) {
    Conv conv;
    conv.outputs = uint32_t(spec.integer(0, 0));
    conv.kernel = uint32_t(spec.integer(1, 0));
    conv.stride = uint32_t(spec.integer(3, 1));
    const auto weightCount = size_t(spec.integer(6, 0));
    const bool shapeOk = spec.type == expectedType && conv.kernel == kernel && conv.stride == stride &&
                         spec.integer(4, 0) == 1 && spec.integer(5, 0) == 1 && conv.outputs == outputs &&
                         weightCount == size_t(outputs) * inputs * kernel * kernel;
    if (!shapeOk) throw std::runtime_error("flownet.param is not the RIFE 4.6 graph");
    conv.inputs = inputs;
    conv.weights = reader.tagged(weightCount);
    conv.bias = reader.raw(conv.outputs);
    return conv;
}

} // namespace

Model loadModel(const std::filesystem::path& directory, bool half) {
    const auto layers = weightedLayers(directory / "flownet.param");
    if (layers.size() != 4 * 11) throw std::runtime_error("flownet.param is not the RIFE 4.6 graph");
    WeightReader reader(directory / "flownet.bin");
    constexpr std::array<uint32_t, 4> widths{192, 128, 96, 64}, scales{8, 4, 2, 1};
    Model model;
    model.half = half;
    size_t index = 0;
    for (size_t b = 0; b < 4; ++b) {
        Block& block = model.blocks[b];
        const uint32_t c = widths[b], inputs = b == 0 ? Model::kFirstInputs : Model::kLaterInputs;
        block.scale = scales[b];
        block.down0 = readConv(layers[index++], reader, "Convolution", 3, 2, inputs, c / 2);
        block.down1 = readConv(layers[index++], reader, "Convolution", 3, 2, c / 2, c);
        for (auto& residual : block.residual) residual = readConv(layers[index++], reader, "Convolution", 3, 1, c, c);
        block.deconv = readConv(layers[index++], reader, "Deconvolution", 4, 2, c, 24);
    }
    if (!reader.finished()) throw std::runtime_error("flownet.bin has unexpected trailing data");
    return model;
}

bool halfStorage(const std::string& bits, bool nativeHalf) {
    const char* const variable = bits == "auto" ? std::getenv("FRAMALEON_RIFE_BITS") : nullptr;
    const std::string wanted = variable && *variable ? variable : bits;
    if (wanted == "auto") return nativeHalf;
    if (wanted != "16" && wanted != "32") throw std::invalid_argument("RIFE's bits must be auto, 16 or 32");
    return wanted == "16";
}

} // namespace framaleon::rife
