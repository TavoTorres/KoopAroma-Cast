#include "media_player.hpp"
#include "config.hpp"

#include <SDL2/SDL.h>

extern "C" {
#include <libavcodec/avcodec.h>
#if __has_include(<libavcodec/bsf.h>)
#include <libavcodec/bsf.h>
#endif
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libavutil/version.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

namespace aromacast {

namespace {

struct DecodeThreadArgs {
  MediaPlayer* self;
  std::string url;
};

int ffmpegInterruptCallback(void* opaque) {
  auto* running = static_cast<std::atomic<bool>*>(opaque);
  return (running && !running->load()) ? 1 : 0;
}

std::once_flag gAvNetInitOnce;
std::once_flag gYuvLutOnce;

// Tablas BT.601 en punto fijo sin saltos ni flotantes para convertir NV12/YUV420P -> RGB565/RGBA32
// a maxima velocidad en el CPU PowerPC Espresso de Wii U (50% menos ancho de banda GX2 en RGB565).
int32_t gYTab[256];
int32_t gVtoR[256];
int32_t gUtoG[256];
int32_t gVtoG[256];
int32_t gUtoB[256];
uint16_t gClipR5[1024];
uint16_t gClipG6[1024];
uint16_t gClipB5[1024];
uint8_t gClip8[1024];

void initYuvLut() {
  for (int i = 0; i < 256; ++i) {
    gYTab[i] = ((298 * (i - 16) + 128) >> 8) + 384;
    const int d = i - 128;
    gVtoR[i] = (409 * d) >> 8;
    gUtoG[i] = (-100 * d) >> 8;
    gVtoG[i] = (-208 * d) >> 8;
    gUtoB[i] = (516 * d) >> 8;
  }
  for (int i = 0; i < 1024; ++i) {
    const int v = std::clamp(i - 384, 0, 255);
    gClip8[i] = static_cast<uint8_t>(v);
    gClipR5[i] = static_cast<uint16_t>((v & 0xF8) << 8);
    gClipG6[i] = static_cast<uint16_t>((v & 0xFC) << 3);
    gClipB5[i] = static_cast<uint16_t>(v >> 3);
  }
}

void convertNv12ToRgb565(
    const uint8_t* __restrict yBase,
    int yStride,
    const uint8_t* __restrict uvBase,
    int uvStride,
    int srcW,
    int srcH,
    bool forceHalfScale,
    YuvFrameSnapshot& dstFrame) {
  std::call_once(gYuvLutOnce, initYuvLut);
  const bool halfScale = forceHalfScale || (srcW > 1280 || srcH > 720);
  const int dstW = halfScale ? (srcW / 2) : srcW;
  const int dstH = halfScale ? (srcH / 2) : srcH;

  dstFrame.width = dstW;
  dstFrame.height = dstH;
  dstFrame.format = VideoPixelFormat::Rgb565;
  dstFrame.yPlane.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 2);
  auto* __restrict dst = reinterpret_cast<uint16_t*>(dstFrame.yPlane.data());
  const int32_t* __restrict yTab = gYTab;
  const uint16_t* __restrict r5 = gClipR5;
  const uint16_t* __restrict g6 = gClipG6;
  const uint16_t* __restrict b5 = gClipB5;

  if (halfScale) {
    for (int row = 0; row < dstH; ++row) {
      const uint8_t* __restrict yRow = yBase + (row * 2) * yStride;
      const uint8_t* __restrict uvRow = uvBase + row * uvStride;
      uint16_t* __restrict out = dst + static_cast<size_t>(row) * dstW;
      for (int col = 0; col < dstW; ++col) {
        const int u = uvRow[col * 2];
        const int v = uvRow[col * 2 + 1];
        const int y = yTab[yRow[col * 2]];
        out[col] = r5[y + gVtoR[v]] | g6[y + gUtoG[u] + gVtoG[v]] | b5[y + gUtoB[u]];
      }
    }
  } else {
    for (int row = 0; row < srcH; row += 2) {
      const uint8_t* __restrict yRow0 = yBase + row * yStride;
      const uint8_t* __restrict yRow1 = yRow0 + yStride;
      const uint8_t* __restrict uvRow = uvBase + (row >> 1) * uvStride;
      uint16_t* __restrict out0 = dst + static_cast<size_t>(row) * dstW;
      uint16_t* __restrict out1 = out0 + dstW;
      for (int col = 0; col < srcW; col += 2) {
        const int u = uvRow[col];
        const int v = uvRow[col + 1];
        const int vr = gVtoR[v];
        const int gOff = gUtoG[u] + gVtoG[v];
        const int ub = gUtoB[u];

        const int y00 = yTab[yRow0[col]];
        const int y01 = yTab[yRow0[col + 1]];
        const int y10 = yTab[yRow1[col]];
        const int y11 = yTab[yRow1[col + 1]];

        out0[col]     = r5[y00 + vr] | g6[y00 + gOff] | b5[y00 + ub];
        out0[col + 1] = r5[y01 + vr] | g6[y01 + gOff] | b5[y01 + ub];
        out1[col]     = r5[y10 + vr] | g6[y10 + gOff] | b5[y10 + ub];
        out1[col + 1] = r5[y11 + vr] | g6[y11 + gOff] | b5[y11 + ub];
      }
    }
  }
}

void convertYuv420pToRgb565(
    const uint8_t* __restrict yBase,
    int yStride,
    const uint8_t* __restrict uBase,
    int uStride,
    const uint8_t* __restrict vBase,
    int vStride,
    int srcW,
    int srcH,
    bool forceHalfScale,
    YuvFrameSnapshot& dstFrame) {
  std::call_once(gYuvLutOnce, initYuvLut);
  const bool halfScale = forceHalfScale || (srcW > 1280 || srcH > 720);
  const int dstW = halfScale ? (srcW / 2) : srcW;
  const int dstH = halfScale ? (srcH / 2) : srcH;

  dstFrame.width = dstW;
  dstFrame.height = dstH;
  dstFrame.format = VideoPixelFormat::Rgb565;
  dstFrame.yPlane.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 2);
  auto* __restrict dst = reinterpret_cast<uint16_t*>(dstFrame.yPlane.data());
  const int32_t* __restrict yTab = gYTab;
  const uint16_t* __restrict r5 = gClipR5;
  const uint16_t* __restrict g6 = gClipG6;
  const uint16_t* __restrict b5 = gClipB5;

  if (halfScale) {
    for (int row = 0; row < dstH; ++row) {
      const uint8_t* __restrict yRow = yBase + (row * 2) * yStride;
      const uint8_t* __restrict uRow = uBase + row * uStride;
      const uint8_t* __restrict vRow = vBase + row * vStride;
      uint16_t* __restrict out = dst + static_cast<size_t>(row) * dstW;
      for (int col = 0; col < dstW; ++col) {
        const int u = uRow[col];
        const int v = vRow[col];
        const int y = yTab[yRow[col * 2]];
        out[col] = r5[y + gVtoR[v]] | g6[y + gUtoG[u] + gVtoG[v]] | b5[y + gUtoB[u]];
      }
    }
  } else {
    for (int row = 0; row < srcH; row += 2) {
      const uint8_t* __restrict yRow0 = yBase + row * yStride;
      const uint8_t* __restrict yRow1 = yRow0 + yStride;
      const uint8_t* __restrict uRow = uBase + (row >> 1) * uStride;
      const uint8_t* __restrict vRow = vBase + (row >> 1) * vStride;
      uint16_t* __restrict out0 = dst + static_cast<size_t>(row) * dstW;
      uint16_t* __restrict out1 = out0 + dstW;
      for (int col = 0; col < srcW; col += 2) {
        const int halfCol = col >> 1;
        const int u = uRow[halfCol];
        const int v = vRow[halfCol];
        const int vr = gVtoR[v];
        const int gOff = gUtoG[u] + gVtoG[v];
        const int ub = gUtoB[u];

        const int y00 = yTab[yRow0[col]];
        const int y01 = yTab[yRow0[col + 1]];
        const int y10 = yTab[yRow1[col]];
        const int y11 = yTab[yRow1[col + 1]];

        out0[col]     = r5[y00 + vr] | g6[y00 + gOff] | b5[y00 + ub];
        out0[col + 1] = r5[y01 + vr] | g6[y01 + gOff] | b5[y01 + ub];
        out1[col]     = r5[y10 + vr] | g6[y10 + gOff] | b5[y10 + ub];
        out1[col + 1] = r5[y11 + vr] | g6[y11 + gOff] | b5[y11 + ub];
      }
    }
  }
}

void convertNv12ToRgba32(
    const uint8_t* __restrict yBase,
    int yStride,
    const uint8_t* __restrict uvBase,
    int uvStride,
    int srcW,
    int srcH,
    bool forceHalfScale,
    YuvFrameSnapshot& dstFrame) {
  std::call_once(gYuvLutOnce, initYuvLut);
  const bool halfScale = forceHalfScale || (srcW > 960 || srcH > 540);
  const int dstW = halfScale ? (srcW / 2) : srcW;
  const int dstH = halfScale ? (srcH / 2) : srcH;

  dstFrame.width = dstW;
  dstFrame.height = dstH;
  dstFrame.format = VideoPixelFormat::Rgba32;
  dstFrame.yPlane.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4);
  uint8_t* __restrict dst = dstFrame.yPlane.data();
  const int32_t* __restrict yTab = gYTab;
  const uint8_t* __restrict c8 = gClip8;

  if (halfScale) {
    for (int row = 0; row < dstH; ++row) {
      const uint8_t* __restrict yRow = yBase + (row * 2) * yStride;
      const uint8_t* __restrict uvRow = uvBase + row * uvStride;
      uint8_t* __restrict out = dst + static_cast<size_t>(row) * dstW * 4;
      for (int col = 0; col < dstW; ++col) {
        const int u = uvRow[col * 2];
        const int v = uvRow[col * 2 + 1];
        const int y = yTab[yRow[col * 2]];
        out[col * 4 + 0] = c8[y + gVtoR[v]];
        out[col * 4 + 1] = c8[y + gUtoG[u] + gVtoG[v]];
        out[col * 4 + 2] = c8[y + gUtoB[u]];
        out[col * 4 + 3] = 255;
      }
    }
  } else {
    for (int row = 0; row < srcH; row += 2) {
      const uint8_t* __restrict yRow0 = yBase + row * yStride;
      const uint8_t* __restrict yRow1 = yRow0 + yStride;
      const uint8_t* __restrict uvRow = uvBase + (row >> 1) * uvStride;
      uint8_t* __restrict out0 = dst + static_cast<size_t>(row) * dstW * 4;
      uint8_t* __restrict out1 = out0 + static_cast<size_t>(dstW) * 4;
      for (int col = 0; col < srcW; col += 2) {
        const int u = uvRow[col];
        const int v = uvRow[col + 1];
        const int vr = gVtoR[v];
        const int gOff = gUtoG[u] + gVtoG[v];
        const int ub = gUtoB[u];
        const int o = col * 4;

        const int y00 = yTab[yRow0[col]];
        const int y01 = yTab[yRow0[col + 1]];
        const int y10 = yTab[yRow1[col]];
        const int y11 = yTab[yRow1[col + 1]];

        out0[o + 0] = c8[y00 + vr]; out0[o + 1] = c8[y00 + gOff]; out0[o + 2] = c8[y00 + ub]; out0[o + 3] = 255;
        out0[o + 4] = c8[y01 + vr]; out0[o + 5] = c8[y01 + gOff]; out0[o + 6] = c8[y01 + ub]; out0[o + 7] = 255;
        out1[o + 0] = c8[y10 + vr]; out1[o + 1] = c8[y10 + gOff]; out1[o + 2] = c8[y10 + ub]; out1[o + 3] = 255;
        out1[o + 4] = c8[y11 + vr]; out1[o + 5] = c8[y11 + gOff]; out1[o + 6] = c8[y11 + ub]; out1[o + 7] = 255;
      }
    }
  }
}

