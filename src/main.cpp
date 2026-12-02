#include "config.hpp"
#include "mjpeg_server.hpp"
#include "network_utils.hpp"
#include "renderer.hpp"
#include "ssdp_dlna.hpp"
#include "media_player.hpp"

#include <vpad/input.h>
#include <whb/log.h>
#include <whb/log_udp.h>
#include <whb/proc.h>

#include <cstdint>
#include <sstream>
#include <string>

int main(int /*argc*/, char** /*argv*/) {
  WHBProcInit();
  WHBLogUdpInit();
  VPADInit();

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
    WHBProcShutdown();
    return 1;
  }

  aromacast::MediaPlayer mediaPlayer;
  mediaPlayer.initAudio();

  // Al abrir la app, DLNA y Screen Cast quedan inmediatamente activos esperando conexion
  aromacast::MjpegCastServer castServer;
  castServer.start(aromacast::AppConfig::kCastPort, localIp);

  aromacast::DlnaMediaRenderer dlnaRenderer;
  dlnaRenderer.start(aromacast::AppConfig::kUpnpPort, localIp);

  bool showHud = true;
  bool paused = false;
  bool hasActiveFrame = false;
  uint64_t lastJpegSeq = 0;
  aromacast::FrameSnapshot frame;
  uint64_t lastYuvSeq = 0;
  uint64_t lastDlnaUriRev = 0;
  uint64_t lastDlnaCmdRev = 0;
  aromacast::YuvFrameSnapshot yuv;
  uint32_t tickCounter = 0;

  VPADStatus vpad{};
  VPADReadError vpadErr = VPAD_READ_SUCCESS;

  while (WHBProcIsRunning()) {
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

    // Si una app Android/iOS envia una nueva URL por DLNA, iniciar decodificacion automatica
    if (dlnaState.uriRevision != lastDlnaUriRev) {
      lastDlnaUriRev = dlnaState.uriRevision;
      lastDlnaCmdRev = dlnaState.commandRevision;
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

    VPADRead(VPAD_CHAN_0, &vpad, 1, &vpadErr);
    if (vpadErr == VPAD_READ_SUCCESS) {
      if (vpad.trigger & VPAD_BUTTON_A) {
        paused = !paused;
        dlnaRenderer.setTransportState(paused ? "PAUSED_PLAYBACK" : "PLAYING");
        mediaPlayer.setPaused(paused);
      }
      if (vpad.trigger & VPAD_BUTTON_B) {
        castServer.stopMjpegPull();
        if (mediaPlayer.isActive()) mediaPlayer.stop();
        renderer.clearFrame();
        hasActiveFrame = false;
        paused = false;
        dlnaRenderer.setTransportState("STOPPED");
      }
      if (vpad.trigger & VPAD_BUTTON_X) {
        renderer.toggleRotation();
      }
      if (vpad.trigger & VPAD_BUTTON_Y) {
        showHud = !showHud;
      }
      if (vpad.trigger & VPAD_BUTTON_PLUS) {
        renderer.cycleAspectFit();
      }
      if (vpad.trigger & VPAD_BUTTON_UP) {
        int nextVol = dlnaState.volume + 10;
        dlnaRenderer.setVolume(nextVol);
        mediaPlayer.setVolume(nextVol, false);
      }
      if (vpad.trigger & VPAD_BUTTON_DOWN) {
        int nextVol = dlnaState.volume - 10;
        dlnaRenderer.setVolume(nextVol);
        mediaPlayer.setVolume(nextVol, false);
      }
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
          avMetrics.elapsedSec,
          avMetrics.durationSec,
          dlnaState.volume,
          paused);
    } else if (hasActiveFrame) {
      std::ostringstream hud;
      hud << (avMetrics.active ? "DLNA A/V" : ("http://" + localIp + ":" + std::to_string(aromacast::AppConfig::kCastPort)))
          << "  |  " << (paused ? "PAUSADO" : "EN VIVO")
          << "  |  Vol " << dlnaState.volume << "%"
          << "  |  Rot " << renderer.rotationDegrees()
          << "  |  " << renderer.aspectLabel()
          << "  |  Y: Ocultar HUD  |  B: Detener";
      renderer.renderFrame(showHud, hud.str());
    } else {
      renderer.renderStandby(
          localIp,
          avMetrics.active ? avMetrics.statusText : dlnaState.transportState,
          dlnaState.currentUri,
          castServer.framesReceived());
    }
  }

  mediaPlayer.shutdown();
  dlnaRenderer.stop();
  castServer.stop();
  renderer.shutdown();
  aromacast::shutdownNetworkSubsystem();
  WHBLogUdpDeinit();
  WHBProcShutdown();
  return 0;
}
