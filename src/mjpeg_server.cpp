#include "mjpeg_server.hpp"
#include "config.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#if __has_include(<netinet/tcp.h>)
#include <netinet/tcp.h>
#endif
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace aromacast {

namespace {

void configureLowLatencySocket(int fd) {
  int rcvBuf = 256 * 1024;
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
#ifdef TCP_NODELAY
  int noDelay = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof(noDelay));
#endif
}

ssize_t recvWithTimeout(int fd, void* dst, size_t len, int timeoutMs) {
  fd_set rfds;
  FD_ZERO(&rfds);
  FD_SET(fd, &rfds);
  timeval tv{};
  tv.tv_sec = timeoutMs / 1000;
  tv.tv_usec = (timeoutMs % 1000) * 1000;
  int ready = select(fd + 1, &rfds, nullptr, nullptr, &tv);
  if (ready <= 0 || !FD_ISSET(fd, &rfds)) {
    return -1;
  }
  return recv(fd, dst, len, 0);
}

struct PullThreadArgs {
  MjpegCastServer* self;
  std::string url;
};

constexpr size_t kMaxFrameBytes = 2 * 1024 * 1024;  // 2 MB por fotograma JPEG

bool recvExact(int fd, uint8_t* dst, size_t len) {
  size_t total = 0;
  while (total < len) {
    ssize_t n = recvWithTimeout(fd, dst + total, len - total, 2000);
    if (n <= 0) return false;
    total += static_cast<size_t>(n);
  }
  return true;
}

std::string urlDecode(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size()) {
      char hex[3] = {in[i + 1], in[i + 2], '\0'};
      out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
      i += 2;
    } else if (in[i] == '+') {
      out.push_back(' ');
    } else {
      out.push_back(in[i]);
    }
  }
  return out;
}

bool parseHttpUrl(const std::string& url, std::string& host, uint16_t& port, std::string& path) {
  std::string work = url;
  if (work.rfind("http://", 0) == 0) {
    work = work.substr(7);
  }
  size_t slash = work.find('/');
  std::string hostPort = (slash == std::string::npos) ? work : work.substr(0, slash);
  path = (slash == std::string::npos) ? "/" : work.substr(slash);

  size_t colon = hostPort.find(':');
  if (colon != std::string::npos) {
    host = hostPort.substr(0, colon);
    port = static_cast<uint16_t>(std::atoi(hostPort.substr(colon + 1).c_str()));
  } else {
    host = hostPort;
    port = 80;
  }
  return !host.empty() && port > 0;
}

}  // namespace

MjpegCastServer::~MjpegCastServer() {
  stop();
}

bool MjpegCastServer::start(uint16_t port, const std::string& localIp) {
  if (!AppConfig::kEnableScreenCast) return false;

  port_ = port;
  updateLocalIp(localIp);

  listenFd_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listenFd_ < 0) return false;

  int reuse = 1;
  setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port_);

  if (bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    close(listenFd_);
    listenFd_ = -1;
    return false;
  }

  if (listen(listenFd_, 4) < 0) {
    close(listenFd_);
    listenFd_ = -1;
    return false;
  }

  running_.store(true);
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 256 * 1024);
  if (pthread_create(&worker_, &attr, &MjpegCastServer::acceptThreadEntry, this) == 0) {
    workerStarted_ = true;
  } else {
    running_.store(false);
    close(listenFd_);
    listenFd_ = -1;
    pthread_attr_destroy(&attr);
    return false;
  }
  pthread_attr_destroy(&attr);
  return true;
}

void* MjpegCastServer::acceptThreadEntry(void* arg) {
  auto* self = static_cast<MjpegCastServer*>(arg);
  self->acceptLoop();
  return nullptr;
}

void* MjpegCastServer::pullThreadEntry(void* arg) {
  auto* args = static_cast<PullThreadArgs*>(arg);
  MjpegCastServer* self = args->self;
  std::string url = std::move(args->url);
  delete args;
  self->mjpegPullLoop(std::move(url));
  return nullptr;
}

void MjpegCastServer::updateLocalIp(const std::string& localIp) {
  std::lock_guard<std::mutex> lock(ipMutex_);
  localIp_ = localIp;
}

