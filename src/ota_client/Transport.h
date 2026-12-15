#pragma once

#include "Protocol.h"
#include <atomic>

namespace ota {
bool initTransport();
Decision checkIn(const Request& request, const char* token, const std::atomic<bool>& cancel);
}