void convertYuv420pToRgba32(
    const uint8_t* __restrict yBase,
    int yStride,
    const uint8_t* __restrict uBase,
    int uStride,
    const uint8_t* __restrict vBase,
    int vStride,
    int srcW,
    int srcH,
    bool forceHalfScale,
    YuvFrameSnapshot& dstFrame) {
  std::call_once(gYuvLutOnce, initYuvLut);
  const bool halfScale = forceHalfScale || (srcW > 960 || srcH > 540);
  const int dstW = halfScale ? (srcW / 2) : srcW;
  const int dstH = halfScale ? (srcH / 2) : srcH;

  dstFrame.width = dstW;
  dstFrame.height = dstH;
  dstFrame.format = VideoPixelFormat::Rgba32;
  dstFrame.yPlane.resize(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4);
  uint8_t* __restrict dst = dstFrame.yPlane.data();
  const int32_t* __restrict yTab = gYTab;
  const uint8_t* __restrict c8 = gClip8;

  if (halfScale) {
    for (int row = 0; row < dstH; ++row) {
      const uint8_t* __restrict yRow = yBase + (row * 2) * yStride;
      const uint8_t* __restrict uRow = uBase + row * uStride;
      const uint8_t* __restrict vRow = vBase + row * vStride;
      uint8_t* __restrict out = dst + static_cast<size_t>(row) * dstW * 4;
      for (int col = 0; col < dstW; ++col) {
        const int u = uRow[col];
        const int v = vRow[col];
        const int y = yTab[yRow[col * 2]];
        out[col * 4 + 0] = c8[y + gVtoR[v]];
        out[col * 4 + 1] = c8[y + gUtoG[u] + gVtoG[v]];
        out[col * 4 + 2] = c8[y + gUtoB[u]];
        out[col * 4 + 3] = 255;
      }
    }
  } else {
    for (int row = 0; row < srcH; row += 2) {
      const uint8_t* __restrict yRow0 = yBase + row * yStride;
      const uint8_t* __restrict yRow1 = yRow0 + yStride;
      const uint8_t* __restrict uRow = uBase + (row >> 1) * uStride;
      const uint8_t* __restrict vRow = vBase + (row >> 1) * vStride;
      uint8_t* __restrict out0 = dst + static_cast<size_t>(row) * dstW * 4;
      uint8_t* __restrict out1 = out0 + static_cast<size_t>(dstW) * 4;
      for (int col = 0; col < srcW; col += 2) {
        const int halfCol = col >> 1;
        const int u = uRow[halfCol];
        const int v = vRow[halfCol];
        const int vr = gVtoR[v];
        const int gOff = gUtoG[u] + gVtoG[v];
        const int ub = gUtoB[u];
        const int o = col * 4;

        const int y00 = yTab[yRow0[col]];
        const int y01 = yTab[yRow0[col + 1]];
        const int y10 = yTab[yRow1[col]];
        const int y11 = yTab[yRow1[col + 1]];

        out0[o + 0] = c8[y00 + vr]; out0[o + 1] = c8[y00 + gOff]; out0[o + 2] = c8[y00 + ub]; out0[o + 3] = 255;
        out0[o + 4] = c8[y01 + vr]; out0[o + 5] = c8[y01 + gOff]; out0[o + 6] = c8[y01 + ub]; out0[o + 7] = 255;
        out1[o + 0] = c8[y10 + vr]; out1[o + 1] = c8[y10 + gOff]; out1[o + 2] = c8[y10 + ub]; out1[o + 3] = 255;
        out1[o + 4] = c8[y11 + vr]; out1[o + 5] = c8[y11 + gOff]; out1[o + 6] = c8[y11 + ub]; out1[o + 7] = 255;
      }
    }
  }
}

}  // namespace

