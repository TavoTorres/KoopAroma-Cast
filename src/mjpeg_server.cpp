#include "mjpeg_server.hpp"
#include "config.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace aromacast {

namespace {

constexpr size_t kMaxFrameBytes = 2 * 1024 * 1024;  // 2 MB por fotograma JPEG

bool recvExact(int fd, uint8_t* dst, size_t len) {
  size_t total = 0;
  while (total < len) {
    ssize_t n = recv(fd, dst + total, len - total, 0);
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
  worker_ = std::thread(&MjpegCastServer::acceptLoop, this);
  return true;
}

void MjpegCastServer::updateLocalIp(const std::string& localIp) {
  std::lock_guard<std::mutex> lock(ipMutex_);
  localIp_ = localIp;
}

void MjpegCastServer::stop() {
  stopMjpegPull();
  running_.store(false);
  if (listenFd_ >= 0) {
    shutdown(listenFd_, SHUT_RDWR);
    close(listenFd_);
    listenFd_ = -1;
  }
  if (worker_.joinable()) {
    worker_.join();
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
  pullWorker_ = std::thread(&MjpegCastServer::mjpegPullLoop, this, streamUrl);
}

void MjpegCastServer::stopMjpegPull() {
  pullRunning_.store(false);
  if (pullFd_ >= 0) {
    shutdown(pullFd_, SHUT_RDWR);
    close(pullFd_);
    pullFd_ = -1;
  }
  if (pullWorker_.joinable()) {
    pullWorker_.join();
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

  std::ostringstream req;
  req << "GET " << path << " HTTP/1.1\r\n"
      << "Host: " << host << ":" << port << "\r\n"
      << "User-Agent: KoopAromaCast-WiiU/1.0\r\n"
      << "Connection: keep-alive\r\n\r\n";
  const std::string reqStr = req.str();
  send(fd, reqStr.data(), reqStr.size(), 0);

  clientConnected_.store(true);

  std::vector<uint8_t> ring;
  ring.reserve(256 * 1024);
  uint8_t chunk[8192];

  while (pullRunning_.load()) {
    ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
    if (n <= 0) break;

    ring.insert(ring.end(), chunk, chunk + n);
    if (ring.size() > kMaxFrameBytes) {
      ring.clear();
      continue;
    }

    // Buscar marcadores JPEG SOI (FF D8) y EOI (FF D9)
    constexpr uint8_t kSoi[2] = {0xFF, 0xD8};
    constexpr uint8_t kEoi[2] = {0xFF, 0xD9};
    while (ring.size() >= 4) {
      auto soi = std::search(ring.begin(), ring.end(), std::begin(kSoi), std::end(kSoi));
      if (soi == ring.end()) {
        ring.clear();
        break;
      }
      auto eoi = std::search(soi + 2, ring.end(), std::begin(kEoi), std::end(kEoi));
      if (eoi == ring.end()) {
        if (soi != ring.begin()) {
          ring.erase(ring.begin(), soi);
        }
        break;
      }

      std::vector<uint8_t> frame(soi, eoi + 2);
      ring.erase(ring.begin(), eoi + 2);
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
    sockaddr_in clientAddr{};
    socklen_t clientLen = sizeof(clientAddr);
    int clientFd = accept(listenFd_, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
    if (clientFd < 0) {
      continue;
    }

    handleClient(clientFd);
    close(clientFd);
  }
}

void MjpegCastServer::handleClient(int clientFd) {
  std::string headerBuf;
  headerBuf.reserve(2048);

  char ch = 0;
  while (headerBuf.size() < 8192) {
    ssize_t n = recv(clientFd, &ch, 1, 0);
    if (n <= 0) return;
    headerBuf.push_back(ch);
    if (headerBuf.size() >= 4 &&
        headerBuf.compare(headerBuf.size() - 4, 4, "\r\n\r\n") == 0) {
      break;
    }
  }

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

  if (method == "GET" && path.rfind("/watch?url=", 0) == 0) {
    std::string targetUrl = urlDecode(path.substr(11));
    startMjpegPull(targetUrl);
    sendOkResponse(clientFd, "Conectando flujo MJPEG...");
    return;
  }

  if (method == "GET" && path == "/stop") {
    stopMjpegPull();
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
      if (recvExact(clientFd, jpeg.data(), contentLength)) {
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

  const std::string html =
      "<!doctype html><html lang='es'><head><meta charset='utf-8'/>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'/>"
      "<title>" + std::string(AppConfig::kAppName) + "</title>"
      "<style>body{font-family:system-ui;background:#0f172a;color:#f8fafc;padding:20px;max-width:480px;margin:auto;}"
      ".box{background:#1e293b;padding:16px;border-radius:12px;margin:14px 0;}"
      "input[type=text]{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #334155;background:#0f172a;color:#fff;margin:8px 0;}"
      "button{background:#009ac7;color:#fff;border:0;padding:11px 16px;border-radius:8px;font-weight:600;cursor:pointer;margin-right:8px;}"
      ".sec{background:#334155;}</style></head><body>"
      "<h2>" + std::string(AppConfig::kAppName) + " en Wii U</h2>"
      "<p style='color:#94a3b8'>Consola detectada en <strong>" + ipCopy + "</strong></p>"
      "<div class='box'><h3>1. Pantalla en vivo (Screen Stream Android)</h3>"
      "<p style='font-size:13px;color:#cbd5e1'>Pega la URL MJPEG de la app Screen Stream over HTTP:</p>"
      "<input id='u' type='text' placeholder='http://192.168.1.25:8080/stream.mjpeg'/>"
      "<button onclick='watch()'>Conectar en vivo</button>"
      "<button class='sec' onclick='stopStream()'>Detener</button></div>"
      "<div class='box'><h3>2. Enviar foto o captura rápida</h3>"
      "<input id='f' type='file' accept='image/*'/><br/><br/>"
      "<button onclick='sendImg()'>Enviar a Wii U</button></div>"
      "<p id='st' style='font-size:13px;color:#38bdf8'></p>"
      "<script>"
      "async function watch(){const u=document.getElementById('u').value.trim();if(!u)return;"
      "await fetch('/watch?url='+encodeURIComponent(u));document.getElementById('st').textContent='Conectando a '+u;}"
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
  outFrame = latestFrame_;
  return true;
}

}  // namespace aromacast
