#pragma once

#include <cstdint>

namespace aromacast {

enum class DisplayLayout {
  MirrorBoth,
  TvPlaybackGamepadRemote,
  GamePadOnly,
};

enum class AspectFit {
  Fit,
  Fill,
  Original,
};

struct AppConfig {
  static constexpr const char* kAppName = "KoopAroma Cast";
  static constexpr const char* kVersion = "1.0.0";
  static constexpr const char* kAuthor = "TavoTorres";
  static constexpr const char* kDlnaFriendlyName = "Wii U Sala (KoopAroma Cast)";
  static constexpr const char* kDeviceUuid = "7c9e6679-7425-40de-944b-e07fc1f90ae7";

  static constexpr uint16_t kCastPort = 8080;
  static constexpr uint16_t kUpnpPort = 49152;

  static constexpr bool kEnableScreenCast = true;
  static constexpr bool kEnableDlnaRenderer = true;
  static constexpr bool kEnableWebSenderUi = true;
  static constexpr bool kEnableFfmpegAv = true;
  static constexpr bool kAllowRotation = true;

  static constexpr int kOutputWidth = 1280;
  static constexpr int kOutputHeight = 720;
  static constexpr int kTargetFps = 30;

  static constexpr DisplayLayout kDefaultLayout = DisplayLayout::TvPlaybackGamepadRemote;
  static constexpr AspectFit kDefaultAspect = AspectFit::Fit;
};

}  // namespace aromacast
