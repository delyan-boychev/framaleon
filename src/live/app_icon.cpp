// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/app_icon.h"

#include "live/media_ptr.h"

#include <SDL3/SDL.h>

#ifndef _WIN32
extern "C" {
#include <libavcodec/avcodec.h>
}

#include <algorithm>
#include <cstdint>
#include <iterator>
#endif

namespace framaleon::live {

#ifdef _WIN32

void setAppIcon(SDL_Window*) {}

#else

namespace {
constexpr uint8_t kPng[] = {
#include "icon.inc"
};
} // namespace

void setAppIcon(SDL_Window* window) {
    // Without the icon everything else still works, so a failure is not worth a message.
    const AVCodec* const decoder = avcodec_find_decoder(AV_CODEC_ID_PNG);
    const MediaPtr<AVCodecContext> codec(decoder ? avcodec_alloc_context3(decoder) : nullptr);
    const MediaPtr<AVPacket> packet = newPacket();
    const MediaPtr<AVFrame> picture = newFrame();
    if (!codec || avcodec_open2(codec.get(), decoder, nullptr) < 0 ||
        av_new_packet(packet.get(), int(std::size(kPng))) < 0) {
        return;
    }
    std::copy(std::begin(kPng), std::end(kPng), packet->data);
    if (avcodec_send_packet(codec.get(), packet.get()) < 0 || avcodec_send_packet(codec.get(), nullptr) < 0 ||
        avcodec_receive_frame(codec.get(), picture.get()) < 0 || picture->format != AV_PIX_FMT_RGBA) {
        return;
    }
    SDL_Surface* const icon = SDL_CreateSurfaceFrom(picture->width, picture->height, SDL_PIXELFORMAT_RGBA32,
                                                    picture->data[0], picture->linesize[0]);
    if (icon) SDL_SetWindowIcon(window, icon);
    SDL_DestroySurface(icon);
}

#endif

} // namespace framaleon::live