MediaPlayer::~MediaPlayer() {
  shutdown();
}

void MediaPlayer::setRendererCapabilities(bool supportsNv12, bool supportsIyuv, bool supportsRgb565) {
  supportsNv12_.store(supportsNv12);
  supportsIyuv_.store(supportsIyuv);
  supportsRgb565_.store(supportsRgb565);
}

bool MediaPlayer::initAudio() {
  std::lock_guard<std::mutex> lock(audioMutex_);
  if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
      return false;
    }
  }

  SDL_AudioSpec desired{};
  desired.freq = 48000;
  desired.format = AUDIO_S16SYS;
  desired.channels = 2;
  desired.samples = 1024;

  SDL_AudioSpec obtained{};
  audioDeviceId_ = SDL_OpenAudioDevice(
      nullptr, 0, &desired, &obtained, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
  if (audioDeviceId_ != 0) {
    audioSampleRate_ = (obtained.freq > 0) ? obtained.freq : 48000;
    SDL_PauseAudioDevice(audioDeviceId_, 0);
    return true;
  }
  return false;
}

void MediaPlayer::shutdown() {
  stop();
  std::lock_guard<std::mutex> lock(audioMutex_);
  if (audioDeviceId_ != 0) {
    SDL_CloseAudioDevice(audioDeviceId_);
    audioDeviceId_ = 0;
  }
}

void* MediaPlayer::decodeThreadEntry(void* arg) {
  auto* args = static_cast<DecodeThreadArgs*>(arg);
  MediaPlayer* self = args->self;
  std::string url = std::move(args->url);
  delete args;
  self->decodeLoop(std::move(url));
  return nullptr;
}

void MediaPlayer::openAndPlay(const std::string& url) {
  stop();
  if (url.empty()) return;

  {
    std::lock_guard<std::mutex> lock(metricsMutex_);
    metrics_.active = true;
    metrics_.paused = false;
    metrics_.hasVideo = false;
    metrics_.hasAudio = false;
    metrics_.turboScale = turboScale_.load();
    metrics_.videoWidth = 0;
    metrics_.videoHeight = 0;
    metrics_.fps = 0;
    metrics_.elapsedSec = 0.0;
    metrics_.durationSec = 0.0;
    metrics_.decoderName.clear();
    metrics_.currentUrl = url;
    metrics_.statusText = "Conectando stream...";
  }

  pendingSeekMs_.store(-1);
  paused_.store(false);
  running_.store(true);
  {
    std::lock_guard<std::mutex> lock(audioMutex_);
    if (audioDeviceId_ != 0) {
      SDL_ClearQueuedAudio(audioDeviceId_);
      SDL_PauseAudioDevice(audioDeviceId_, 0);
    }
  }

  // En Wii U (Cafe OS / WUT) std::thread usa una pila chica y FFmpeg puede desbordarla;
  // creamos el hilo con pthread y pila dedicada de 1 MB para evitar congelamientos/crashes.
  auto* args = new DecodeThreadArgs{this, url};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 1024 * 1024);
  if (pthread_create(&worker_, &attr, &MediaPlayer::decodeThreadEntry, args) == 0) {
    workerStarted_ = true;
  } else {
    delete args;
    running_.store(false);
    std::lock_guard<std::mutex> lock(metricsMutex_);
    metrics_.active = false;
    metrics_.statusText = "Error iniciando hilo de video";
  }
  pthread_attr_destroy(&attr);
}

