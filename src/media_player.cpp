#include "media_player.hpp"
#include "config.hpp"

#include <SDL2/SDL.h>

extern "C" {
#include <libavcodec/avcodec.h>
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

namespace aromacast {

MediaPlayer::~MediaPlayer() {
  shutdown();
}

bool MediaPlayer::initAudio() {
  if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
    return false;
  }

  SDL_AudioSpec desired{};
  desired.freq = 48000;
  desired.format = AUDIO_S16SYS;
  desired.channels = 2;
  desired.samples = 1024;

  SDL_AudioSpec obtained{};
  audioDeviceId_ = SDL_OpenAudioDevice(nullptr, 0, &desired, &obtained, 0);
  if (audioDeviceId_ != 0) {
    SDL_PauseAudioDevice(audioDeviceId_, 0);
    return true;
  }
  return false;
}

void MediaPlayer::shutdown() {
  stop();
  if (audioDeviceId_ != 0) {
    SDL_CloseAudioDevice(audioDeviceId_);
    audioDeviceId_ = 0;
  }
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
    metrics_.elapsedSec = 0.0;
    metrics_.durationSec = 0.0;
    metrics_.currentUrl = url;
    metrics_.statusText = "Conectando stream DLNA...";
  }

  paused_.store(false);
  running_.store(true);
  if (audioDeviceId_ != 0) {
    SDL_ClearQueuedAudio(audioDeviceId_);
    SDL_PauseAudioDevice(audioDeviceId_, 0);
  }
  worker_ = std::thread(&MediaPlayer::decodeLoop, this, url);
}

