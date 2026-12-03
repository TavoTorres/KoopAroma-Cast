#pragma once

#include "config.hpp"

#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <cstdint>
#include <string>
#include <vector>

namespace aromacast {

class VideoRenderer {
 public:
  VideoRenderer() = default;
  ~VideoRenderer();

  bool init();
  void shutdown();

  bool uploadJpegFrame(const std::vector<uint8_t>& jpegBytes);
  bool uploadRgbaFrame(int width, int height, const uint8_t* rgbaPixels, int pitch);
  bool uploadRgb565Frame(int width, int height, const uint8_t* rgb565Pixels, int pitch);
  bool uploadYuvFrame(
      int width,
      int height,
      const uint8_t* yPlane,
      const uint8_t* uPlane,
      const uint8_t* vPlane);
  bool uploadNv12Frame(
      int width,
      int height,
      const uint8_t* yPlane,
      const uint8_t* uvPlane);
  void renderStandby(
      const std::string& localIp,
      const std::string& dlnaStatus,
      const std::string& dlnaUri,
      uint32_t framesReceived,
      int volume);
  void renderAudioOnly(
      const std::string& localIp,
      const std::string& mediaUrl,
      const std::string& statusHint,
      double elapsedSec,
      double durationSec,
      int volume,
      bool paused);
  void renderFrame(bool showHud, const std::string& statusLine);

  void cycleAspectFit();
  void toggleRotation();
  void clearFrame();
  std::string aspectLabel() const;
  std::string videoBackendLabel() const;
  int rotationDegrees() const { return rotationDeg_; }
  bool supportsNv12() const { return supportsNv12_; }
  bool supportsIyuv() const { return supportsIyuv_; }
  bool supportsRgb565() const { return supportsRgb565_; }

 private:
  enum class FrameTextureKind {
    None,
    RgbaStreaming,
    Rgb565Streaming,
    Yuv420p,
    Nv12,
  };

  void loadWiiUSystemFonts();
  void drawText(
      const std::string& text,
      int x,
      int y,
      TTF_Font* font,
      SDL_Color color,
      bool centered);
  void updateHudCache(const std::string& statusLine);

  SDL_Window* window_ = nullptr;
  SDL_Renderer* renderer_ = nullptr;
  SDL_Texture* frameTexture_ = nullptr;
  FrameTextureKind textureKind_ = FrameTextureKind::None;
  bool supportsNv12_ = false;
  bool supportsIyuv_ = false;
  bool supportsRgb565_ = false;

  SDL_Texture* hudTexture_ = nullptr;
  int hudTexW_ = 0;
  int hudTexH_ = 0;
  std::string cachedHudText_;

  TTF_Font* fontTitle_ = nullptr;
  TTF_Font* fontIp_ = nullptr;
  TTF_Font* fontBody_ = nullptr;
  TTF_Font* fontSmall_ = nullptr;

  int frameW_ = 0;
  int frameH_ = 0;
  int rotationDeg_ = 0;
  AspectFit aspectFit_ = AppConfig::kDefaultAspect;
};

}  // namespace aromacast
