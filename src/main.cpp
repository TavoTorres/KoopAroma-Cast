#include "config.hpp"
#include "mjpeg_server.hpp"
#include "network_utils.hpp"
#include "renderer.hpp"
#include "ssdp_dlna.hpp"
#include "media_player.hpp"

#include <SDL2/SDL.h>
#include <padscore/kpad.h>
#include <padscore/wpad.h>
#include <sysapp/launch.h>
#include <vpad/input.h>
#include <whb/log.h>
#include <whb/log_udp.h>
#include <whb/proc.h>

#include <algorithm>
#include <cstdint>
#include <sstream>
#include <string>

int main(int /*argc*/, char** /*argv*/) {
  WHBProcInit();
  WHBLogUdpInit();
  VPADInit();
  KPADInit();
  WPADEnableURCC(1);

  aromacast::initNetworkSubsystem();
  std::string localIp = aromacast::getWiiULocalIp();

  WHBLogPrintf(
      "[%s] DLNA activo en %s (Cast:%u / UPnP:%u)",
      aromacast::AppConfig::kAppName,
      localIp.c_str(),
      aromacast::AppConfig::kCastPort,
      aromacast::AppConfig::kUpnpPort);

  aromacast::VideoRenderer renderer;
  if (!renderer.init()) {
    aromacast::shutdownNetworkSubsystem();
    KPADShutdown();
    WHBLogUdpDeinit();
    WHBProcShutdown();
    return 1;
  }

  aromacast::MediaPlayer mediaPlayer;
  mediaPlayer.setRendererCapabilities(
      renderer.supportsNv12(), renderer.supportsIyuv(), renderer.supportsRgb565());
  mediaPlayer.initAudio();

  // Al abrir la app, DLNA y Screen Cast quedan inmediatamente activos esperando conexion
  aromacast::MjpegCastServer castServer;
  castServer.start(aromacast::AppConfig::kCastPort, localIp);

  aromacast::DlnaMediaRenderer dlnaRenderer;
  dlnaRenderer.start(aromacast::AppConfig::kUpnpPort, localIp);

  bool showHud = true;
  bool paused = false;
  bool hasActiveFrame = false;
  bool appRunning = true;
  bool inBackground = false;
  bool exitRequested = false;
  uint64_t lastJpegSeq = 0;
  aromacast::FrameSnapshot frame;
  uint64_t lastYuvSeq = 0;
  uint64_t lastDlnaUriRev = 0;
  uint64_t lastDlnaCmdRev = 0;
  uint64_t lastDlnaSeekRev = 0;
  aromacast::YuvFrameSnapshot yuv;
  uint32_t tickCounter = 0;
  uint32_t prevVpadHold = 0;

  VPADStatus vpad{};
  VPADReadError vpadErr = VPAD_READ_SUCCESS;

  while (appRunning && WHBProcIsRunning()) {
    // Bombear eventos de wiiu-sdl2 en cada fotograma para que ProcUI, HOME Menu y GX2 no se congelen
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
      if (ev.type == SDL_QUIT || ev.type == SDL_APP_TERMINATING) {
        appRunning = false;
      } else if (ev.type == SDL_APP_WILLENTERBACKGROUND || ev.type == SDL_APP_DIDENTERBACKGROUND) {
        inBackground = true;
        mediaPlayer.setPaused(true);
      } else if (ev.type == SDL_APP_WILLENTERFOREGROUND || ev.type == SDL_APP_DIDENTERFOREGROUND) {
        inBackground = false;
        mediaPlayer.setPaused(paused);
      }
    }
    if (!appRunning || !WHBProcIsRunning()) {
      break;
    }
    if (inBackground) {
      SDL_Delay(16);
      continue;
    }

    // Reintentar lectura de IP cada ~1 segundo si el Wi-Fi aun esta conectando
    if ((++tickCounter % 60) == 0 && (localIp == "0.0.0.0" || localIp.empty())) {
      std::string detected = aromacast::getWiiULocalIp();
      if (detected != "0.0.0.0") {
        localIp = detected;
        castServer.updateLocalIp(localIp);
        dlnaRenderer.updateLocalIp(localIp);
      }
    }

    const auto dlnaState = dlnaRenderer.getState();

    // Comandos desde el portal web (stream H.264/MPEG-TS/HLS/TCP o detener)
    std::string webPlayUrl;
    bool webStopRequested = false;
    if (castServer.popPendingStreamUrl(webPlayUrl, webStopRequested)) {
      if (webStopRequested) {
        if (mediaPlayer.isActive()) mediaPlayer.stop();
        renderer.clearFrame();
        hasActiveFrame = false;
        paused = false;
        dlnaRenderer.setTransportState("STOPPED");
      } else if (!webPlayUrl.empty()) {
        renderer.clearFrame();
        hasActiveFrame = false;
        paused = false;
        mediaPlayer.setVolume(dlnaState.volume, dlnaState.muted);
        mediaPlayer.openAndPlay(webPlayUrl);
        dlnaRenderer.setTransportState("PLAYING");
      }
    }

    // Si una app Android/iOS envia una nueva URL por DLNA, iniciar decodificacion automatica
    if (dlnaState.uriRevision != lastDlnaUriRev) {
      lastDlnaUriRev = dlnaState.uriRevision;
      lastDlnaCmdRev = dlnaState.commandRevision;
      lastDlnaSeekRev = dlnaState.seekRevision;
      if (!dlnaState.currentUri.empty()) {
        castServer.stopMjpegPull();
        renderer.clearFrame();
        hasActiveFrame = false;
        paused = false;
        mediaPlayer.setVolume(dlnaState.volume, dlnaState.muted);
        mediaPlayer.openAndPlay(dlnaState.currentUri);
      }
    } else if (dlnaState.commandRevision != lastDlnaCmdRev) {
      lastDlnaCmdRev = dlnaState.commandRevision;
      mediaPlayer.setVolume(dlnaState.volume, dlnaState.muted);
      if (dlnaState.transportState == "PAUSED_PLAYBACK") {
        paused = true;
        mediaPlayer.setPaused(true);
      } else if (dlnaState.transportState == "PLAYING") {
        paused = false;
        mediaPlayer.setPaused(false);
      } else if (dlnaState.transportState == "STOPPED") {
        paused = false;
        mediaPlayer.stop();
        renderer.clearFrame();
        hasActiveFrame = false;
      }
    }
    if (dlnaState.seekRevision != lastDlnaSeekRev) {
      lastDlnaSeekRev = dlnaState.seekRevision;
      if (dlnaState.seekTargetSec >= 0.0 && mediaPlayer.isActive()) {
        mediaPlayer.seekTo(dlnaState.seekTargetSec);
      }
    }

    // Leer GamePad (VPAD) + Wii U Pro Controller / Classic / Wiimote (KPAD)
    bool btnA = false;
    bool btnB = false;
    bool btnX = false;
    bool btnY = false;
    bool btnPlus = false;
    bool btnMinus = false;
    bool btnL = false;
    bool btnR = false;
    bool btnUp = false;
    bool btnDown = false;
    bool btnExitCombo = false;

    const int32_t vpadRead = VPADRead(VPAD_CHAN_0, &vpad, 1, &vpadErr);
    if (vpadRead > 0 && vpadErr == VPAD_READ_SUCCESS) {
      const uint32_t trig = vpad.trigger | (vpad.hold & ~prevVpadHold);
      prevVpadHold = vpad.hold;
      btnA |= (trig & VPAD_BUTTON_A) != 0;
      btnB |= (trig & VPAD_BUTTON_B) != 0;
      btnX |= (trig & VPAD_BUTTON_X) != 0;
      btnY |= (trig & VPAD_BUTTON_Y) != 0;
      btnPlus |= (trig & VPAD_BUTTON_PLUS) != 0;
      btnMinus |= (trig & VPAD_BUTTON_MINUS) != 0;
      btnL |= (trig & VPAD_BUTTON_L) != 0;
      btnR |= (trig & VPAD_BUTTON_R) != 0;
      btnUp |= (trig & VPAD_BUTTON_UP) != 0;
      btnDown |= (trig & VPAD_BUTTON_DOWN) != 0;
      btnExitCombo |= ((vpad.hold & VPAD_BUTTON_ZL) && (vpad.hold & VPAD_BUTTON_ZR));
    }

    for (int ch = 0; ch < 4; ++ch) {
      KPADStatus kpad{};
      KPADError kpadErr = KPAD_ERROR_OK;
      if (KPADReadEx(static_cast<KPADChan>(ch), &kpad, 1, &kpadErr) > 0 &&
          kpadErr == KPAD_ERROR_OK) {
        if (kpad.extensionType == WPAD_EXT_PRO_CONTROLLER) {
          const uint32_t trig = kpad.pro.trigger;
          const uint32_t hold = kpad.pro.hold;
          btnA |= (trig & WPAD_PRO_BUTTON_A) != 0;
          btnB |= (trig & WPAD_PRO_BUTTON_B) != 0;
          btnX |= (trig & WPAD_PRO_BUTTON_X) != 0;
          btnY |= (trig & WPAD_PRO_BUTTON_Y) != 0;
          btnPlus |= (trig & WPAD_PRO_BUTTON_PLUS) != 0;
          btnMinus |= (trig & WPAD_PRO_BUTTON_MINUS) != 0;
          btnL |= (trig & WPAD_PRO_TRIGGER_L) != 0;
          btnR |= (trig & WPAD_PRO_TRIGGER_R) != 0;
          btnUp |= (trig & WPAD_PRO_BUTTON_UP) != 0;
          btnDown |= (trig & WPAD_PRO_BUTTON_DOWN) != 0;
          btnExitCombo |= ((hold & WPAD_PRO_TRIGGER_ZL) && (hold & WPAD_PRO_TRIGGER_ZR));
        } else if (kpad.extensionType == WPAD_EXT_CLASSIC) {
          const uint32_t trig = kpad.classic.trigger;
          const uint32_t hold = kpad.classic.hold;
          btnA |= (trig & WPAD_CLASSIC_BUTTON_A) != 0;
          btnB |= (trig & WPAD_CLASSIC_BUTTON_B) != 0;
          btnX |= (trig & WPAD_CLASSIC_BUTTON_X) != 0;
          btnY |= (trig & WPAD_CLASSIC_BUTTON_Y) != 0;
          btnPlus |= (trig & WPAD_CLASSIC_BUTTON_PLUS) != 0;
          btnMinus |= (trig & WPAD_CLASSIC_BUTTON_MINUS) != 0;
          btnL |= (trig & WPAD_CLASSIC_BUTTON_L) != 0;
          btnR |= (trig & WPAD_CLASSIC_BUTTON_R) != 0;
          btnUp |= (trig & WPAD_CLASSIC_BUTTON_UP) != 0;
          btnDown |= (trig & WPAD_CLASSIC_BUTTON_DOWN) != 0;
          btnExitCombo |= ((hold & WPAD_CLASSIC_BUTTON_ZL) && (hold & WPAD_CLASSIC_BUTTON_ZR));
        } else {
          const uint32_t trig = kpad.trigger;
          btnA |= (trig & WPAD_BUTTON_A) != 0;
          btnB |= (trig & WPAD_BUTTON_B) != 0;
          btnX |= (trig & WPAD_BUTTON_1) != 0;
          btnY |= (trig & WPAD_BUTTON_2) != 0;
          btnPlus |= (trig & WPAD_BUTTON_PLUS) != 0;
          btnMinus |= (trig & WPAD_BUTTON_MINUS) != 0;
          btnUp |= (trig & WPAD_BUTTON_UP) != 0;
          btnDown |= (trig & WPAD_BUTTON_DOWN) != 0;
        }
      }
    }

    if (btnExitCombo && !exitRequested) {
      exitRequested = true;
      SYSLaunchMenu();
    }
    if (btnA) {
      paused = !paused;
      dlnaRenderer.setTransportState(paused ? "PAUSED_PLAYBACK" : "PLAYING");
      mediaPlayer.setPaused(paused);
    }
    if (btnB) {
      castServer.stopMjpegPull();
      if (mediaPlayer.isActive()) mediaPlayer.stop();
      renderer.clearFrame();
      hasActiveFrame = false;
      paused = false;
      dlnaRenderer.setTransportState("STOPPED");
    }
    if (btnX) {
      renderer.toggleRotation();
    }
    if (btnY) {
      showHud = !showHud;
    }
    if (btnPlus) {
      renderer.cycleAspectFit();
    }
    if (btnMinus) {
      mediaPlayer.toggleTurboScale();
    }
    if (btnL && mediaPlayer.isActive()) {
      const auto m = mediaPlayer.getMetrics();
      if (m.durationSec > 1.0) {
        mediaPlayer.seekTo(std::max(0.0, m.elapsedSec - 15.0));
      }
    }
    if (btnR && mediaPlayer.isActive()) {
      const auto m = mediaPlayer.getMetrics();
      if (m.durationSec > 1.0) {
        mediaPlayer.seekTo(std::min(m.durationSec - 1.0, m.elapsedSec + 15.0));
      }
    }
    if (btnUp) {
      int nextVol = std::min(100, dlnaState.volume + 10);
      dlnaRenderer.setVolume(nextVol);
      mediaPlayer.setVolume(nextVol, false);
    }
    if (btnDown) {
      int nextVol = std::max(0, dlnaState.volume - 10);
      dlnaRenderer.setVolume(nextVol);
      mediaPlayer.setVolume(nextVol, false);
    }

    if (!paused) {
      if (castServer.popLatestFrame(frame, lastJpegSeq)) {
        lastJpegSeq = frame.sequence;
        if (mediaPlayer.isActive()) mediaPlayer.stop();
        if (renderer.uploadJpegFrame(frame.jpegData)) {
          hasActiveFrame = true;
        }
      }
    }

    if (mediaPlayer.popLatestYuvFrame(yuv, lastYuvSeq)) {
      lastYuvSeq = yuv.sequence;
      bool uploaded = false;
      if (yuv.format == aromacast::VideoPixelFormat::Nv12) {
        uploaded = renderer.uploadNv12Frame(
            yuv.width, yuv.height, yuv.yPlane.data(), yuv.uPlane.data());
      } else if (yuv.format == aromacast::VideoPixelFormat::Rgb565) {
        uploaded = renderer.uploadRgb565Frame(
            yuv.width, yuv.height, yuv.yPlane.data(), yuv.width * 2);
      } else if (yuv.format == aromacast::VideoPixelFormat::Rgba32) {
        uploaded = renderer.uploadRgbaFrame(
            yuv.width, yuv.height, yuv.yPlane.data(), yuv.width * 4);
      } else {
        uploaded = renderer.uploadYuvFrame(
            yuv.width, yuv.height, yuv.yPlane.data(), yuv.uPlane.data(), yuv.vPlane.data());
      }
      if (uploaded) {
        hasActiveFrame = true;
      }
    }

    const auto avMetrics = mediaPlayer.getMetrics();
    if (avMetrics.active && (tickCounter % 30) == 0) {
      dlnaRenderer.updatePlaybackClock(avMetrics.elapsedSec, avMetrics.durationSec);
    }

    if (avMetrics.active && !avMetrics.hasVideo && avMetrics.hasAudio) {
      renderer.renderAudioOnly(
          localIp,
          avMetrics.currentUrl,
          avMetrics.statusText,
          avMetrics.elapsedSec,
          avMetrics.durationSec,
          dlnaState.volume,
          paused);
    } else if (hasActiveFrame) {
      std::ostringstream hud;
      if (avMetrics.active) {
        hud << "[" << (avMetrics.decoderName.empty() ? "auto" : avMetrics.decoderName)
            << " | " << renderer.videoBackendLabel();
        if (avMetrics.videoWidth > 0 && avMetrics.videoHeight > 0) {
          hud << " " << avMetrics.videoWidth << "x" << avMetrics.videoHeight;
        }
        if (avMetrics.fps > 0) {
          hud << " " << avMetrics.fps << "fps";
        }
        hud << (avMetrics.turboScale ? " TURBO]" : "]");
      } else {
        hud << "http://" << localIp << ":" << aromacast::AppConfig::kCastPort;
      }
      hud << "  |  " << (paused ? "PAUSADO" : "EN VIVO")
          << "  |  Vol " << dlnaState.volume << "%"
          << "  |  -: Turbo  |  L/R: +/-15s  |  Y: HUD  |  B: Detener";
      renderer.renderFrame(showHud, hud.str());
    } else {
      renderer.renderStandby(
          localIp,
          avMetrics.active ? avMetrics.statusText : dlnaState.transportState,
          dlnaState.currentUri,
          castServer.framesReceived(),
          dlnaState.volume);
    }
  }

  mediaPlayer.shutdown();
  dlnaRenderer.stop();
  castServer.stop();
  renderer.shutdown();
  aromacast::shutdownNetworkSubsystem();
  KPADShutdown();
  WHBLogUdpDeinit();
  WHBProcShutdown();
  return 0;
}
