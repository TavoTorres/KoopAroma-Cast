#include "renderer.hpp"

#include <SDL2/SDL_image.h>
#include <coreinit/memory.h>

#include <algorithm>
#include <cstdio>
#include <sstream>

namespace aromacast {

VideoRenderer::~VideoRenderer() {
  shutdown();
}

void VideoRenderer::loadWiiUSystemFonts() {
  void* fontData = nullptr;
  uint32_t fontSize = 0;

  // Fuente TrueType oficial integrada en la memoria del sistema Nintendo Wii U
  if (!OSGetSharedData(OS_SHAREDDATATYPE_FONT_STANDARD, 0, &fontData, &fontSize) ||
      !fontData || fontSize == 0) {
    return;
  }

  auto openAtSize = [&](int pt) -> TTF_Font* {
    SDL_RWops* rw = SDL_RWFromConstMem(fontData, static_cast<int>(fontSize));
    if (!rw) return nullptr;
    return TTF_OpenFontRW(rw, 1, pt);
  };

  fontTitle_ = openAtSize(44);
  fontIp_ = openAtSize(52);
  fontBody_ = openAtSize(24);
  fontSmall_ = openAtSize(19);
}

bool VideoRenderer::init() {
  if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
      return false;
    }
  }

  IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG);
  if (TTF_Init() == 0) {
    loadWiiUSystemFonts();
  }

  window_ = SDL_CreateWindow(
      AppConfig::kAppName,
      SDL_WINDOWPOS_CENTERED,
      SDL_WINDOWPOS_CENTERED,
      AppConfig::kOutputWidth,
      AppConfig::kOutputHeight,
      SDL_WINDOW_SHOWN);
  if (!window_) return false;

  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
  renderer_ = SDL_CreateRenderer(
      window_, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
  if (!renderer_) return false;

  // Inspeccionar los formatos NATIVOS de hardware GX2 en SDL_GetRendererInfo
  // (SDL_CreateTexture siempre devuelve exito en NV12/IYUV usando un conversor software lento en el hilo principal).
  SDL_RendererInfo rInfo{};
  if (SDL_GetRendererInfo(renderer_, &rInfo) == 0) {
    for (Uint32 i = 0; i < rInfo.num_texture_formats; ++i) {
      const Uint32 fmt = rInfo.texture_formats[i];
      if (fmt == SDL_PIXELFORMAT_NV12) supportsNv12_ = true;
      if (fmt == SDL_PIXELFORMAT_IYUV) supportsIyuv_ = true;
      if (fmt == SDL_PIXELFORMAT_RGB565) supportsRgb565_ = true;
    }
  }
  return true;
}

void VideoRenderer::shutdown() {
  clearFrame();
  if (hudTexture_) {
    SDL_DestroyTexture(hudTexture_);
    hudTexture_ = nullptr;
  }
  cachedHudText_.clear();
  if (fontTitle_) { TTF_CloseFont(fontTitle_); fontTitle_ = nullptr; }
  if (fontIp_) { TTF_CloseFont(fontIp_); fontIp_ = nullptr; }
  if (fontBody_) { TTF_CloseFont(fontBody_); fontBody_ = nullptr; }
  if (fontSmall_) { TTF_CloseFont(fontSmall_); fontSmall_ = nullptr; }
  if (renderer_) {
    SDL_DestroyRenderer(renderer_);
    renderer_ = nullptr;
  }
  if (window_) {
    SDL_DestroyWindow(window_);
    window_ = nullptr;
  }
  TTF_Quit();
  IMG_Quit();
  SDL_Quit();
}

void VideoRenderer::clearFrame() {
  if (frameTexture_) {
    SDL_DestroyTexture(frameTexture_);
    frameTexture_ = nullptr;
  }
  frameW_ = 0;
  frameH_ = 0;
  textureKind_ = FrameTextureKind::None;
}