void MjpegCastServer::stop() {
  stopMjpegPull();
  running_.store(false);
  if (workerStarted_) {
    pthread_join(worker_, nullptr);
    workerStarted_ = false;
  }
  if (listenFd_ >= 0) {
    shutdown(listenFd_, SHUT_RDWR);
    close(listenFd_);
    listenFd_ = -1;
  }
}

void MjpegCastServer::startMjpegPull(const std::string& streamUrl) {
  stopMjpegPull();
  if (streamUrl.empty()) return;
  {
    std::lock_guard<std::mutex> lock(pullUrlMutex_);
    activePullUrl_ = streamUrl;
  }
  pullRunning_.store(true);
  auto* args = new PullThreadArgs{this, streamUrl};
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 256 * 1024);
  if (pthread_create(&pullWorker_, &attr, &MjpegCastServer::pullThreadEntry, args) == 0) {
    pullWorkerStarted_ = true;
  } else {
    delete args;
    pullRunning_.store(false);
  }
  pthread_attr_destroy(&attr);
}

void MjpegCastServer::stopMjpegPull() {
  pullRunning_.store(false);
  if (pullWorkerStarted_) {
    pthread_join(pullWorker_, nullptr);
    pullWorkerStarted_ = false;
  }
  if (pullFd_ >= 0) {
    shutdown(pullFd_, SHUT_RDWR);
    close(pullFd_);
    pullFd_ = -1;
  }
  std::lock_guard<std::mutex> lock(pullUrlMutex_);
  activePullUrl_.clear();
}

std::string MjpegCastServer::activeSourceUrl() {
  std::lock_guard<std::mutex> lock(pullUrlMutex_);
  return activePullUrl_;
}

void MjpegCastServer::mjpegPullLoop(std::string streamUrl) {
  std::string host, path;
  uint16_t port = 8080;
  if (!parseHttpUrl(streamUrl, host, port, path)) {
    pullRunning_.store(false);
    return;
  }

  int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0) {
    pullRunning_.store(false);
    return;
  }
  pullFd_ = fd;

  sockaddr_in remote{};
  remote.sin_family = AF_INET;
  remote.sin_port = htons(port);
  if (inet_pton(AF_INET, host.c_str(), &remote.sin_addr) <= 0) {
    hostent* he = gethostbyname(host.c_str());
    if (!he || !he->h_addr_list[0]) {
      close(fd);
      pullFd_ = -1;
      pullRunning_.store(false);
      return;
    }
    std::memcpy(&remote.sin_addr, he->h_addr_list[0], sizeof(in_addr));
  }

  if (connect(fd, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) < 0) {
    close(fd);
    pullFd_ = -1;
    pullRunning_.store(false);
    return;
  }

  configureLowLatencySocket(fd);

  std::ostringstream req;
  req << "GET " << path << " HTTP/1.1\r\n"
      << "Host: " << host << ":" << port << "\r\n"
      << "User-Agent: KoopAromaCast-WiiU/1.0\r\n"
      << "Connection: keep-alive\r\n\r\n";
  const std::string reqStr = req.str();
  send(fd, reqStr.data(), reqStr.size(), 0);

  clientConnected_.store(true);

  std::vector<uint8_t> ring;
  ring.reserve(512 * 1024);
  std::vector<uint8_t> chunk(16384);
  size_t scanOffset = 0;

  while (pullRunning_.load()) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 250000;
    int ready = select(fd + 1, &rfds, nullptr, nullptr, &tv);
    if (!pullRunning_.load()) break;
    if (ready == 0) continue;
    if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    }

    ssize_t n = recv(fd, chunk.data(), chunk.size(), 0);
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        continue;
      }
      break;
    }
    if (n == 0) break;

    ring.insert(ring.end(), chunk.begin(), chunk.begin() + n);
    if (ring.size() > kMaxFrameBytes) {
      ring.clear();
      scanOffset = 0;
      continue;
    }

    // Buscar marcadores JPEG SOI (FF D8) y EOI (FF D9) en O(N),
    // saltando frames antiguos si llegaron varios juntos para evitar lag acumulado.
    constexpr uint8_t kSoi[2] = {0xFF, 0xD8};
    constexpr uint8_t kEoi[2] = {0xFF, 0xD9};
    bool hasCompleteFrame = false;
    size_t latestSoi = 0;
    size_t latestEoiEnd = 0;
    size_t cursor = 0;

    while (cursor + 4 <= ring.size()) {
      auto soiIt = std::search(
          ring.begin() + static_cast<std::ptrdiff_t>(cursor),
          ring.end(),
          std::begin(kSoi),
          std::end(kSoi));
      if (soiIt == ring.end()) {
        if (!hasCompleteFrame) {
          ring.clear();
          scanOffset = 0;
        }
        break;
      }

      size_t soiIdx = static_cast<size_t>(soiIt - ring.begin());
      size_t eoiSearchStart = std::max(soiIdx + 2, scanOffset);
      if (eoiSearchStart >= ring.size()) {
        if (!hasCompleteFrame && soiIdx > 0) {
          ring.erase(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(soiIdx));
          scanOffset = ring.size() > 1 ? ring.size() - 1 : 0;
        }
        break;
      }

      auto eoiIt = std::search(
          ring.begin() + static_cast<std::ptrdiff_t>(eoiSearchStart),
          ring.end(),
          std::begin(kEoi),
          std::end(kEoi));
      if (eoiIt == ring.end()) {
        if (!hasCompleteFrame) {
          if (soiIdx > 0) {
            ring.erase(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(soiIdx));
          }
          scanOffset = ring.size() > 1 ? ring.size() - 1 : 0;
        }
        break;
      }

      latestSoi = soiIdx;
      latestEoiEnd = static_cast<size_t>(eoiIt - ring.begin()) + 2;
      hasCompleteFrame = true;
      cursor = latestEoiEnd;
      scanOffset = latestEoiEnd;
    }

    if (hasCompleteFrame) {
      std::vector<uint8_t> frame(
          ring.begin() + static_cast<std::ptrdiff_t>(latestSoi),
          ring.begin() + static_cast<std::ptrdiff_t>(latestEoiEnd));
      ring.erase(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(latestEoiEnd));
      scanOffset = 0;
      storeFrame(std::move(frame), "MJPEG Live");
    }
  }

  if (pullFd_ == fd) {
    close(fd);
    pullFd_ = -1;
  }
  pullRunning_.store(false);
}

