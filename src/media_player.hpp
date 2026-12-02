#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace aromacast {

enum class VideoPixelFormat {
  Yuv420p,
  Nv12,
};

struct YuvFrameSnapshot {
  int width = 0;
  int height = 0;
  VideoPixelFormat format = VideoPixelFormat::Yuv420p;
  std::vector<uint8_t> yPlane;
  std::vector<uint8_t> uPlane;  // YUV420P: plano U | NV12: plano UV intercalado
  std::vector<uint8_t> vPlane;  // YUV420P: plano V | NV12: sin uso
  uint64_t sequence = 0;
};

struct PlaybackMetrics {
  bool active = false;
  bool paused = false;
  bool hasVideo = false;
  bool hasAudio = false;
  double elapsedSec = 0.0;
  double durationSec = 0.0;
  std::string currentUrl;
  std::string statusText;
};

class MediaPlayer {
 public:
  MediaPlayer() = default;
  ~MediaPlayer();

  bool initAudio();
  void shutdown();

  void openAndPlay(const std::string& url);
  void setPaused(bool paused);
  void setVolume(int percent, bool muted);
  void stop();

  bool isActive() const { return running_.load(); }
  bool popLatestYuvFrame(YuvFrameSnapshot& outFrame, uint64_t lastSeenSeq);
  PlaybackMetrics getMetrics();

 private:
  void decodeLoop(std::string url);

  uint32_t audioDeviceId_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<bool> paused_{false};
  std::atomic<int> volume_{85};
  std::atomic<bool> muted_{false};
  std::thread worker_;

  std::mutex frameMutex_;
  YuvFrameSnapshot latestFrame_;

  std::mutex metricsMutex_;
  PlaybackMetrics metrics_;
};

}  // namespace aromacast
