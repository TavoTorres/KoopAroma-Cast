#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace aromacast {

struct DlnaMediaState {
  std::string currentUri;
  std::string transportState = "STOPPED";  // STOPPED, PLAYING, PAUSED_PLAYBACK
  int volume = 85;
  bool muted = false;
  uint64_t uriRevision = 0;
  uint64_t commandRevision = 0;
  double seekTargetSec = -1.0;
  uint64_t seekRevision = 0;
  double elapsedSec = 0.0;
  double durationSec = 0.0;
};

class DlnaMediaRenderer {
 public:
  DlnaMediaRenderer() = default;
  ~DlnaMediaRenderer();

  bool start(uint16_t upnpPort, const std::string& localIp);
  void stop();
  void updateLocalIp(const std::string& localIp);
  void sendSsdpAliveAnnouncement();

  DlnaMediaState getState();
  void setTransportState(const std::string& nextState);
  void updatePlaybackClock(double elapsedSec, double durationSec);
  void setVolume(int volume);

 private:
  void ssdpDiscoveryLoop();
  void ssdpBeaconLoop();
  void upnpHttpLoop();
  void handleUpnpRequest(int clientFd);
  std::string buildDeviceDescriptionXml() const;
  std::string buildAvTransportScpdXml() const;
  std::string buildRenderingControlScpdXml() const;
  std::string buildConnectionManagerScpdXml() const;
  std::string extractXmlTag(const std::string& xml, const std::string& tag) const;
  std::string decodeXmlEntities(const std::string& in) const;
  std::string escapeXmlEntities(const std::string& in) const;
  std::string formatDlnaTime(double seconds) const;
  double parseDlnaTime(const std::string& hhmmss) const;

  uint16_t upnpPort_ = 49152;
  mutable std::mutex ipMutex_;
  std::string localIp_;
  int ssdpFd_ = -1;
  int httpFd_ = -1;

  std::atomic<bool> running_{false};
  std::thread ssdpThread_;
  std::thread beaconThread_;
  std::thread httpThread_;

  std::mutex stateMutex_;
  DlnaMediaState state_;
};

}  // namespace aromacast
