#include "ssdp_dlna.hpp"
#include "config.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <vector>

namespace aromacast {

namespace {

constexpr const char* kSsdpMulticastIp = "239.255.255.250";
constexpr uint16_t kSsdpPort = 1900;

}  // namespace

DlnaMediaRenderer::~DlnaMediaRenderer() {
  stop();
}

void DlnaMediaRenderer::updateLocalIp(const std::string& localIp) {
  {
    std::lock_guard<std::mutex> lock(ipMutex_);
    localIp_ = localIp;
  }
  if (running_.load() && localIp != "0.0.0.0" && !localIp.empty()) {
    sendSsdpAliveAnnouncement();
  }
}

bool DlnaMediaRenderer::start(uint16_t upnpPort, const std::string& localIp) {
  if (!AppConfig::kEnableDlnaRenderer) return false;

  upnpPort_ = upnpPort;
  {
    std::lock_guard<std::mutex> lock(ipMutex_);
    localIp_ = localIp;
  }

  // 1. Socket UDP multicast SSDP
  ssdpFd_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (ssdpFd_ < 0) return false;

  int reuse = 1;
  setsockopt(ssdpFd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  timeval ssdpTv{};
  ssdpTv.tv_sec = 1;
  ssdpTv.tv_usec = 0;
  setsockopt(ssdpFd_, SOL_SOCKET, SO_RCVTIMEO, &ssdpTv, sizeof(ssdpTv));

  sockaddr_in ssdpAddr{};
  ssdpAddr.sin_family = AF_INET;
  ssdpAddr.sin_addr.s_addr = htonl(INADDR_ANY);
  ssdpAddr.sin_port = htons(kSsdpPort);
  bind(ssdpFd_, reinterpret_cast<sockaddr*>(&ssdpAddr), sizeof(ssdpAddr));

  ip_mreq mreq{};
  mreq.imr_multiaddr.s_addr = inet_addr(kSsdpMulticastIp);
  mreq.imr_interface.s_addr = htonl(INADDR_ANY);
  setsockopt(ssdpFd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

  // 2. Socket TCP HTTP para XML/SOAP UPnP
  httpFd_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (httpFd_ < 0) {
    close(ssdpFd_);
    ssdpFd_ = -1;
    return false;
  }

  setsockopt(httpFd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  setsockopt(httpFd_, SOL_SOCKET, SO_RCVTIMEO, &ssdpTv, sizeof(ssdpTv));

  sockaddr_in httpAddr{};
  httpAddr.sin_family = AF_INET;
  httpAddr.sin_addr.s_addr = htonl(INADDR_ANY);
  httpAddr.sin_port = htons(upnpPort_);
  if (bind(httpFd_, reinterpret_cast<sockaddr*>(&httpAddr), sizeof(httpAddr)) < 0 ||
      listen(httpFd_, 8) < 0) {
    close(httpFd_);
    close(ssdpFd_);
    httpFd_ = -1;
    ssdpFd_ = -1;
    return false;
  }

  running_.store(true);
  ssdpThread_ = std::thread(&DlnaMediaRenderer::ssdpDiscoveryLoop, this);
  beaconThread_ = std::thread(&DlnaMediaRenderer::ssdpBeaconLoop, this);
  httpThread_ = std::thread(&DlnaMediaRenderer::upnpHttpLoop, this);
  sendSsdpAliveAnnouncement();
  return true;
}

void DlnaMediaRenderer::stop() {
  running_.store(false);
  if (ssdpThread_.joinable()) ssdpThread_.join();
  if (beaconThread_.joinable()) beaconThread_.join();
  if (httpThread_.joinable()) httpThread_.join();
  if (ssdpFd_ >= 0) {
    close(ssdpFd_);
    ssdpFd_ = -1;
  }
  if (httpFd_ >= 0) {
    shutdown(httpFd_, SHUT_RDWR);
    close(httpFd_);
    httpFd_ = -1;
  }
}

void DlnaMediaRenderer::sendSsdpAliveAnnouncement() {
  if (ssdpFd_ < 0) return;

  std::string ipCopy;
  {
    std::lock_guard<std::mutex> lock(ipMutex_);
    ipCopy = localIp_;
  }
  if (ipCopy.empty() || ipCopy == "0.0.0.0") return;

  sockaddr_in mcast{};
  mcast.sin_family = AF_INET;
  mcast.sin_addr.s_addr = inet_addr(kSsdpMulticastIp);
  mcast.sin_port = htons(kSsdpPort);

  const char* targets[] = {
      "upnp:rootdevice",
      "urn:schemas-upnp-org:device:MediaRenderer:1",
      "urn:schemas-upnp-org:service:AVTransport:1",
      "urn:schemas-upnp-org:service:RenderingControl:1",
      "urn:schemas-upnp-org:service:ConnectionManager:1",
  };

  for (const char* nt : targets) {
    std::ostringstream notify;
    notify << "NOTIFY * HTTP/1.1\r\n"
           << "HOST: 239.255.255.250:1900\r\n"
           << "CACHE-CONTROL: max-age=1800\r\n"
           << "LOCATION: http://" << ipCopy << ":" << upnpPort_ << "/description.xml\r\n"
           << "NT: " << nt << "\r\n"
           << "NTS: ssdp:alive\r\n"
           << "SERVER: WiiU-Aroma/1.0 UPnP/1.0 " << AppConfig::kAppName << "/" << AppConfig::kVersion << "\r\n"
           << "USN: uuid:" << AppConfig::kDeviceUuid << "::" << nt << "\r\n\r\n";
    const std::string payload = notify.str();
    sendto(
        ssdpFd_,
        payload.data(),
        payload.size(),
        0,
        reinterpret_cast<sockaddr*>(&mcast),
        sizeof(mcast));
  }
}

void DlnaMediaRenderer::ssdpBeaconLoop() {
  int ticks = 0;
  while (running_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (++ticks >= 250) {  // Reanunciar cada 25 segundos en la LAN
      ticks = 0;
      sendSsdpAliveAnnouncement();
    }
  }
}

void DlnaMediaRenderer::ssdpDiscoveryLoop() {
  std::vector<char> buf(1536);
  while (running_.load()) {
    int sfd = ssdpFd_;
    if (sfd < 0) break;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sfd, &rfds);
    timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 200000;
    int ready = select(sfd + 1, &rfds, nullptr, nullptr, &tv);
    if (!running_.load()) break;
    if (ready <= 0 || !FD_ISSET(sfd, &rfds)) continue;

    sockaddr_in sender{};
    socklen_t senderLen = sizeof(sender);
    ssize_t n = recvfrom(
        sfd, buf.data(), buf.size() - 1, 0, reinterpret_cast<sockaddr*>(&sender), &senderLen);
    if (n <= 0) continue;
    buf[static_cast<size_t>(n)] = '\0';

    std::string req(buf.data(), static_cast<size_t>(n));
    if (req.find("M-SEARCH") == std::string::npos) continue;

    if (req.find("MediaRenderer:1") != std::string::npos ||
        req.find("AVTransport:1") != std::string::npos ||
        req.find("RenderingControl:1") != std::string::npos ||
        req.find("ConnectionManager:1") != std::string::npos ||
        req.find("ssdp:all") != std::string::npos ||
        req.find("upnp:rootdevice") != std::string::npos) {
      std::string ipCopy;
      {
        std::lock_guard<std::mutex> lock(ipMutex_);
        ipCopy = localIp_;
      }
      if (ipCopy.empty() || ipCopy == "0.0.0.0") continue;

      const char* replyTypes[] = {
          "urn:schemas-upnp-org:device:MediaRenderer:1",
          "urn:schemas-upnp-org:service:AVTransport:1",
          "urn:schemas-upnp-org:service:ConnectionManager:1",
      };

      for (const char* st : replyTypes) {
        std::ostringstream reply;
        reply << "HTTP/1.1 200 OK\r\n"
              << "CACHE-CONTROL: max-age=1800\r\n"
              << "EXT:\r\n"
              << "LOCATION: http://" << ipCopy << ":" << upnpPort_ << "/description.xml\r\n"
              << "SERVER: WiiU-Aroma/1.0 UPnP/1.0 " << AppConfig::kAppName << "/" << AppConfig::kVersion << "\r\n"
              << "ST: " << st << "\r\n"
              << "USN: uuid:" << AppConfig::kDeviceUuid << "::" << st << "\r\n\r\n";

        const std::string payload = reply.str();
        sendto(
            ssdpFd_,
            payload.data(),
            payload.size(),
            0,
            reinterpret_cast<sockaddr*>(&sender),
            senderLen);
      }
    }
  }
}

void DlnaMediaRenderer::upnpHttpLoop() {
  while (running_.load()) {
    int hfd = httpFd_;
    if (hfd < 0) break;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(hfd, &rfds);
    timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 200000;
    int ready = select(hfd + 1, &rfds, nullptr, nullptr, &tv);
    if (!running_.load()) break;
    if (ready <= 0 || !FD_ISSET(hfd, &rfds)) continue;

    sockaddr_in client{};
    socklen_t len = sizeof(client);
    int fd = accept(hfd, reinterpret_cast<sockaddr*>(&client), &len);
    if (fd < 0) continue;
    timeval rtv{};
    rtv.tv_sec = 2;
    rtv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    handleUpnpRequest(fd);
    close(fd);
  }
}

void DlnaMediaRenderer::handleUpnpRequest(int clientFd) {
  std::string req;
  req.reserve(4096);
  std::vector<char> buf(2048);
  size_t expectedBody = 0;
  size_t headerEnd = std::string::npos;

  while (req.size() < 16384) {
    ssize_t n = recv(clientFd, buf.data(), buf.size(), 0);
    if (n <= 0) break;
    req.append(buf.data(), static_cast<size_t>(n));
    if (headerEnd == std::string::npos) {
      headerEnd = req.find("\r\n\r\n");
      if (headerEnd != std::string::npos) {
        size_t clPos = req.find("Content-Length:");
        if (clPos == std::string::npos) clPos = req.find("content-length:");
        if (clPos != std::string::npos && clPos < headerEnd) {
          expectedBody = static_cast<size_t>(std::strtoul(req.c_str() + clPos + 15, nullptr, 10));
        }
      }
    }
    if (headerEnd != std::string::npos && req.size() >= headerEnd + 4 + expectedBody) {
      break;
    }
  }

  if (req.empty()) return;

  std::string body;

  if (req.find("GET /description.xml") != std::string::npos) {
    body = buildDeviceDescriptionXml();
  } else if (req.find("GET /AVTransport/scpd.xml") != std::string::npos) {
    body = buildAvTransportScpdXml();
  } else if (req.find("GET /RenderingControl/scpd.xml") != std::string::npos) {
    body = buildRenderingControlScpdXml();
  } else if (req.find("GET /ConnectionManager/scpd.xml") != std::string::npos) {
    body = buildConnectionManagerScpdXml();
  } else if (req.find("#GetProtocolInfo") != std::string::npos) {
    // Anunciar exclusivamente codecs soportados por hardware/software de Wii U (H.264/AVC + AAC/MP3/FLAC/JPEG)
    // para que apps como BubbleUPnP, Jellyfin o Web Video Caster NO envien HEVC/H.265 ni VP9.
    const std::string sinkProtocols =
        "http-get:*:video/mp4:DLNA.ORG_PN=AVC_MP4_HP_HD_AAC;DLNA.ORG_OP=01,"
        "http-get:*:video/mp4:*,"
        "http-get:*:video/x-matroska:*,"
        "http-get:*:video/mpeg:*,"
        "http-get:*:video/mp2t:*,"
        "http-get:*:application/vnd.apple.mpegurl:*,"
        "http-get:*:audio/mpeg:*,"
        "http-get:*:audio/mp4:*,"
        "http-get:*:audio/aac:*,"
        "http-get:*:audio/flac:*,"
        "http-get:*:image/jpeg:*";
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:GetProtocolInfoResponse xmlns:u=\"urn:schemas-upnp-org:service:ConnectionManager:1\">"
        "<Source></Source><Sink>" + sinkProtocols + "</Sink>"
        "</u:GetProtocolInfoResponse></s:Body></s:Envelope>";
  } else if (req.find("#GetCurrentConnectionIDs") != std::string::npos) {
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:GetCurrentConnectionIDsResponse xmlns:u=\"urn:schemas-upnp-org:service:ConnectionManager:1\">"
        "<ConnectionIDs>0</ConnectionIDs>"
        "</u:GetCurrentConnectionIDsResponse></s:Body></s:Envelope>";
  } else if (req.find("#GetCurrentConnectionInfo") != std::string::npos) {
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:GetCurrentConnectionInfoResponse xmlns:u=\"urn:schemas-upnp-org:service:ConnectionManager:1\">"
        "<RcsID>0</RcsID><AVTransportID>0</AVTransportID>"
        "<ProtocolInfo></ProtocolInfo><PeerConnectionManager></PeerConnectionManager>"
        "<PeerConnectionID>-1</PeerConnectionID><Direction>Input</Direction><Status>OK</Status>"
        "</u:GetCurrentConnectionInfoResponse></s:Body></s:Envelope>";
  } else if (req.find("SetNextAVTransportURI") != std::string::npos) {
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:SetNextAVTransportURIResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/>"
        "</s:Body></s:Envelope>";
  } else if (req.find("SetAVTransportURI") != std::string::npos) {
    std::string uri = decodeXmlEntities(extractXmlTag(req, "CurrentURI"));
    if (!uri.empty()) {
      std::lock_guard<std::mutex> lock(stateMutex_);
      const bool sameActiveUri = (uri == state_.currentUri && state_.transportState == "PLAYING");
      if (!sameActiveUri) {
        state_.currentUri = uri;
        state_.transportState = "PLAYING";
        state_.uriRevision += 1;
        state_.commandRevision += 1;
      }
    }
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:SetAVTransportURIResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/>"
        "</s:Body></s:Envelope>";
  } else if (req.find("#Play") != std::string::npos) {
    setTransportState("PLAYING");
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:PlayResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/></s:Body></s:Envelope>";
  } else if (req.find("#Pause") != std::string::npos) {
    setTransportState("PAUSED_PLAYBACK");
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:PauseResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/></s:Body></s:Envelope>";
  } else if (req.find("#Stop") != std::string::npos) {
    setTransportState("STOPPED");
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:StopResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/></s:Body></s:Envelope>";
  } else if (req.find("#Seek") != std::string::npos) {
    std::string target = extractXmlTag(req, "Target");
    double targetSec = parseDlnaTime(target);
    if (targetSec >= 0.0) {
      std::lock_guard<std::mutex> lock(stateMutex_);
      state_.seekTargetSec = targetSec;
      state_.seekRevision += 1;
    }
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:SeekResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/></s:Body></s:Envelope>";
  } else if (req.find("#GetMediaInfo") != std::string::npos) {
    DlnaMediaState st = getState();
    const std::string safeUri = escapeXmlEntities(st.currentUri);
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:GetMediaInfoResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        "<NrTracks>1</NrTracks>"
        "<MediaDuration>" + formatDlnaTime(st.durationSec) + "</MediaDuration>"
        "<CurrentURI>" + safeUri + "</CurrentURI>"
        "<CurrentURIMetaData></CurrentURIMetaData>"
        "<NextURI></NextURI><NextURIMetaData></NextURIMetaData>"
        "<PlayMedium>NETWORK</PlayMedium><RecordMedium>NOT_IMPLEMENTED</RecordMedium>"
        "<WriteStatus>NOT_IMPLEMENTED</WriteStatus>"
        "</u:GetMediaInfoResponse></s:Body></s:Envelope>";
  } else if (req.find("#GetTransportInfo") != std::string::npos) {
    DlnaMediaState st = getState();
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:GetTransportInfoResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        "<CurrentTransportState>" + st.transportState + "</CurrentTransportState>"
        "<CurrentTransportStatus>OK</CurrentTransportStatus><CurrentSpeed>1</CurrentSpeed>"
        "</u:GetTransportInfoResponse></s:Body></s:Envelope>";
  } else if (req.find("#GetPositionInfo") != std::string::npos) {
    DlnaMediaState st = getState();
    const std::string safeUri = escapeXmlEntities(st.currentUri);
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:GetPositionInfoResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        "<Track>1</Track>"
        "<TrackDuration>" + formatDlnaTime(st.durationSec) + "</TrackDuration>"
        "<TrackMetaData></TrackMetaData>"
        "<TrackURI>" + safeUri + "</TrackURI>"
        "<RelTime>" + formatDlnaTime(st.elapsedSec) + "</RelTime>"
        "<AbsTime>" + formatDlnaTime(st.elapsedSec) + "</AbsTime>"
        "<RelCount>0</RelCount><AbsCount>0</AbsCount>"
        "</u:GetPositionInfoResponse></s:Body></s:Envelope>";
  } else if (req.find("#SetVolume") != std::string::npos) {
    std::string volStr = extractXmlTag(req, "DesiredVolume");
    if (!volStr.empty()) {
      setVolume(std::atoi(volStr.c_str()));
    }
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:SetVolumeResponse xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\"/></s:Body></s:Envelope>";
  } else if (req.find("#GetVolume") != std::string::npos) {
    DlnaMediaState st = getState();
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:GetVolumeResponse xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\">"
        "<CurrentVolume>" + std::to_string(st.volume) + "</CurrentVolume>"
        "</u:GetVolumeResponse></s:Body></s:Envelope>";
  } else if (req.find("#SetMute") != std::string::npos) {
    std::string muteStr = extractXmlTag(req, "DesiredMute");
    {
      std::lock_guard<std::mutex> lock(stateMutex_);
      state_.muted = (muteStr == "1" || muteStr == "true");
      state_.commandRevision += 1;
    }
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:SetMuteResponse xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\"/></s:Body></s:Envelope>";
  } else if (req.find("#GetMute") != std::string::npos) {
    DlnaMediaState st = getState();
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:GetMuteResponse xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\">"
        "<CurrentMute>" + std::string(st.muted ? "1" : "0") + "</CurrentMute>"
        "</u:GetMuteResponse></s:Body></s:Envelope>";
  } else {
    body = buildDeviceDescriptionXml();
  }

  std::ostringstream resp;
  resp << "HTTP/1.1 200 OK\r\n"
       << "Content-Type: text/xml; charset=utf-8\r\n"
       << "Content-Length: " << body.size() << "\r\n"
       << "Connection: close\r\n\r\n"
       << body;

  const std::string out = resp.str();
  send(clientFd, out.data(), out.size(), 0);
}

std::string DlnaMediaRenderer::buildDeviceDescriptionXml() const {
  std::ostringstream xml;
  xml << "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
      << "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
      << "<specVersion><major>1</major><minor>0</minor></specVersion>"
      << "<device>"
      << "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
      << "<friendlyName>" << AppConfig::kDlnaFriendlyName << "</friendlyName>"
      << "<manufacturer>" << AppConfig::kAuthor << "</manufacturer>"
      << "<modelName>Nintendo Wii U (Aroma)</modelName>"
      << "<UDN>uuid:" << AppConfig::kDeviceUuid << "</UDN>"
      << "<serviceList>"
      << "<service>"
      << "<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
      << "<serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>"
      << "<SCPDURL>/AVTransport/scpd.xml</SCPDURL>"
      << "<controlURL>/AVTransport/control</controlURL>"
      << "<eventSubURL>/AVTransport/event</eventSubURL>"
      << "</service>"
      << "<service>"
      << "<serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>"
      << "<serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>"
      << "<SCPDURL>/RenderingControl/scpd.xml</SCPDURL>"
      << "<controlURL>/RenderingControl/control</controlURL>"
      << "<eventSubURL>/RenderingControl/event</eventSubURL>"
      << "</service>"
      << "<service>"
      << "<serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>"
      << "<serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>"
      << "<SCPDURL>/ConnectionManager/scpd.xml</SCPDURL>"
      << "<controlURL>/ConnectionManager/control</controlURL>"
      << "<eventSubURL>/ConnectionManager/event</eventSubURL>"
      << "</service>"
      << "</serviceList></device></root>";
  return xml.str();
}

std::string DlnaMediaRenderer::buildAvTransportScpdXml() const {
  return "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
         "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
         "<specVersion><major>1</major><minor>0</minor></specVersion>"
         "<actionList>"
         "<action><name>SetAVTransportURI</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "<argument><name>CurrentURI</name><direction>in</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
         "<argument><name>CurrentURIMetaData</name><direction>in</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>Play</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "<argument><name>Speed</name><direction>in</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>Pause</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>Stop</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>Seek</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "<argument><name>Unit</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_SeekMode</relatedStateVariable></argument>"
         "<argument><name>Target</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_SeekTarget</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>GetMediaInfo</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "<argument><name>MediaDuration</name><direction>out</direction><relatedStateVariable>CurrentTrackDuration</relatedStateVariable></argument>"
         "<argument><name>CurrentURI</name><direction>out</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>GetTransportInfo</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "<argument><name>CurrentTransportState</name><direction>out</direction><relatedStateVariable>TransportState</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>GetPositionInfo</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "<argument><name>TrackDuration</name><direction>out</direction><relatedStateVariable>CurrentTrackDuration</relatedStateVariable></argument>"
         "<argument><name>RelTime</name><direction>out</direction><relatedStateVariable>RelativeTimePosition</relatedStateVariable></argument>"
         "</argumentList></action>"
         "</actionList>"
         "<serviceStateTable>"
         "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_SeekMode</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_SeekTarget</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>AVTransportURI</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>AVTransportURIMetaData</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>TransportPlaySpeed</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>TransportState</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>CurrentTrackDuration</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>RelativeTimePosition</name><dataType>string</dataType></stateVariable>"
         "</serviceStateTable></scpd>";
}

std::string DlnaMediaRenderer::buildRenderingControlScpdXml() const {
  return "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
         "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
         "<specVersion><major>1</major><minor>0</minor></specVersion>"
         "<actionList>"
         "<action><name>GetVolume</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
         "<argument><name>CurrentVolume</name><direction>out</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>SetVolume</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
         "<argument><name>DesiredVolume</name><direction>in</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>GetMute</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
         "<argument><name>CurrentMute</name><direction>out</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>SetMute</name><argumentList>"
         "<argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
         "<argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
         "<argument><name>DesiredMute</name><direction>in</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
         "</argumentList></action>"
         "</actionList>"
         "<serviceStateTable>"
         "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>Volume</name><dataType>ui2</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>Mute</name><dataType>boolean</dataType></stateVariable>"
         "</serviceStateTable></scpd>";
}

std::string DlnaMediaRenderer::buildConnectionManagerScpdXml() const {
  return "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
         "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
         "<specVersion><major>1</major><minor>0</minor></specVersion>"
         "<actionList>"
         "<action><name>GetProtocolInfo</name><argumentList>"
         "<argument><name>Source</name><direction>out</direction><relatedStateVariable>SourceProtocolInfo</relatedStateVariable></argument>"
         "<argument><name>Sink</name><direction>out</direction><relatedStateVariable>SinkProtocolInfo</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>GetCurrentConnectionIDs</name><argumentList>"
         "<argument><name>ConnectionIDs</name><direction>out</direction><relatedStateVariable>CurrentConnectionIDs</relatedStateVariable></argument>"
         "</argumentList></action>"
         "<action><name>GetCurrentConnectionInfo</name><argumentList>"
         "<argument><name>ConnectionID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_ConnectionID</relatedStateVariable></argument>"
         "<argument><name>Status</name><direction>out</direction><relatedStateVariable>A_ARG_TYPE_ConnectionStatus</relatedStateVariable></argument>"
         "</argumentList></action>"
         "</actionList>"
         "<serviceStateTable>"
         "<stateVariable sendEvents=\"no\"><name>SourceProtocolInfo</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>SinkProtocolInfo</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>CurrentConnectionIDs</name><dataType>string</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionID</name><dataType>i4</dataType></stateVariable>"
         "<stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_ConnectionStatus</name><dataType>string</dataType></stateVariable>"
         "</serviceStateTable></scpd>";
}

std::string DlnaMediaRenderer::extractXmlTag(const std::string& xml, const std::string& tag) const {
  const std::string open = "<" + tag + ">";
  const std::string close = "</" + tag + ">";
  size_t a = xml.find(open);
  size_t b = xml.find(close);
  if (a == std::string::npos || b == std::string::npos || b <= a) return "";
  return xml.substr(a + open.size(), b - (a + open.size()));
}

std::string DlnaMediaRenderer::decodeXmlEntities(const std::string& in) const {
  std::string out = in;
  auto replaceAll = [&](const std::string& from, const std::string& to) {
    size_t pos = 0;
    while ((pos = out.find(from, pos)) != std::string::npos) {
      out.replace(pos, from.size(), to);
      pos += to.size();
    }
  };
  replaceAll("&amp;", "&");
  replaceAll("&lt;", "<");
  replaceAll("&gt;", ">");
  replaceAll("&quot;", "\"");
  replaceAll("&apos;", "'");
  return out;
}

std::string DlnaMediaRenderer::escapeXmlEntities(const std::string& in) const {
  std::string out;
  out.reserve(in.size() + 16);
  for (char c : in) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

std::string DlnaMediaRenderer::formatDlnaTime(double seconds) const {
  int total = std::max(0, static_cast<int>(seconds));
  int h = total / 3600;
  int m = (total % 3600) / 60;
  int s = total % 60;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, m, s);
  return std::string(buf);
}

double DlnaMediaRenderer::parseDlnaTime(const std::string& hhmmss) const {
  int h = 0, m = 0, s = 0;
  if (std::sscanf(hhmmss.c_str(), "%d:%d:%d", &h, &m, &s) == 3) {
    return std::max(0.0, static_cast<double>(h * 3600 + m * 60 + s));
  }
  if (std::sscanf(hhmmss.c_str(), "%d:%d", &m, &s) == 2) {
    return std::max(0.0, static_cast<double>(m * 60 + s));
  }
  return -1.0;
}

DlnaMediaState DlnaMediaRenderer::getState() {
  std::lock_guard<std::mutex> lock(stateMutex_);
  return state_;
}

void DlnaMediaRenderer::setTransportState(const std::string& nextState) {
  std::lock_guard<std::mutex> lock(stateMutex_);
  state_.transportState = nextState;
  state_.commandRevision += 1;
}

void DlnaMediaRenderer::updatePlaybackClock(double elapsedSec, double durationSec) {
  std::lock_guard<std::mutex> lock(stateMutex_);
  state_.elapsedSec = elapsedSec;
  state_.durationSec = durationSec;
}

void DlnaMediaRenderer::setVolume(int volume) {
  std::lock_guard<std::mutex> lock(stateMutex_);
  state_.volume = std::clamp(volume, 0, 100);
  state_.commandRevision += 1;
}

}  // namespace aromacast