void MjpegCastServer::acceptLoop() {
  while (running_.load()) {
    int lfd = listenFd_;
    if (lfd < 0) break;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(lfd, &rfds);
    timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 200000;  // 200 ms: evita bloqueo infinito en nsysnet al salir con HOME
    int ready = select(lfd + 1, &rfds, nullptr, nullptr, &tv);
    if (!running_.load()) break;
    if (ready <= 0 || !FD_ISSET(lfd, &rfds)) {
      continue;
    }

    sockaddr_in clientAddr{};
    socklen_t clientLen = sizeof(clientAddr);
    int clientFd = accept(lfd, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
    if (clientFd < 0) {
      continue;
    }

    configureLowLatencySocket(clientFd);
    handleClient(clientFd);
    close(clientFd);
  }
}

void MjpegCastServer::handleClient(int clientFd) {
  std::string rawBuf;
  rawBuf.reserve(4096);
  std::vector<char> tmp(4096);
  size_t headerEnd = std::string::npos;

  while (rawBuf.size() < 8192) {
    ssize_t n = recvWithTimeout(clientFd, tmp.data(), tmp.size(), 2000);
    if (n <= 0) return;
    rawBuf.append(tmp.data(), static_cast<size_t>(n));
    headerEnd = rawBuf.find("\r\n\r\n");
    if (headerEnd != std::string::npos) {
      break;
    }
  }
  if (headerEnd == std::string::npos) return;

  std::string headerBuf = rawBuf.substr(0, headerEnd + 4);
  const size_t bodyStart = headerEnd + 4;

  std::istringstream iss(headerBuf);
  std::string method, path;
  iss >> method >> path;

  if (method == "GET" && (path == "/" || path == "/index.html")) {
    if (AppConfig::kEnableWebSenderUi) {
      sendWebSenderPage(clientFd);
    } else {
      sendOkResponse(clientFd, "KoopAroma Cast receptor activo");
    }
    return;
  }

  if (method == "GET" && path.rfind("/play?url=", 0) == 0) {
    std::string targetUrl = urlDecode(path.substr(10));
    if (!targetUrl.empty()) {
      stopMjpegPull();
      {
        std::lock_guard<std::mutex> lock(webCmdMutex_);
        pendingPlayUrl_ = targetUrl;
        hasPendingPlay_ = true;
        pendingStopAll_ = false;
      }
      sendOkResponse(clientFd, "Iniciando stream H.264 por hardware...");
      return;
    }
  }

  if (method == "GET" && path.rfind("/watch?url=", 0) == 0) {
    std::string targetUrl = urlDecode(path.substr(11));
    startMjpegPull(targetUrl);
    sendOkResponse(clientFd, "Conectando flujo MJPEG...");
    return;
  }

  if (method == "GET" && path == "/stop") {
    stopMjpegPull();
    {
      std::lock_guard<std::mutex> lock(webCmdMutex_);
      pendingPlayUrl_.clear();
      hasPendingPlay_ = false;
      pendingStopAll_ = true;
    }
    sendOkResponse(clientFd, "Flujo detenido");
    return;
  }

  if (method == "POST" && path == "/frame") {
    size_t contentLength = 0;
    std::string line;
    while (std::getline(iss, line)) {
      if (line.rfind("Content-Length:", 0) == 0 || line.rfind("content-length:", 0) == 0) {
        contentLength = static_cast<size_t>(std::strtoul(line.c_str() + 15, nullptr, 10));
      }
    }

    if (contentLength > 0 && contentLength <= kMaxFrameBytes) {
      std::vector<uint8_t> jpeg(contentLength);
      const size_t alreadyRead = std::min(contentLength, rawBuf.size() - bodyStart);
      if (alreadyRead > 0) {
        std::memcpy(jpeg.data(), rawBuf.data() + bodyStart, alreadyRead);
      }
      const size_t remaining = contentLength - alreadyRead;
      if (remaining == 0 || recvExact(clientFd, jpeg.data() + alreadyRead, remaining)) {
        clientConnected_.store(true);
        storeFrame(std::move(jpeg), "Screen Cast HTTP");
        sendOkResponse(clientFd, "OK");
        return;
      }
    }
  }

  sendOkResponse(clientFd, "KoopAroma Cast listo");
}

void MjpegCastServer::sendWebSenderPage(int clientFd) {
  std::string ipCopy;
  {
    std::lock_guard<std::mutex> lock(ipMutex_);
    ipCopy = localIp_;
  }

  std::string h264Card;
  if (AppConfig::kEnableFfmpegAv) {
    h264Card =
        "<div class='box'><h3>1. Stream H.264 / Video en vivo (Hardware h264_wiiu)</h3>"
        "<p style='font-size:13px;color:#cbd5e1'>Envía HTTP MPEG-TS, HLS (.m3u8), MP4 directo o flujo TCP H.264 (OBS/FFmpeg):</p>"
        "<input id='h' type='text' placeholder='http://192.168.1.25:8080/live.ts  o  tcp://192.168.1.25:9000'/>"
        "<button onclick='playHw()'>Reproducir H.264</button>"
        "<button class='sec' onclick='stopStream()'>Detener</button></div>";
  }

  const std::string html =
      "<!doctype html><html lang='es'><head><meta charset='utf-8'/>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'/>"
      "<title>" + std::string(AppConfig::kAppName) + "</title>"
      "<style>body{font-family:system-ui;background:#0f172a;color:#f8fafc;padding:20px;max-width:520px;margin:auto;}"
      ".box{background:#1e293b;padding:16px;border-radius:12px;margin:14px 0;border:1px solid #334155;}"
      "input[type=text]{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #334155;background:#0f172a;color:#fff;margin:8px 0;}"
      "button{background:#009ac7;color:#fff;border:0;padding:11px 16px;border-radius:8px;font-weight:600;cursor:pointer;margin-right:8px;}"
      ".sec{background:#334155;}</style></head><body>"
      "<h2>" + std::string(AppConfig::kAppName) + " en Wii U</h2>"
      "<p style='color:#94a3b8'>Consola lista en <strong>" + ipCopy + "</strong></p>" +
      h264Card +
      "<div class='box'><h3>2. Pantalla en vivo MJPEG (Screen Stream Android)</h3>"
      "<p style='font-size:13px;color:#cbd5e1'>Pega la URL MJPEG de la app Screen Stream over HTTP:</p>"
      "<input id='u' type='text' placeholder='http://192.168.1.25:8080/stream.mjpeg'/>"
      "<button onclick='watch()'>Conectar MJPEG</button>"
      "<button class='sec' onclick='stopStream()'>Detener</button></div>"
      "<div class='box'><h3>3. Enviar foto o captura rápida</h3>"
      "<input id='f' type='file' accept='image/*'/><br/><br/>"
      "<button onclick='sendImg()'>Enviar a Wii U</button></div>"
      "<p id='st' style='font-size:13px;color:#38bdf8'></p>"
      "<script>"
      "async function playHw(){const h=document.getElementById('h').value.trim();if(!h)return;"
      "await fetch('/play?url='+encodeURIComponent(h));document.getElementById('st').textContent='Abriendo H.264 en Wii U: '+h;}"
      "async function watch(){const u=document.getElementById('u').value.trim();if(!u)return;"
      "await fetch('/watch?url='+encodeURIComponent(u));document.getElementById('st').textContent='Conectando MJPEG a '+u;}"
      "async function stopStream(){await fetch('/stop');document.getElementById('st').textContent='Transmisión detenida';}"
      "async function sendImg(){const f=document.getElementById('f').files[0];if(!f)return;"
      "const b=await f.arrayBuffer();await fetch('/frame',{method:'POST',body:b});"
      "document.getElementById('st').textContent='Imagen enviada a la TV';}"
      "</script></body></html>";

  std::ostringstream resp;
  resp << "HTTP/1.1 200 OK\r\n"
       << "Content-Type: text/html; charset=utf-8\r\n"
       << "Content-Length: " << html.size() << "\r\n"
       << "Connection: close\r\n\r\n"
       << html;

  const std::string payload = resp.str();
  send(clientFd, payload.data(), payload.size(), 0);
}

void MjpegCastServer::sendOkResponse(int clientFd, const char* body) {
  std::ostringstream resp;
  resp << "HTTP/1.1 200 OK\r\n"
       << "Content-Type: text/plain\r\n"
       << "Access-Control-Allow-Origin: *\r\n"
       << "Content-Length: " << std::strlen(body) << "\r\n"
       << "Connection: close\r\n\r\n"
       << body;
  const std::string payload = resp.str();
  send(clientFd, payload.data(), payload.size(), 0);
}

void MjpegCastServer::storeFrame(std::vector<uint8_t>&& bytes, const std::string& source) {
  std::lock_guard<std::mutex> lock(frameMutex_);
  latestFrame_.jpegData = std::move(bytes);
  latestFrame_.sequence += 1;
  latestFrame_.sourceLabel = source;
  framesReceived_.fetch_add(1);
}

bool MjpegCastServer::popLatestFrame(FrameSnapshot& outFrame, uint64_t lastSeenSeq) {
  std::lock_guard<std::mutex> lock(frameMutex_);
  if (latestFrame_.sequence == 0 || latestFrame_.sequence == lastSeenSeq) {
    return false;
  }
  outFrame.sequence = latestFrame_.sequence;
  outFrame.sourceLabel = latestFrame_.sourceLabel;
  outFrame.jpegData.swap(latestFrame_.jpegData);
  return true;
}

bool MjpegCastServer::popPendingStreamUrl(std::string& outUrl, bool& outStopRequested) {
  std::lock_guard<std::mutex> lock(webCmdMutex_);
  if (!hasPendingPlay_ && !pendingStopAll_) {
    return false;
  }
  outUrl = std::move(pendingPlayUrl_);
  pendingPlayUrl_.clear();
  outStopRequested = pendingStopAll_;
  hasPendingPlay_ = false;
  pendingStopAll_ = false;
  return true;
}

}  // namespace aromacast
