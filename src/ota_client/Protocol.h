#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>

namespace ota {
constexpr char origin[] = "https://ota.myslenka.net:8443";
constexpr char hostname[] = "ota.myslenka.net";
constexpr int port = 8443;
constexpr char checkInPath[] = "/api/v1/check-in";
constexpr char product[] = "sharp-sen66";
constexpr char hardware[] = "c3-devkitm1-v1";
constexpr char chip[] = "esp32c3";
constexpr char layout[] = "ab-c3-v1";
constexpr char signing[] = "lab-check-only";
constexpr size_t maxBody = 4096;

enum class Result {
  NoOffer, Offered, Rejected, Unauthorized, Conflict, RetryLater, HttpError, NetworkError
};

struct Request {
  char id[37];
  char hash[65];
  char version[33];
  uint32_t build;
  uint32_t slotSize;
  int rssi;
};

struct Decision {
  Decision(Result outcome = Result::NetworkError, uint32_t delay = 0)
      : result(outcome), retryAfter(delay) {}
  Result result;
  uint32_t retryAfter;
  char release[37] = {};
  uint32_t build = 0;
};

bool validHash(const char* hash);
bool serialize(const Request& request, char* buffer, size_t capacity);
Decision decide(const Request& request, int status, const char* body, size_t length,
                uint32_t retryAfter, time_t now, bool locallyAllowed);
const char* description(Result result);
}