void VideoRenderer::drawText(
    const std::string& text,
    int x,
    int y,
    TTF_Font* font,
    SDL_Color color,
    bool centered) {
  if (!renderer_ || !font || text.empty()) return;

  SDL_Surface* surf = TTF_RenderUTF8_Blended(font, text.c_str(), color);
  if (!surf) return;

  SDL_Texture* tex = SDL_CreateTextureFromSurface(renderer_, surf);
  if (tex) {
    SDL_Rect dst{centered ? (x - surf->w / 2) : x, y, surf->w, surf->h};
    SDL_RenderCopy(renderer_, tex, nullptr, &dst);
    SDL_DestroyTexture(tex);
  }
  SDL_FreeSurface(surf);
}

void VideoRenderer::updateHudCache(const std::string& statusLine) {
  if (!renderer_ || !fontSmall_ || statusLine == cachedHudText_) return;

  if (hudTexture_) {
    SDL_DestroyTexture(hudTexture_);
    hudTexture_ = nullptr;
    hudTexW_ = 0;
    hudTexH_ = 0;
  }
  cachedHudText_ = statusLine;
  if (statusLine.empty()) return;

  const SDL_Color hudColor{241, 245, 249, 255};
  SDL_Surface* surf = TTF_RenderUTF8_Blended(fontSmall_, statusLine.c_str(), hudColor);
  if (!surf) return;

  hudTexture_ = SDL_CreateTextureFromSurface(renderer_, surf);
  if (hudTexture_) {
    hudTexW_ = surf->w;
    hudTexH_ = surf->h;
  }
  SDL_FreeSurface(surf);
}

bool VideoRenderer::uploadRgbaFrame(
    int width,
    int height,
    const uint8_t* rgbaPixels,
    int pitch) {
  if (!renderer_ || width <= 0 || height <= 0 || !rgbaPixels || pitch <= 0) {
    return false;
  }

  if (!frameTexture_ || textureKind_ != FrameTextureKind::RgbaStreaming ||
      frameW_ != width || frameH_ != height) {
    clearFrame();
    frameTexture_ = SDL_CreateTexture(
        renderer_,
        SDL_PIXELFORMAT_RGBA32,
        SDL_TEXTUREACCESS_STREAMING,
        width,
        height);
    if (!frameTexture_) return false;
    frameW_ = width;
    frameH_ = height;
    textureKind_ = FrameTextureKind::RgbaStreaming;
  }

  return SDL_UpdateTexture(frameTexture_, nullptr, rgbaPixels, pitch) == 0;
}

bool VideoRenderer::uploadRgb565Frame(
    int width,
    int height,
    const uint8_t* rgb565Pixels,
    int pitch) {
  if (!renderer_ || width <= 0 || height <= 0 || !rgb565Pixels || pitch <= 0) {
    return false;
  }

  if (!frameTexture_ || textureKind_ != FrameTextureKind::Rgb565Streaming ||
      frameW_ != width || frameH_ != height) {
    clearFrame();
    frameTexture_ = SDL_CreateTexture(
        renderer_,
        SDL_PIXELFORMAT_RGB565,
        SDL_TEXTUREACCESS_STREAMING,
        width,
        height);
    if (!frameTexture_) return false;
    frameW_ = width;
    frameH_ = height;
    textureKind_ = FrameTextureKind::Rgb565Streaming;
  }

  return SDL_UpdateTexture(frameTexture_, nullptr, rgb565Pixels, pitch) == 0;
}

