#pragma once

#include <pthread.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace aromacast {

enum class VideoPixelFormat {
  Yuv420p,
  Nv12,
  Rgb565,
  Rgba32,
};

struct YuvFrameSnapshot {
  int width = 0;
  int height = 0;
  VideoPixelFormat format = VideoPixelFormat::Yuv420p;
  std::vector<uint8_t> yPlane;  // YUV420P/NV12: plano Y | RGB565/RGBA32: pixeles empaquetados
  std::vector<uint8_t> uPlane;  // YUV420P: plano U | NV12: plano UV intercalado
  std::vector<uint8_t> vPlane;  // YUV420P: plano V | NV12/RGB565/RGBA32: sin uso
  uint64_t sequence = 0;
};

struct PlaybackMetrics {
  bool active = false;
  bool paused = false;
  bool hasVideo = false;
  bool hasAudio = false;
  bool turboScale = false;
  int videoWidth = 0;
  int videoHeight = 0;
  int fps = 0;
  double elapsedSec = 0.0;
  double durationSec = 0.0;
  std::string decoderName;
  std::string currentUrl;
  std::string statusText;
};

class MediaPlayer {
 public:
  MediaPlayer() = default;
  ~MediaPlayer();

  bool initAudio();
  void setRendererCapabilities(bool supportsNv12, bool supportsIyuv, bool supportsRgb565);
  void shutdown();

  void openAndPlay(const std::string& url);
  void seekTo(double targetSec);
  void toggleTurboScale();
  void setPaused(bool paused);
  void setVolume(int percent, bool muted);
  void stop();

  bool isActive() const { return running_.load(); }
  bool popLatestYuvFrame(YuvFrameSnapshot& outFrame, uint64_t lastSeenSeq);
  PlaybackMetrics getMetrics();

 private:
  static void* decodeThreadEntry(void* arg);
  void decodeLoop(std::string url);

  std::mutex audioMutex_;
  uint32_t audioDeviceId_ = 0;
  int audioSampleRate_ = 48000;

  std::atomic<bool> supportsNv12_{false};
  std::atomic<bool> supportsIyuv_{false};
  std::atomic<bool> supportsRgb565_{false};
  std::atomic<bool> turboScale_{false};
  std::atomic<int32_t> pendingSeekMs_{-1};
  std::atomic<bool> running_{false};
  std::atomic<bool> paused_{false};
  std::atomic<int> volume_{85};
  std::atomic<bool> muted_{false};
  pthread_t worker_{};
  bool workerStarted_ = false;

  std::mutex frameMutex_;
  YuvFrameSnapshot latestFrame_;

  std::mutex metricsMutex_;
  PlaybackMetrics metrics_;
};

}  // namespace aromacast