void MediaPlayer::seekTo(double targetSec) {
  if (!running_.load()) return;
  const double clamped = std::max(0.0, targetSec);
  pendingSeekMs_.store(static_cast<int32_t>(clamped * 1000.0));
}

void MediaPlayer::toggleTurboScale() {
  bool next = !turboScale_.load();
  turboScale_.store(next);
  std::lock_guard<std::mutex> lock(metricsMutex_);
  metrics_.turboScale = next;
}

void MediaPlayer::setPaused(bool paused) {
  paused_.store(paused);
  {
    std::lock_guard<std::mutex> lock(audioMutex_);
    if (audioDeviceId_ != 0) {
      SDL_PauseAudioDevice(audioDeviceId_, paused ? 1 : 0);
    }
  }
  std::lock_guard<std::mutex> lock(metricsMutex_);
  metrics_.paused = paused;
}

void MediaPlayer::setVolume(int percent, bool muted) {
  volume_.store(std::clamp(percent, 0, 100));
  muted_.store(muted);
}

void MediaPlayer::stop() {
  running_.store(false);
  paused_.store(false);
  {
    std::lock_guard<std::mutex> lock(audioMutex_);
    if (audioDeviceId_ != 0) {
      SDL_ClearQueuedAudio(audioDeviceId_);
    }
  }
  if (workerStarted_) {
    pthread_join(worker_, nullptr);
    workerStarted_ = false;
  }
  {
    std::lock_guard<std::mutex> lock(metricsMutex_);
    metrics_.active = false;
    metrics_.paused = false;
    metrics_.hasVideo = false;
    metrics_.hasAudio = false;
    metrics_.statusText = "En espera DLNA";
  }
}

bool MediaPlayer::popLatestYuvFrame(YuvFrameSnapshot& outFrame, uint64_t lastSeenSeq) {
  std::lock_guard<std::mutex> lock(frameMutex_);
  if (latestFrame_.sequence == 0 || latestFrame_.sequence == lastSeenSeq) {
    return false;
  }
  outFrame.width = latestFrame_.width;
  outFrame.height = latestFrame_.height;
  outFrame.format = latestFrame_.format;
  outFrame.sequence = latestFrame_.sequence;
  outFrame.yPlane.swap(latestFrame_.yPlane);
  outFrame.uPlane.swap(latestFrame_.uPlane);
  outFrame.vPlane.swap(latestFrame_.vPlane);
  return true;
}

PlaybackMetrics MediaPlayer::getMetrics() {
  std::lock_guard<std::mutex> lock(metricsMutex_);
  return metrics_;
}