bool VideoRenderer::uploadJpegFrame(const std::vector<uint8_t>& jpegBytes) {
  if (jpegBytes.empty() || !renderer_) return false;

  SDL_RWops* rw = SDL_RWFromConstMem(jpegBytes.data(), static_cast<int>(jpegBytes.size()));
  if (!rw) return false;

  SDL_Surface* rawSurf = IMG_Load_RW(rw, 1);
  if (!rawSurf) return false;

  SDL_Surface* rgbaSurf = rawSurf;
  if (rawSurf->format->format != SDL_PIXELFORMAT_RGBA32) {
    rgbaSurf = SDL_ConvertSurfaceFormat(rawSurf, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(rawSurf);
    if (!rgbaSurf) return false;
  }

  bool ok = uploadRgbaFrame(
      rgbaSurf->w,
      rgbaSurf->h,
      static_cast<const uint8_t*>(rgbaSurf->pixels),
      rgbaSurf->pitch);
  SDL_FreeSurface(rgbaSurf);
  return ok;
}

bool VideoRenderer::uploadYuvFrame(
    int width,
    int height,
    const uint8_t* yPlane,
    const uint8_t* uPlane,
    const uint8_t* vPlane) {
  if (!renderer_ || width <= 0 || height <= 0 || !yPlane || !uPlane || !vPlane) {
    return false;
  }

  if (!frameTexture_ || textureKind_ != FrameTextureKind::Yuv420p ||
      frameW_ != width || frameH_ != height) {
    clearFrame();
    frameTexture_ = SDL_CreateTexture(
        renderer_,
        SDL_PIXELFORMAT_IYUV,
        SDL_TEXTUREACCESS_STREAMING,
        width,
        height);
    if (!frameTexture_) return false;
    frameW_ = width;
    frameH_ = height;
    textureKind_ = FrameTextureKind::Yuv420p;
  }

  return SDL_UpdateYUVTexture(
             frameTexture_,
             nullptr,
             yPlane,
             width,
             uPlane,
             width / 2,
             vPlane,
             width / 2) == 0;
}

bool VideoRenderer::uploadNv12Frame(
    int width,
    int height,
    const uint8_t* yPlane,
    const uint8_t* uvPlane) {
  if (!renderer_ || width <= 0 || height <= 0 || !yPlane || !uvPlane) {
    return false;
  }

  if (!frameTexture_ || textureKind_ != FrameTextureKind::Nv12 ||
      frameW_ != width || frameH_ != height) {
    clearFrame();
    frameTexture_ = SDL_CreateTexture(
        renderer_,
        SDL_PIXELFORMAT_NV12,
        SDL_TEXTUREACCESS_STREAMING,
        width,
        height);
    if (!frameTexture_) return false;
    frameW_ = width;
    frameH_ = height;
    textureKind_ = FrameTextureKind::Nv12;
  }

  return SDL_UpdateNVTexture(
             frameTexture_,
             nullptr,
             yPlane,
             width,
             uvPlane,
             width) == 0;
}

void VideoRenderer::renderStandby(
    const std::string& localIp,
    const std::string& dlnaStatus,
    const std::string& dlnaUri,
    uint32_t framesReceived,
    int volume) {
  if (!renderer_) return;

  const int w = AppConfig::kOutputWidth;
  const int h = AppConfig::kOutputHeight;
  const int cx = w / 2;

  SDL_SetRenderDrawColor(renderer_, 11, 25, 36, 255);
  SDL_RenderClear(renderer_);

  const int cardW = std::min(w - 120, 960);
  const int cardH = std::min(h - 120, 460);
  SDL_Rect card{(w - cardW) / 2, (h - cardH) / 2, cardW, cardH};

  SDL_SetRenderDrawColor(renderer_, 17, 34, 49, 255);
  SDL_RenderFillRect(renderer_, &card);

  SDL_SetRenderDrawColor(renderer_, 35, 65, 89, 255);
  SDL_RenderDrawRect(renderer_, &card);

  SDL_SetRenderDrawColor(renderer_, 0, 154, 199, 255);
  SDL_Rect accentBar{card.x, card.y, card.w, 8};
  SDL_RenderFillRect(renderer_, &accentBar);

  const SDL_Color white{255, 255, 255, 255};
  const SDL_Color sky{56, 189, 248, 255};
  const SDL_Color green{74, 222, 128, 255};
  const SDL_Color muted{168, 188, 206, 255};
  const SDL_Color amber{251, 191, 36, 255};

  drawText(AppConfig::kAppName, cx, card.y + 30, fontTitle_, white, true);

  std::ostringstream readyLine;
  readyLine << "DLNA activo y esperando conexion: " << AppConfig::kDlnaFriendlyName;
  drawText(readyLine.str(), cx, card.y + 92, fontBody_, green, true);

  if (localIp == "0.0.0.0" || localIp.empty()) {
    drawText("Esperando conexion Wi-Fi de Wii U...", cx, card.y + 150, fontIp_, amber, true);
  } else {
    std::ostringstream urlLine;
    urlLine << "http://" << localIp << ":" << AppConfig::kCastPort;
    drawText(urlLine.str(), cx, card.y + 148, fontIp_, sky, true);
  }

  std::ostringstream infoLine;
  infoLine << "UPnP " << AppConfig::kUpnpPort
           << "  |  Estado: " << dlnaStatus
           << "  |  Vol: " << volume << "%"
           << "  |  GX2: " << videoBackendLabel()
           << "  |  " << (AppConfig::kEnableFfmpegAv ? "H.264 HW + Audio" : "MJPEG Ligero");
  drawText(infoLine.str(), cx, card.y + 240, fontSmall_, white, true);

  if (!dlnaUri.empty()) {
    std::string shortUri = dlnaUri.size() > 74 ? (dlnaUri.substr(0, 71) + "...") : dlnaUri;
    drawText("Ultimo medio DLNA: " + shortUri, cx, card.y + 284, fontSmall_, sky, true);
  } else {
    std::ostringstream hintLine;
    hintLine << "Abre BubbleUPnP, Web Video Caster, VLC o el portal web de arriba  ("
             << framesReceived << " frames)";
    drawText(hintLine.str(), cx, card.y + 284, fontSmall_, muted, true);
  }

  SDL_SetRenderDrawColor(renderer_, 28, 52, 72, 255);
  SDL_Rect divider{card.x + 32, card.y + card.h - 74, card.w - 64, 1};
  SDL_RenderFillRect(renderer_, &divider);

  drawText(
      "A: Pausar  |  B: Detener  |  L/R: +/-15s  |  -: Turbo  |  Arriba/Abajo: Vol  |  HOME o ZL+ZR: Salir",
      cx,
      card.y + card.h - 52,
      fontSmall_,
      muted,
      true);

  SDL_RenderPresent(renderer_);
}

void VideoRenderer::renderAudioOnly(
    const std::string& localIp,
    const std::string& mediaUrl,
    const std::string& statusHint,
    double elapsedSec,
    double durationSec,
    int volume,
    bool paused) {
  if (!renderer_) return;

  const int w = AppConfig::kOutputWidth;
  const int h = AppConfig::kOutputHeight;
  const int cx = w / 2;

  SDL_SetRenderDrawColor(renderer_, 10, 20, 30, 255);
  SDL_RenderClear(renderer_);

  const SDL_Color white{255, 255, 255, 255};
  const SDL_Color sky{56, 189, 248, 255};
  const SDL_Color muted{168, 188, 206, 255};

  const std::string heading = paused
      ? "Audio DLNA en pausa"
      : (statusHint.empty() ? "Reproduciendo audio DLNA" : statusHint);
  drawText(heading, cx, h / 2 - 110, fontTitle_, white, true);

  std::string label = mediaUrl.size() > 68 ? ("..." + mediaUrl.substr(mediaUrl.size() - 65)) : mediaUrl;
  drawText(label, cx, h / 2 - 36, fontBody_, sky, true);

  auto fmt = [](double sec) {
    int s = std::max(0, static_cast<int>(sec));
    char b[16];
    std::snprintf(b, sizeof(b), "%02d:%02d", s / 60, s % 60);
    return std::string(b);
  };

  std::ostringstream stats;
  stats << fmt(elapsedSec) << " / " << fmt(durationSec)
        << "   |   Volumen: " << volume << "%"
        << "   |   IP: " << localIp;
  drawText(stats.str(), cx, h / 2 + 26, fontBody_, white, true);

  // Barra de progreso
  SDL_Rect barBg{cx - 280, h / 2 + 86, 560, 12};
  SDL_SetRenderDrawColor(renderer_, 30, 50, 68, 255);
  SDL_RenderFillRect(renderer_, &barBg);
  if (durationSec > 1.0) {
    int fillW = static_cast<int>(560.0 * std::clamp(elapsedSec / durationSec, 0.0, 1.0));
    SDL_Rect barFill{barBg.x, barBg.y, fillW, 12};
    SDL_SetRenderDrawColor(renderer_, 0, 154, 199, 255);
    SDL_RenderFillRect(renderer_, &barFill);
  }

  drawText("A: Pausar/Reanudar   |   B: Detener   |   Arriba/Abajo: Volumen", cx, h - 54, fontSmall_, muted, true);
  SDL_RenderPresent(renderer_);
}

void VideoRenderer::renderFrame(bool showHud, const std::string& statusLine) {
  if (!renderer_) return;

  SDL_SetRenderDrawColor(renderer_, 6, 10, 16, 255);
  SDL_RenderClear(renderer_);

  if (frameTexture_ && frameW_ > 0 && frameH_ > 0) {
    float scaleX = static_cast<float>(AppConfig::kOutputWidth) / static_cast<float>(frameW_);
    float scaleY = static_cast<float>(AppConfig::kOutputHeight) / static_cast<float>(frameH_);
    float scale = 1.0f;

    if (aspectFit_ == AspectFit::Fit) {
      scale = std::min(scaleX, scaleY);
    } else if (aspectFit_ == AspectFit::Fill) {
      scale = std::max(scaleX, scaleY);
    }

    int dstW = static_cast<int>(frameW_ * scale);
    int dstH = static_cast<int>(frameH_ * scale);
    SDL_Rect dst{
        (AppConfig::kOutputWidth - dstW) / 2,
        (AppConfig::kOutputHeight - dstH) / 2,
        dstW,
        dstH};

    if (rotationDeg_ == 0) {
      SDL_RenderCopy(renderer_, frameTexture_, nullptr, &dst);
    } else {
      SDL_RenderCopyEx(
          renderer_,
          frameTexture_,
          nullptr,
          &dst,
          static_cast<double>(rotationDeg_),
          nullptr,
          SDL_FLIP_NONE);
    }
  }

  if (showHud) {
    SDL_Rect hud{24, AppConfig::kOutputHeight - 58, AppConfig::kOutputWidth - 48, 38};
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer_, 15, 23, 42, 210);
    SDL_RenderFillRect(renderer_, &hud);
    SDL_SetRenderDrawColor(renderer_, 0, 154, 199, 255);
    SDL_RenderDrawRect(renderer_, &hud);

    updateHudCache(statusLine);
    if (hudTexture_) {
      SDL_Rect textDst{hud.x + 14, hud.y + 7, hudTexW_, hudTexH_};
      SDL_RenderCopy(renderer_, hudTexture_, nullptr, &textDst);
    }
  }

  SDL_RenderPresent(renderer_);
}

void VideoRenderer::cycleAspectFit() {
  if (aspectFit_ == AspectFit::Fit) {
    aspectFit_ = AspectFit::Fill;
  } else if (aspectFit_ == AspectFit::Fill) {
    aspectFit_ = AspectFit::Original;
  } else {
    aspectFit_ = AspectFit::Fit;
  }
}

void VideoRenderer::toggleRotation() {
  if (!AppConfig::kAllowRotation) return;
  rotationDeg_ = (rotationDeg_ + 90) % 360;
}

std::string VideoRenderer::aspectLabel() const {
  if (aspectFit_ == AspectFit::Fill) return "Rellenar";
  if (aspectFit_ == AspectFit::Original) return "Original";
  return "Ajustar";
}

std::string VideoRenderer::videoBackendLabel() const {
  if (supportsNv12_) return "NV12";
  if (supportsIyuv_) return "IYUV";
  if (supportsRgb565_) return "RGB565";
  return "RGBA32";
}

}  // namespace aromacast