void MediaPlayer::setPaused(bool paused) {
  paused_.store(paused);
  if (audioDeviceId_ != 0) {
    SDL_PauseAudioDevice(audioDeviceId_, paused ? 1 : 0);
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
  if (audioDeviceId_ != 0) {
    SDL_ClearQueuedAudio(audioDeviceId_);
  }
  if (worker_.joinable()) {
    worker_.join();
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
  avformat_network_init();

  AVFormatContext* fmtCtx = avformat_alloc_context();
  fmtCtx->flags |= AVFMT_FLAG_NOBUFFER;
  fmtCtx->probesize = 262144;
  fmtCtx->max_analyze_duration = 500000;

  AVDictionary* opts = nullptr;
  av_dict_set(&opts, "reconnect", "1", 0);
  av_dict_set(&opts, "reconnect_streamed", "1", 0);
  av_dict_set(&opts, "reconnect_delay_max", "3", 0);
  av_dict_set(&opts, "rw_timeout", "8000000", 0);
  av_dict_set(&opts, "fflags", "nobuffer", 0);

  if (avformat_open_input(&fmtCtx, url.c_str(), nullptr, &opts) != 0) {
    av_dict_free(&opts);
    std::lock_guard<std::mutex> lock(metricsMutex_);
    metrics_.active = false;
    metrics_.statusText = "Error al abrir URL DLNA";
    return;
  }
  av_dict_free(&opts);

  if (avformat_find_stream_info(fmtCtx, nullptr) < 0) {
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
  SwsContext* swsCtx = nullptr;
  SwrContext* swrCtx = nullptr;

  if (videoIdx >= 0) {
    AVCodecParameters* vpar = fmtCtx->streams[videoIdx]->codecpar;
    const AVCodec* vcodec = nullptr;
    // Preferir decodificador H.264 por hardware de Nintendo Wii U cuando este disponible
    if (vpar->codec_id == AV_CODEC_ID_H264) {
      vcodec = avcodec_find_decoder_by_name("h264_wiiu");
    }
    if (!vcodec) {
      vcodec = avcodec_find_decoder(vpar->codec_id);
    }
    if (vcodec) {
      vCtx = avcodec_alloc_context3(vcodec);
      avcodec_parameters_to_context(vCtx, vpar);
      vCtx->flags |= AV_CODEC_FLAG_LOW_DELAY;
      vCtx->flags2 |= AV_CODEC_FLAG2_FAST;
      vCtx->thread_count = (std::strcmp(vcodec->name, "h264_wiiu") == 0) ? 1 : 2;
      if (avcodec_open2(vCtx, vcodec, nullptr) < 0) {
        avcodec_free_context(&vCtx);
      }
    }
  }

  if (audioIdx >= 0) {
    AVCodecParameters* apar = fmtCtx->streams[audioIdx]->codecpar;
    const AVCodec* acodec = avcodec_find_decoder(apar->codec_id);
    if (acodec) {
      aCtx = avcodec_alloc_context3(acodec);
      avcodec_parameters_to_context(aCtx, apar);
      if (avcodec_open2(aCtx, acodec, nullptr) == 0) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
        AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
        swr_alloc_set_opts2(
            &swrCtx,
            &outLayout,
            AV_SAMPLE_FMT_S16,
            48000,
            &aCtx->ch_layout,
            aCtx->sample_fmt,
            aCtx->sample_rate,
            0,
            nullptr);
#else
        uint64_t inLayout = aCtx->channel_layout
                                ? aCtx->channel_layout
                                : static_cast<uint64_t>(av_get_default_channel_layout(aCtx->channels));
        swrCtx = swr_alloc_set_opts(
            nullptr,
            AV_CH_LAYOUT_STEREO,
            AV_SAMPLE_FMT_S16,
            48000,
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
    }
  }

  {
    std::lock_guard<std::mutex> lock(metricsMutex_);
    metrics_.hasVideo = (vCtx != nullptr);
    metrics_.hasAudio = (aCtx != nullptr);
    metrics_.durationSec = (fmtCtx->duration > 0)
                               ? static_cast<double>(fmtCtx->duration) / AV_TIME_BASE
                               : 0.0;
    metrics_.statusText = vCtx ? "Reproduciendo video DLNA" : "Reproduciendo audio DLNA";
  }

  AVPacket* pkt = av_packet_alloc();
  AVFrame* frame = av_frame_alloc();
  AVFrame* yuvFrame = av_frame_alloc();

  int scaledW = 0;
  int scaledH = 0;
  int swsSrcW = 0;
  int swsSrcH = 0;
  int swsSrcFmt = -1;
  std::vector<uint8_t> yuvBuf;
  std::vector<int16_t> pcm;
  YuvFrameSnapshot stagingFrame;
  int64_t startWallUs = av_gettime_relative();
  double basePtsSec = -1.0;
  int consecutiveDrops = 0;

  while (running_.load()) {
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

    // Mantener cola de audio compacta (~0.5s max) para reducir latencia
    if (audioDeviceId_ != 0 && SDL_GetQueuedAudioSize(audioDeviceId_) > 48000 * 2) {
      std::this_thread::sleep_for(std::chrono::milliseconds(6));
      continue;
    }

    if (av_read_frame(fmtCtx, pkt) < 0) {
      break;
    }

    if (vCtx && pkt->stream_index == videoIdx) {
      if (avcodec_send_packet(vCtx, pkt) == 0) {
        while (running_.load() && avcodec_receive_frame(vCtx, frame) == 0) {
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
              // Re-anclar reloj tras un corte de red para no quedar desfasado
              basePtsSec = ptsSec;
              startWallUs = av_gettime_relative();
              consecutiveDrops = 0;
            } else if (delay < -0.15 && consecutiveDrops < 3) {
              consecutiveDrops += 1;
              continue;
            } else {
              consecutiveDrops = 0;
              if (delay > 0.002 && delay < 0.5) {
                std::this_thread::sleep_for(
                    std::chrono::microseconds(static_cast<int64_t>(delay * 1000000.0)));
              }
            }

            std::lock_guard<std::mutex> lock(metricsMutex_);
            metrics_.elapsedSec = std::max(0.0, ptsSec);
          }

          const int srcW = frame->width & ~1;
          const int srcH = frame->height & ~1;
          if (srcW < 2 || srcH < 2) continue;

          const size_t ySize = static_cast<size_t>(srcW) * static_cast<size_t>(srcH);

          // Ruta rapida SIN sws_scale: subir NV12 (nativo de h264_wiiu) o YUV420P directo a GPU GX2
          if (frame->format == AV_PIX_FMT_NV12) {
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
          } else if (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P) {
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
          } else {
            // Fallback sws_scale solo para formatos exoticos (RGB, YUV422, YUV444, etc.)
            int targetW = std::min(srcW, AppConfig::kOutputWidth) & ~1;
            int targetH = std::min(srcH, AppConfig::kOutputHeight) & ~1;
            if (targetW < 2 || targetH < 2) continue;

            if (!swsCtx || scaledW != targetW || scaledH != targetH ||
                swsSrcW != frame->width || swsSrcH != frame->height || swsSrcFmt != frame->format) {
              if (swsCtx) sws_freeContext(swsCtx);
              scaledW = targetW;
              scaledH = targetH;
              swsSrcW = frame->width;
              swsSrcH = frame->height;
              swsSrcFmt = frame->format;
              swsCtx = sws_getContext(
                  frame->width,
                  frame->height,
                  static_cast<AVPixelFormat>(frame->format),
                  scaledW,
                  scaledH,
                  AV_PIX_FMT_YUV420P,
                  SWS_FAST_BILINEAR,
                  nullptr,
                  nullptr,
                  nullptr);
              int bufSize = av_image_get_buffer_size(AV_PIX_FMT_YUV420P, scaledW, scaledH, 1);
              yuvBuf.resize(static_cast<size_t>(bufSize));
              av_image_fill_arrays(
                  yuvFrame->data,
                  yuvFrame->linesize,
                  yuvBuf.data(),
                  AV_PIX_FMT_YUV420P,
                  scaledW,
                  scaledH,
                  1);
            }

            if (!swsCtx) continue;
            sws_scale(
                swsCtx,
                frame->data,
                frame->linesize,
                0,
                frame->height,
                yuvFrame->data,
                yuvFrame->linesize);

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
                  yuvFrame->data[0] + r * yuvFrame->linesize[0],
                  static_cast<size_t>(scaledW));
            }
            for (int r = 0; r < scaledH / 2; ++r) {
              std::memcpy(
                  stagingFrame.uPlane.data() + static_cast<size_t>(r) * (scaledW / 2),
                  yuvFrame->data[1] + r * yuvFrame->linesize[1],
                  static_cast<size_t>(scaledW / 2));
              std::memcpy(
                  stagingFrame.vPlane.data() + static_cast<size_t>(r) * (scaledW / 2),
                  yuvFrame->data[2] + r * yuvFrame->linesize[2],
                  static_cast<size_t>(scaledW / 2));
            }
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
        }
      }
    } else if (aCtx && swrCtx && audioDeviceId_ != 0 && pkt->stream_index == audioIdx) {
      if (avcodec_send_packet(aCtx, pkt) == 0) {
        while (running_.load() && avcodec_receive_frame(aCtx, frame) == 0) {
          int outSamples = av_rescale_rnd(
              swr_get_delay(swrCtx, aCtx->sample_rate) + frame->nb_samples,
              48000,
              aCtx->sample_rate,
              AV_ROUND_UP);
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
            SDL_QueueAudio(audioDeviceId_, pcm.data(), static_cast<Uint32>(totalSamples * sizeof(int16_t)));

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

  av_frame_free(&yuvFrame);
  av_frame_free(&frame);
  av_packet_free(&pkt);
  if (swsCtx) sws_freeContext(swsCtx);
  if (swrCtx) swr_free(&swrCtx);
  if (vCtx) avcodec_free_context(&vCtx);
  if (aCtx) avcodec_free_context(&aCtx);
  avformat_close_input(&fmtCtx);

  std::lock_guard<std::mutex> lock(metricsMutex_);
  metrics_.active = false;
  metrics_.statusText = "Reproduccion finalizada";
}

}  // namespace aromacast
