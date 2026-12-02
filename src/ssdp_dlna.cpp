#include "ssdp_dlna.hpp"
#include "config.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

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
  if (ssdpFd_ >= 0) {
    close(ssdpFd_);
    ssdpFd_ = -1;
  }
  if (httpFd_ >= 0) {
    shutdown(httpFd_, SHUT_RDWR);
    close(httpFd_);
    httpFd_ = -1;
  }
  if (ssdpThread_.joinable()) ssdpThread_.join();
  if (beaconThread_.joinable()) beaconThread_.join();
  if (httpThread_.joinable()) httpThread_.join();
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
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    if (++ticks >= 50) {  // Reanunciar cada 25 segundos en la LAN
      ticks = 0;
      sendSsdpAliveAnnouncement();
    }
  }
}

void DlnaMediaRenderer::ssdpDiscoveryLoop() {
  char buf[1536];
  while (running_.load()) {
    sockaddr_in sender{};
    socklen_t senderLen = sizeof(sender);
    ssize_t n = recvfrom(
        ssdpFd_, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&sender), &senderLen);
    if (n <= 0) continue;
    buf[n] = '\0';

    std::string req(buf);
    if (req.find("M-SEARCH") == std::string::npos) continue;

    if (req.find("MediaRenderer:1") != std::string::npos ||
        req.find("AVTransport:1") != std::string::npos ||
        req.find("RenderingControl:1") != std::string::npos ||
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
    sockaddr_in client{};
    socklen_t len = sizeof(client);
    int fd = accept(httpFd_, reinterpret_cast<sockaddr*>(&client), &len);
    if (fd < 0) continue;
    handleUpnpRequest(fd);
    close(fd);
  }
}

void DlnaMediaRenderer::handleUpnpRequest(int clientFd) {
  std::string req;
  req.reserve(4096);
  char buf[2048];
  size_t expectedBody = 0;
  size_t headerEnd = std::string::npos;

  while (req.size() < 16384) {
    ssize_t n = recv(clientFd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    req.append(buf, static_cast<size_t>(n));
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
  } else if (req.find("SetAVTransportURI") != std::string::npos) {
    std::string uri = decodeXmlEntities(extractXmlTag(req, "CurrentURI"));
    {
      std::lock_guard<std::mutex> lock(stateMutex_);
      state_.currentUri = uri;
      state_.transportState = "PLAYING";
      state_.uriRevision += 1;
      state_.commandRevision += 1;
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
    body =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:GetPositionInfoResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        "<Track>1</Track>"
        "<TrackDuration>" + formatDlnaTime(st.durationSec) + "</TrackDuration>"
        "<TrackMetaData></TrackMetaData>"
        "<TrackURI>" + st.currentUri + "</TrackURI>"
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

std::string DlnaMediaRenderer::formatDlnaTime(double seconds) const {
  int total = std::max(0, static_cast<int>(seconds));
  int h = total / 3600;
  int m = (total % 3600) / 60;
  int s = total % 60;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, m, s);
  return std::string(buf);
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
