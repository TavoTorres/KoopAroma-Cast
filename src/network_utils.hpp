#pragma once

#include <string>

namespace aromacast {

bool initNetworkSubsystem();
void shutdownNetworkSubsystem();
std::string getWiiULocalIp();

}  // namespace aromacast
