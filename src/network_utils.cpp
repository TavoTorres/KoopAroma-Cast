#include "network_utils.hpp"

#include <arpa/inet.h>
#include <nn/ac.h>
#include <nsysnet/_socket.h>

#include <cstdio>

namespace aromacast {

bool initNetworkSubsystem() {
  nn::ac::Initialize();
  socket_lib_init();
  return true;
}

void shutdownNetworkSubsystem() {
  socket_lib_finish();
  nn::ac::Finalize();
}

std::string getWiiULocalIp() {
  uint32_t ip = 0;
  if (nn::ac::GetAssignedAddress(&ip) && ip != 0) {
    char buf[32] = {0};
    std::snprintf(
        buf,
        sizeof(buf),
        "%u.%u.%u.%u",
        (ip >> 24) & 0xFF,
        (ip >> 16) & 0xFF,
        (ip >> 8) & 0xFF,
        ip & 0xFF);
    return std::string(buf);
  }
  return "0.0.0.0";
}

}  // namespace aromacast