void MediaPlayer::decodeLoop(std::string url) {
  std::call_once(gAvNetInitOnce, []() { avformat_network_init(); });

  AVFormatContext* fmtCtx = avformat_alloc_context();
  if (!fmtCtx) {
    std::lock_guard<std::mutex> lock(metricsMutex_);
    metrics_.active = false;
    metrics_.statusText = "Sin memoria para stream";
    return;
  }
  const bool isRawLiveUrl = (url.rfind("tcp://", 0) == 0);
  fmtCtx->interrupt_callback.callback = ffmpegInterruptCallback;
  fmtCtx->interrupt_callback.opaque = &running_;
  if (isRawLiveUrl) {
    fmtCtx->flags |= AVFMT_FLAG_NOBUFFER;
    fmtCtx->probesize = 131072;
    fmtCtx->max_analyze_duration = 300000;
  } else {
    // Para DLNA HTTP/HLS (MP4/MKV), dar buen buffer y probesize evita micro-cortes Wi-Fi
    // y garantiza que FFmpeg detecte correctamente la pista de video.
    fmtCtx->probesize = 2 * 1024 * 1024;
    fmtCtx->max_analyze_duration = 2500000;
  }

  AVDictionary* opts = nullptr;
  av_dict_set(&opts, "reconnect", "1", 0);
  av_dict_set(&opts, "reconnect_streamed", "1", 0);
  av_dict_set(&opts, "reconnect_delay_max", "5", 0);
  av_dict_set(&opts, "rw_timeout", "15000000", 0);
  if (isRawLiveUrl) {
    av_dict_set(&opts, "fflags", "nobuffer", 0);
  }

  if (avformat_open_input(&fmtCtx, url.c_str(), nullptr, &opts) != 0) {
    av_dict_free(&opts);
    std::lock_guard<std::mutex> lock(metricsMutex_);
    metrics_.active = false;
    metrics_.statusText = "Error al abrir URL DLNA";
    return;
  }
  av_dict_free(&opts);

  if (!running_.load() || avformat_find_stream_info(fmtCtx, nullptr) < 0) {
    avformat_close_input(&fmtCtx);
    std::lock_guard<std::mutex> lock(metricsMutex_);
    metrics_.active = false;
    metrics_.statusText = "Stream sin pistas validas";
    return;
  }

  int videoIdx = av_find_best_stream(fmtCtx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
  int audioIdx = av_find_best_stream(fmtCtx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);

  AVCodecContext* vCtx = nullptr;
  AVCodecContext* aCtx = nullptr;
  AVBSFContext* bsfCtx = nullptr;
  SwsContext* swsCtx = nullptr;
  SwrContext* swrCtx = nullptr;
  bool usingHwH264 = false;

  auto tryOpenVideo = [&](const AVCodec* codec, const AVCodecParameters* par) -> AVCodecContext* {
    if (!codec || !par) return nullptr;
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return nullptr;
    if (avcodec_parameters_to_context(ctx, par) < 0) {
      avcodec_free_context(&ctx);
      return nullptr;
    }
    if (isRawLiveUrl) {
      ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    }
    ctx->flags2 |= AV_CODEC_FLAG2_FAST;
    ctx->thread_count = 1;  // 1 hilo evita bloqueos/desbordes de pila en WUT
    if (avcodec_open2(ctx, codec, nullptr) < 0) {
      avcodec_free_context(&ctx);
      return nullptr;
    }
    return ctx;
  };

  if (videoIdx >= 0) {
    AVCodecParameters* vpar = fmtCtx->streams[videoIdx]->codecpar;
    const AVCodec* vcodec = nullptr;

    // Usar h264_wiiu (hardware h264.rpl) solo para H.264 8-bit <= 1080p
    if (vpar->codec_id == AV_CODEC_ID_H264 &&
        vpar->width > 0 && vpar->width <= 1920 &&
        vpar->height > 0 && vpar->height <= 1080 &&
        vpar->profile != FF_PROFILE_H264_HIGH_10 &&
        vpar->profile != FF_PROFILE_H264_HIGH_10_INTRA) {
      vcodec = avcodec_find_decoder_by_name("h264_wiiu");
      usingHwH264 = (vcodec != nullptr);
    }

    // Convertir MP4/MKV AVCC a Annex-B para el decodificador hardware de Wii U
    if (usingHwH264 && vpar->extradata_size >= 7 && vpar->extradata[0] == 1) {
      const AVBitStreamFilter* bsf = av_bsf_get_by_name("h264_mp4toannexb");
      if (bsf && av_bsf_alloc(bsf, &bsfCtx) == 0) {
        if (avcodec_parameters_copy(bsfCtx->par_in, vpar) < 0 || av_bsf_init(bsfCtx) < 0) {
          av_bsf_free(&bsfCtx);
        }
      }
    }

    if (usingHwH264) {
      vCtx = tryOpenVideo(vcodec, bsfCtx ? bsfCtx->par_out : vpar);
    }
    if (!vCtx) {
      usingHwH264 = false;
      if (bsfCtx) av_bsf_free(&bsfCtx);
      const AVCodec* swCodec = avcodec_find_decoder(vpar->codec_id);
      vCtx = tryOpenVideo(swCodec, vpar);
    }
  }

  if (audioIdx >= 0) {
    AVCodecParameters* apar = fmtCtx->streams[audioIdx]->codecpar;
    const AVCodec* acodec = avcodec_find_decoder(apar->codec_id);
    if (acodec) {
      aCtx = avcodec_alloc_context3(acodec);
      if (aCtx && avcodec_parameters_to_context(aCtx, apar) >= 0) {
        aCtx->thread_count = 1;
        if (avcodec_open2(aCtx, acodec, nullptr) == 0 && aCtx->sample_rate > 0) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
          AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
          swr_alloc_set_opts2(
              &swrCtx,
              &outLayout,
              AV_SAMPLE_FMT_S16,
              audioSampleRate_,
              &aCtx->ch_layout,
              aCtx->sample_fmt,
              aCtx->sample_rate,
              0,
              nullptr);
#else
          uint64_t inLayout = aCtx->channel_layout
                                  ? aCtx->channel_layout
                                  : static_cast<uint64_t>(av_get_default_channel_layout(
                                        aCtx->channels > 0 ? aCtx->channels : 2));
          swrCtx = swr_alloc_set_opts(
              nullptr,
              AV_CH_LAYOUT_STEREO,
              AV_SAMPLE_FMT_S16,
              audioSampleRate_,
              static_cast<int64_t>(inLayout),
              aCtx->sample_fmt,
              aCtx->sample_rate,
              0,
              nullptr);
#endif
          if (swrCtx && swr_init(swrCtx) < 0) {
            swr_free(&swrCtx);
          }
        } else {
          avcodec_free_context(&aCtx);
        }
      } else {
        avcodec_free_context(&aCtx);
      }
    }
  }

  {
    std::lock_guard<std::mutex> lock(metricsMutex_);
    metrics_.hasVideo = (vCtx != nullptr);
    metrics_.hasAudio = (aCtx != nullptr);
    metrics_.decoderName = (vCtx && vCtx->codec && vCtx->codec->name)
                               ? vCtx->codec->name
                               : (aCtx ? "audio" : "none");
    metrics_.durationSec = (fmtCtx->duration > 0)
                               ? static_cast<double>(fmtCtx->duration) / AV_TIME_BASE
                               : 0.0;
    if (vCtx) {
      metrics_.statusText = "Reproduciendo video";
    } else if (videoIdx >= 0 && aCtx) {
      metrics_.statusText = "Codec de video no soportado (solo audio)";
    } else {
      metrics_.statusText = "Reproduciendo audio";
    }
  }

  const bool isLiveStream =
      (isRawLiveUrl ||
       fmtCtx->duration <= 0 ||
       url.find(".m3u8") != std::string::npos ||
       url.find(".ts") != std::string::npos);

  AVPacket* pkt = av_packet_alloc();
  AVPacket* filteredPkt = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  AVFrame* convFrame = av_frame_alloc();

  const bool allowNv12 = supportsNv12_.load();
  const bool allowIyuv = supportsIyuv_.load();
  const bool allowRgb565 = supportsRgb565_.load();

  int scaledW = 0;
  int scaledH = 0;
  int swsSrcW = 0;
  int swsSrcH = 0;
  int swsSrcFmt = -1;
  AVPixelFormat swsDstFmt = AV_PIX_FMT_NONE;
  std::vector<uint8_t> convBuf;
  std::vector<int16_t> pcm;
  YuvFrameSnapshot stagingFrame;
  int64_t startWallUs = av_gettime_relative();
  int64_t fpsWindowUs = startWallUs;
  int fpsCounter = 0;
  double basePtsSec = -1.0;
  int consecutiveDrops = 0;
  int recentDrops = 0;
  bool autoHalfScale = false;
  int hwPacketsWithoutFrame = 0;
  uint64_t totalVideoFrames = 0;

  auto pushDecodedVideoFrame = [&]() {
    if (!frame->data[0] || frame->width < 2 || frame->height < 2) return;
    hwPacketsWithoutFrame = 0;
    totalVideoFrames += 1;

    // Sincronizar presentacion con PTS y descartar frames atrasados para evitar lag acumulado
    if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
      double ptsSec = static_cast<double>(frame->best_effort_timestamp) *
                      av_q2d(fmtCtx->streams[videoIdx]->time_base);
      if (basePtsSec < 0.0) {
        basePtsSec = ptsSec;
        startWallUs = av_gettime_relative();
      }
      double relPts = ptsSec - basePtsSec;
      double wallSec = static_cast<double>(av_gettime_relative() - startWallUs) / 1000000.0;
      double delay = relPts - wallSec;

      if (delay < -1.0) {
        basePtsSec = ptsSec;
        startWallUs = av_gettime_relative();
        consecutiveDrops = 0;
      } else if (delay < (isLiveStream ? -0.08 : -0.12) && consecutiveDrops < 3) {
        consecutiveDrops += 1;
        recentDrops += 1;
        if (!autoHalfScale && recentDrops >= 6) {
          autoHalfScale = true;
        }
        return;
      } else {
        consecutiveDrops = 0;
        const double maxWait = isLiveStream ? 0.12 : 0.45;
        if (delay > 0.004 && delay < maxWait) {
          std::this_thread::sleep_for(
              std::chrono::microseconds(static_cast<int64_t>(delay * 1000000.0)));
        }
      }

      std::lock_guard<std::mutex> lock(metricsMutex_);
      metrics_.elapsedSec = std::max(0.0, ptsSec);
    }

    const int srcW = frame->width & ~1;
    const int srcH = frame->height & ~1;
    if (srcW < 2 || srcH < 2) return;

    const bool useHalfScale = turboScale_.load() || autoHalfScale;
    const size_t ySize = static_cast<size_t>(srcW) * static_cast<size_t>(srcH);

    // 1. Ruta nativa GX2 NV12 (solo si el driver GX2 realmente lo declara en SDL_GetRendererInfo)
    if (allowNv12 && frame->format == AV_PIX_FMT_NV12 &&
        frame->data[1] && frame->linesize[0] >= srcW && frame->linesize[1] >= srcW) {
      const size_t uvSize = ySize / 2;
      stagingFrame.width = srcW;
      stagingFrame.height = srcH;
      stagingFrame.format = VideoPixelFormat::Nv12;
      stagingFrame.yPlane.resize(ySize);
      stagingFrame.uPlane.resize(uvSize);

      if (frame->linesize[0] == srcW) {
        std::memcpy(stagingFrame.yPlane.data(), frame->data[0], ySize);
      } else {
        for (int r = 0; r < srcH; ++r) {
          std::memcpy(
              stagingFrame.yPlane.data() + static_cast<size_t>(r) * srcW,
              frame->data[0] + r * frame->linesize[0],
              static_cast<size_t>(srcW));
        }
      }
      if (frame->linesize[1] == srcW) {
        std::memcpy(stagingFrame.uPlane.data(), frame->data[1], uvSize);
      } else {
        for (int r = 0; r < srcH / 2; ++r) {
          std::memcpy(
              stagingFrame.uPlane.data() + static_cast<size_t>(r) * srcW,
              frame->data[1] + r * frame->linesize[1],
              static_cast<size_t>(srcW));
        }
      }
    } else if (allowIyuv &&
               (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P) &&
               frame->data[1] && frame->data[2] &&
               frame->linesize[0] >= srcW &&
               frame->linesize[1] >= srcW / 2 &&
               frame->linesize[2] >= srcW / 2) {
      // 2. Ruta nativa GX2 YUV420P
      const size_t uvSize = ySize / 4;
      const int halfW = srcW / 2;
      stagingFrame.width = srcW;
      stagingFrame.height = srcH;
      stagingFrame.format = VideoPixelFormat::Yuv420p;
      stagingFrame.yPlane.resize(ySize);
      stagingFrame.uPlane.resize(uvSize);
      stagingFrame.vPlane.resize(uvSize);

      if (frame->linesize[0] == srcW) {
        std::memcpy(stagingFrame.yPlane.data(), frame->data[0], ySize);
      } else {
        for (int r = 0; r < srcH; ++r) {
          std::memcpy(
              stagingFrame.yPlane.data() + static_cast<size_t>(r) * srcW,
              frame->data[0] + r * frame->linesize[0],
              static_cast<size_t>(srcW));
        }
      }
      for (int r = 0; r < srcH / 2; ++r) {
        std::memcpy(
            stagingFrame.uPlane.data() + static_cast<size_t>(r) * halfW,
            frame->data[1] + r * frame->linesize[1],
            static_cast<size_t>(halfW));
        std::memcpy(
            stagingFrame.vPlane.data() + static_cast<size_t>(r) * halfW,
            frame->data[2] + r * frame->linesize[2],
            static_cast<size_t>(halfW));
      }
    } else if (allowRgb565 && frame->format == AV_PIX_FMT_NV12 &&
               frame->data[1] && frame->linesize[0] >= srcW && frame->linesize[1] >= srcW) {
      // 3. Conversor LUT entero NV12 -> RGB565 en hilo secundario (0% carga en hilo grafico)
      convertNv12ToRgb565(
          frame->data[0], frame->linesize[0],
          frame->data[1], frame->linesize[1],
          srcW, srcH, useHalfScale, stagingFrame);
    } else if (allowRgb565 &&
               (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P) &&
               frame->data[1] && frame->data[2] &&
               frame->linesize[0] >= srcW &&
               frame->linesize[1] >= srcW / 2 &&
               frame->linesize[2] >= srcW / 2) {
      // 4. Conversor LUT entero YUV420P -> RGB565
      convertYuv420pToRgb565(
          frame->data[0], frame->linesize[0],
          frame->data[1], frame->linesize[1],
          frame->data[2], frame->linesize[2],
          srcW, srcH, useHalfScale, stagingFrame);
    } else if (frame->format == AV_PIX_FMT_NV12 &&
               frame->data[1] && frame->linesize[0] >= srcW && frame->linesize[1] >= srcW) {
      // 5. Conversor LUT entero NV12 -> RGBA32 si GX2 no expuso RGB565
      convertNv12ToRgba32(
          frame->data[0], frame->linesize[0],
          frame->data[1], frame->linesize[1],
          srcW, srcH, useHalfScale, stagingFrame);
    } else if ((frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P) &&
               frame->data[1] && frame->data[2] &&
               frame->linesize[0] >= srcW &&
               frame->linesize[1] >= srcW / 2 &&
               frame->linesize[2] >= srcW / 2) {
      // 6. Conversor LUT entero YUV420P -> RGBA32
      convertYuv420pToRgba32(
          frame->data[0], frame->linesize[0],
          frame->data[1], frame->linesize[1],
          frame->data[2], frame->linesize[2],
          srcW, srcH, useHalfScale, stagingFrame);
    } else {
      // 7. Fallback universal sws_scale para otros formatos (YUV422P/YUV444P/MJPEG)
      const AVPixelFormat desiredDst =
          allowIyuv ? AV_PIX_FMT_YUV420P : (allowRgb565 ? AV_PIX_FMT_RGB565 : AV_PIX_FMT_RGBA);
      const int maxW = allowIyuv ? AppConfig::kOutputWidth : std::min(AppConfig::kOutputWidth, 960);
      const int maxH = allowIyuv ? AppConfig::kOutputHeight : std::min(AppConfig::kOutputHeight, 540);
      int targetW = std::min(srcW, maxW) & ~1;
      int targetH = std::min(srcH, maxH) & ~1;
      if (targetW < 2 || targetH < 2) return;

      if (!swsCtx || scaledW != targetW || scaledH != targetH ||
          swsSrcW != frame->width || swsSrcH != frame->height ||
          swsSrcFmt != frame->format || swsDstFmt != desiredDst) {
        if (swsCtx) sws_freeContext(swsCtx);
        scaledW = targetW;
        scaledH = targetH;
        swsSrcW = frame->width;
        swsSrcH = frame->height;
        swsSrcFmt = frame->format;
        swsDstFmt = desiredDst;
        swsCtx = sws_getContext(
            frame->width,
            frame->height,
            static_cast<AVPixelFormat>(frame->format),
            scaledW,
            scaledH,
            swsDstFmt,
            SWS_FAST_BILINEAR,
            nullptr,
            nullptr,
            nullptr);
        int bufSize = av_image_get_buffer_size(swsDstFmt, scaledW, scaledH, 1);
        if (bufSize <= 0) {
          if (swsCtx) sws_freeContext(swsCtx);
          return;
        }
        convBuf.resize(static_cast<size_t>(bufSize));
        av_image_fill_arrays(
            convFrame->data,
            convFrame->linesize,
            convBuf.data(),
            swsDstFmt,
            scaledW,
            scaledH,
            1);
      }

      if (!swsCtx) return;
      sws_scale(
          swsCtx,
          frame->data,
          frame->linesize,
          0,
          frame->height,
          convFrame->data,
          convFrame->linesize);

      if (swsDstFmt == AV_PIX_FMT_RGB565) {
        const size_t rowBytes = static_cast<size_t>(scaledW) * 2;
        stagingFrame.width = scaledW;
        stagingFrame.height = scaledH;
        stagingFrame.format = VideoPixelFormat::Rgb565;
        stagingFrame.yPlane.resize(rowBytes * static_cast<size_t>(scaledH));
        for (int r = 0; r < scaledH; ++r) {
          std::memcpy(
              stagingFrame.yPlane.data() + static_cast<size_t>(r) * rowBytes,
              convFrame->data[0] + r * convFrame->linesize[0],
              rowBytes);
        }
      } else if (swsDstFmt == AV_PIX_FMT_RGBA) {
        const size_t rowBytes = static_cast<size_t>(scaledW) * 4;
        stagingFrame.width = scaledW;
        stagingFrame.height = scaledH;
        stagingFrame.format = VideoPixelFormat::Rgba32;
        stagingFrame.yPlane.resize(rowBytes * static_cast<size_t>(scaledH));
        for (int r = 0; r < scaledH; ++r) {
          std::memcpy(
              stagingFrame.yPlane.data() + static_cast<size_t>(r) * rowBytes,
              convFrame->data[0] + r * convFrame->linesize[0],
              rowBytes);
        }
      } else {
        const size_t outY = static_cast<size_t>(scaledW) * static_cast<size_t>(scaledH);
        const size_t outUv = outY / 4;
        stagingFrame.width = scaledW;
        stagingFrame.height = scaledH;
        stagingFrame.format = VideoPixelFormat::Yuv420p;
        stagingFrame.yPlane.resize(outY);
        stagingFrame.uPlane.resize(outUv);
        stagingFrame.vPlane.resize(outUv);

        for (int r = 0; r < scaledH; ++r) {
          std::memcpy(
              stagingFrame.yPlane.data() + static_cast<size_t>(r) * scaledW,
              convFrame->data[0] + r * convFrame->linesize[0],
              static_cast<size_t>(scaledW));
        }
        for (int r = 0; r < scaledH / 2; ++r) {
          std::memcpy(
              stagingFrame.uPlane.data() + static_cast<size_t>(r) * (scaledW / 2),
              convFrame->data[1] + r * convFrame->linesize[1],
              static_cast<size_t>(scaledW / 2));
          std::memcpy(
              stagingFrame.vPlane.data() + static_cast<size_t>(r) * (scaledW / 2),
              convFrame->data[2] + r * convFrame->linesize[2],
              static_cast<size_t>(scaledW / 2));
        }
      }
    }

    // Medir FPS reales y actualizar resolucion/modo en HUD una vez por segundo
    fpsCounter += 1;
    const int64_t nowUs = av_gettime_relative();
    if (nowUs - fpsWindowUs >= 1000000) {
      std::lock_guard<std::mutex> lock(metricsMutex_);
      metrics_.fps = fpsCounter;
      metrics_.videoWidth = stagingFrame.width;
      metrics_.videoHeight = stagingFrame.height;
      metrics_.turboScale = useHalfScale;
      fpsCounter = 0;
      recentDrops = 0;
      fpsWindowUs = nowUs;
    }

    // Intercambio zero-copy bajo mutex (nanosegundos)
    {
      std::lock_guard<std::mutex> lock(frameMutex_);
      latestFrame_.width = stagingFrame.width;
      latestFrame_.height = stagingFrame.height;
      latestFrame_.format = stagingFrame.format;
      latestFrame_.yPlane.swap(stagingFrame.yPlane);
      latestFrame_.uPlane.swap(stagingFrame.uPlane);
      latestFrame_.vPlane.swap(stagingFrame.vPlane);
      latestFrame_.sequence += 1;
    }
  };

  while (running_.load()) {
    const int32_t seekMs = pendingSeekMs_.exchange(-1);
    if (seekMs >= 0 && fmtCtx->duration > 0) {
      const int64_t seekTarget = static_cast<int64_t>(seekMs) * (AV_TIME_BASE / 1000);
      if (av_seek_frame(fmtCtx, -1, seekTarget, AVSEEK_FLAG_BACKWARD) >= 0) {
        if (vCtx) avcodec_flush_buffers(vCtx);
        if (aCtx) avcodec_flush_buffers(aCtx);
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(58, 54, 100)
        if (bsfCtx) av_bsf_flush(bsfCtx);
#endif
        {
          std::lock_guard<std::mutex> lock(audioMutex_);
          if (audioDeviceId_ != 0) {
            SDL_ClearQueuedAudio(audioDeviceId_);
          }
        }
        basePtsSec = -1.0;
        consecutiveDrops = 0;
        {
          std::lock_guard<std::mutex> lock(metricsMutex_);
          metrics_.elapsedSec = static_cast<double>(seekMs) / 1000.0;
        }
      }
    }

    if (paused_.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      double curElapsed = 0.0;
      {
        std::lock_guard<std::mutex> lock(metricsMutex_);
        curElapsed = metrics_.elapsedSec;
      }
      startWallUs = av_gettime_relative() - static_cast<int64_t>(
          (curElapsed > 0.0 ? curElapsed : 0.0) * 1000000.0);
      continue;
    }

    // Cola de audio de ~1s para VOD (~0.5s para streams en vivo) evitando estrangular video
    {
      uint32_t queuedBytes = 0;
      {
        std::lock_guard<std::mutex> lock(audioMutex_);
        if (audioDeviceId_ != 0) {
          queuedBytes = SDL_GetQueuedAudioSize(audioDeviceId_);
        }
      }
      const uint32_t maxAudioQueue = static_cast<uint32_t>(audioSampleRate_ * (isLiveStream ? 2 : 4));
      if (queuedBytes > maxAudioQueue) {
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
        continue;
      }
    }

    if (av_read_frame(fmtCtx, pkt) < 0) {
      break;
    }

    if (vCtx && pkt->stream_index == videoIdx) {
      const uint64_t beforeFrames = totalVideoFrames;
      if (bsfCtx) {
        if (av_bsf_send_packet(bsfCtx, pkt) == 0) {
          while (running_.load() && av_bsf_receive_packet(bsfCtx, filteredPkt) == 0) {
            if (avcodec_send_packet(vCtx, filteredPkt) == 0) {
              while (running_.load() && avcodec_receive_frame(vCtx, frame) == 0) {
                pushDecodedVideoFrame();
              }
            }
            av_packet_unref(filteredPkt);
          }
        }
      } else if (avcodec_send_packet(vCtx, pkt) == 0) {
        while (running_.load() && avcodec_receive_frame(vCtx, frame) == 0) {
          pushDecodedVideoFrame();
        }
      }

      // Si h264_wiiu no logra sacar ningun cuadro tras 45 paquetes (perfil incompatible),
      // cambiar automaticamente a decodificacion software h264 sin perder la reproduccion.
      if (usingHwH264 && totalVideoFrames == beforeFrames && totalVideoFrames == 0) {
        if (++hwPacketsWithoutFrame >= 45) {
          usingHwH264 = false;
          avcodec_free_context(&vCtx);
          if (bsfCtx) av_bsf_free(&bsfCtx);
          AVCodecParameters* vpar = fmtCtx->streams[videoIdx]->codecpar;
          const AVCodec* swCodec = avcodec_find_decoder(vpar->codec_id);
          vCtx = tryOpenVideo(swCodec, vpar);
          std::lock_guard<std::mutex> lock(metricsMutex_);
          metrics_.hasVideo = (vCtx != nullptr);
          metrics_.decoderName = (vCtx && vCtx->codec && vCtx->codec->name) ? vCtx->codec->name : "none";
        }
      }
    } else if (aCtx && swrCtx && pkt->stream_index == audioIdx) {
      if (avcodec_send_packet(aCtx, pkt) == 0) {
        while (running_.load() && avcodec_receive_frame(aCtx, frame) == 0) {
          int outSamples = av_rescale_rnd(
              swr_get_delay(swrCtx, aCtx->sample_rate) + frame->nb_samples,
              audioSampleRate_,
              aCtx->sample_rate,
              AV_ROUND_UP);
          if (outSamples <= 0) continue;
          const size_t needed = static_cast<size_t>(outSamples) * 2;
          if (pcm.size() < needed) {
            pcm.resize(needed);
          }
          uint8_t* outPtr[1] = {reinterpret_cast<uint8_t*>(pcm.data())};

          int converted = swr_convert(
              swrCtx,
              outPtr,
              outSamples,
              const_cast<const uint8_t**>(frame->data),
              frame->nb_samples);
          if (converted > 0) {
            const float gain = muted_.load() ? 0.0f : (static_cast<float>(volume_.load()) / 100.0f);
            const size_t totalSamples = static_cast<size_t>(converted) * 2;
            if (gain < 0.99f) {
              for (size_t i = 0; i < totalSamples; ++i) {
                pcm[i] = static_cast<int16_t>(pcm[i] * gain);
              }
            }
            {
              std::lock_guard<std::mutex> lock(audioMutex_);
              if (audioDeviceId_ != 0) {
                SDL_QueueAudio(
                    audioDeviceId_,
                    pcm.data(),
                    static_cast<Uint32>(totalSamples * sizeof(int16_t)));
              }
            }

            if (!vCtx && frame->best_effort_timestamp != AV_NOPTS_VALUE) {
              double ptsSec = static_cast<double>(frame->best_effort_timestamp) *
                              av_q2d(fmtCtx->streams[audioIdx]->time_base);
              std::lock_guard<std::mutex> lock(metricsMutex_);
              metrics_.elapsedSec = std::max(0.0, ptsSec);
            }
          }
        }
      }
    }

    av_packet_unref(pkt);
  }

  av_frame_free(&convFrame);
  av_frame_free(&frame);
  av_packet_free(&filteredPkt);
  av_packet_free(&pkt);
  if (swsCtx) sws_freeContext(swsCtx);
  if (swrCtx) swr_free(&swrCtx);
  if (bsfCtx) av_bsf_free(&bsfCtx);
  if (vCtx) avcodec_free_context(&vCtx);
  if (aCtx) avcodec_free_context(&aCtx);
  avformat_close_input(&fmtCtx);

  std::lock_guard<std::mutex> lock(metricsMutex_);
  metrics_.active = false;
  metrics_.statusText = "Reproduccion finalizada";
}

}  // namespace aromacast
