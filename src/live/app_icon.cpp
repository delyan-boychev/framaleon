// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/app_icon.h"

#include <SDL3/SDL.h>

#ifndef _WIN32
extern "C" {
#include <libavcodec/avcodec.h>
}

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <memory>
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
    const auto freeCodec = [](AVCodecContext* codec) { avcodec_free_context(&codec); };
    const auto freePacket = [](AVPacket* packet) { av_packet_free(&packet); };
    const auto freeFrame = [](AVFrame* frame) { av_frame_free(&frame); };
    const std::unique_ptr<AVCodecContext, decltype(freeCodec)> codec(decoder ? avcodec_alloc_context3(decoder) : nullptr);
    const std::unique_ptr<AVPacket, decltype(freePacket)> packet(av_packet_alloc());
    const std::unique_ptr<AVFrame, decltype(freeFrame)> picture(av_frame_alloc());
    if (!codec || !packet || !picture || avcodec_open2(codec.get(), decoder, nullptr) < 0 ||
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
