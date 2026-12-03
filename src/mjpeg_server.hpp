#pragma once

#include <pthread.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace aromacast {

struct FrameSnapshot {
  std::vector<uint8_t> jpegData;
  uint64_t sequence = 0;
  std::string sourceLabel;
};

class MjpegCastServer {
 public:
  MjpegCastServer() = default;
  ~MjpegCastServer();

  bool start(uint16_t port, const std::string& localIp);
  void stop();
  void updateLocalIp(const std::string& localIp);

  void startMjpegPull(const std::string& streamUrl);
  void stopMjpegPull();

  bool popLatestFrame(FrameSnapshot& outFrame, uint64_t lastSeenSeq);
  bool popPendingStreamUrl(std::string& outUrl, bool& outStopRequested);
  bool isClientConnected() const { return clientConnected_.load(); }
  uint32_t framesReceived() const { return framesReceived_.load(); }
  std::string activeSourceUrl();

 private:
  static void* acceptThreadEntry(void* arg);
  static void* pullThreadEntry(void* arg);
  void acceptLoop();
  void handleClient(int clientFd);
  void mjpegPullLoop(std::string streamUrl);
  void sendWebSenderPage(int clientFd);
  void sendOkResponse(int clientFd, const char* body);
  void storeFrame(std::vector<uint8_t>&& bytes, const std::string& source);

  int listenFd_ = -1;
  uint16_t port_ = 8080;
  std::mutex ipMutex_;
  std::string localIp_;

  std::atomic<bool> running_{false};
  std::atomic<bool> clientConnected_{false};
  std::atomic<uint32_t> framesReceived_{0};
  pthread_t worker_{};
  bool workerStarted_ = false;

  std::atomic<bool> pullRunning_{false};
  int pullFd_ = -1;
  pthread_t pullWorker_{};
  bool pullWorkerStarted_ = false;
  std::mutex pullUrlMutex_;
  std::string activePullUrl_;

  std::mutex webCmdMutex_;
  std::string pendingPlayUrl_;
  bool hasPendingPlay_ = false;
  bool pendingStopAll_ = false;

  std::mutex frameMutex_;
  FrameSnapshot latestFrame_;
};

}  // namespace aromacast
