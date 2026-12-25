// SPDX-License-Identifier: GPL-3.0-or-later
#include "post/upscaler.h"

#include "nis/NIS_Config.h"
#ifdef __APPLE__
#include "post/metalfx.h"
#endif

#include <array>
#include <cstddef>
#include <stdexcept>

namespace framaleon {

namespace {
// NISConfig is padded to 256 bytes, more than push constants hold.
constexpr uint32_t kNisParamBytes = uint32_t(offsetof(NISConfig, reserved1) + sizeof(float));
static_assert(kNisParamBytes <= Kernel::kMaxParams);
constexpr uint32_t kNisBlockWidth = 32, kNisBlockHeight = 24;   // NIS_BLOCK_WIDTH / NIS_BLOCK_HEIGHT
} // namespace

Upscaler::Upscaler(VkContext& context, const std::string& shaderDirectory, UpscaleFilter filter, float nisSharpness,
                   uint32_t inWidth, uint32_t inHeight, uint32_t outWidth, uint32_t outHeight)
    : context_(context), filter_(filter), outWidth_(outWidth), outHeight_(outHeight),
      output_(filter == UpscaleFilter::MetalFx ? Image::drawable(context, outWidth, outHeight)
                                               : Image(context, outWidth, outHeight, VK_FORMAT_R8G8B8A8_UNORM)) {
    if (outWidth <= inWidth || outWidth > 2 * inWidth || outHeight <= inHeight || outHeight > 2 * inHeight) {
        throw std::runtime_error("Upscaling needs a factor above 1x and at most 2x on both axes");
    }
    if (filter == UpscaleFilter::Lanczos) {
        widthScaled_ = Image(context, outWidth, inHeight, VK_FORMAT_R16G16B16A16_SFLOAT);
        lanczos_ = Kernel(context, shaderDirectory + "/post/lanczos.spv");
        return;
    }
    if (filter == UpscaleFilter::MetalFx) {
#ifdef __APPLE__
        metalFx_ = std::make_unique<MetalFx>(context, inWidth, inHeight, outWidth, outHeight);
        return;
#else
        throw std::runtime_error("MetalFX upscaling is only on macOS");
#endif
    }
    // NIS assumes an output of whole blocks.
    const uint32_t blocksWidth = groupsFor(outWidth, kNisBlockWidth) * kNisBlockWidth;
    const uint32_t blocksHeight = groupsFor(outHeight, kNisBlockHeight) * kNisBlockHeight;
    nisConfig_ = std::make_unique<NISConfig>();
    if (!NVScalerUpdateConfig(*nisConfig_, nisSharpness, 0, 0, inWidth, inHeight, inWidth, inHeight, 0, 0, outWidth,
                              outHeight, blocksWidth, blocksHeight, NISHDRMode::Linear)) {
        throw std::runtime_error("NIS does not support this scale factor");
    }
    coefficients_ = Image(context, kFilterSize / 4, kPhaseCount, VK_FORMAT_R32G32B32A32_SFLOAT);
    usmCoefficients_ = Image(context, kFilterSize / 4, kPhaseCount, VK_FORMAT_R32G32B32A32_SFLOAT);
    if (!context.uploadImage(*coefficients_, coef_scale, sizeof(coef_scale[0])) ||
        !context.uploadImage(*usmCoefficients_, coef_usm, sizeof(coef_usm[0]))) {
        throw std::runtime_error("Could not upload the NIS coefficients");
    }
    nis_ = Kernel(context, shaderDirectory + "/post/nis_upscale.spv");
}

Upscaler::~Upscaler() = default;

std::vector<uint64_t> Upscaler::takeEnds() {
#ifdef __APPLE__
    if (metalFx_) return metalFx_->takeEnds();
#endif
    return {};
}

const ImageRes& Upscaler::record(const ImageRes& input, const ImageRes* target) {
    const ImageRes& output = target ? *target : *output_;
#ifdef __APPLE__
    if (metalFx_) {
        context_.computeBarrier();
        if (target) metalFx_->runToDisplay(input, output);
        else metalFx_->run(input, output);
        context_.computeBarrier();
        return output;
    }
#endif
    if (filter_ == UpscaleFilter::Lanczos) {
        const auto pass = [&](const ImageRes& from, const ImageRes& to, uint32_t axis) {
            const std::array<uint32_t, 1> params{axis};
            lanczos_.run({&from}, {&to}, params, groupsFor(to.width, 16), groupsFor(to.height, 16));
            context_.computeBarrier();
        };
        pass(input, *widthScaled_, 0);
        pass(*widthScaled_, output, 1);
        return output;
    }
    const ImageRes linearInput = srgbAlias(input);
    const ImageRes* sampled[] = {&linearInput, coefficients_.get(), usmCoefficients_.get()};
    const ImageRes* storage[] = {&output};
    nis_.run(sampled, 3, storage, 1, nisConfig_.get(), kNisParamBytes, groupsFor(outWidth_, kNisBlockWidth),
             groupsFor(outHeight_, kNisBlockHeight));
    context_.computeBarrier();
    return output;
}

} // namespace framaleon
