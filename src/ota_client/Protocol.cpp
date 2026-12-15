#include "Protocol.h"

#include <ArduinoJson.h>
#include <cstdio>
#include <cstring>

namespace ota {
namespace {
struct JsonInput {
  const char* bytes;
  size_t remaining;
  int peek() const { return remaining ? static_cast<unsigned char>(*bytes) : -1; }
  int read() {
    if (!remaining) return -1;
    --remaining;
    return static_cast<unsigned char>(*bytes++);
  }
  size_t readBytes(char* buffer, size_t count) {
    if (count > remaining) count = remaining;
    memcpy(buffer, bytes, count);
    remaining -= count;
    bytes += count;
    return count;
  }
  bool finished() {
    while (remaining && strchr(" \t\r\n", peek()) && peek() != 0) read();
    return !remaining;
  }
};

bool hex(char ch) {
  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
}

bool uuid(const char* id) {
  if (!id || strlen(id) != 36 || id[14] != '4' || !strchr("89ab", id[19])) return false;
  for (size_t i = 0; i < 36; ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (id[i] != '-') return false;
    } else if (!hex(id[i])) {
      return false;
    }
  }
  return true;
}

bool equals(JsonVariantConst field, const char* expected) {
  return field.is<const char*>() && field.as<JsonString>().size() == strlen(expected) &&
         !memcmp(field.as<const char*>(), expected, strlen(expected));
}

bool textField(JsonVariantConst field, size_t length) {
  return field.is<const char*>() && field.as<JsonString>().size() == length &&
         strlen(field.as<const char*>()) == length;
}

int digits(const char* text, size_t length) {
  int value = 0;
  while (length--) {
    if (*text < '0' || *text > '9') return -1;
    value = value * 10 + *text++ - '0';
  }
  return value;
}

// Convert UTC without depending on the process timezone or normalizing invalid dates.
bool futureUtc(JsonVariantConst field, time_t now) {
  const char* value = field.as<const char*>();
  if (!value) return false;
  const size_t length = field.as<JsonString>().size();
  if (length < 20 || length > 35 || strlen(value) != length ||
      value[4] != '-' || value[7] != '-' || value[10] != 'T' ||
      value[13] != ':' || value[16] != ':') return false;
  size_t end = 19;
  if (value[end] == '.') {
    const size_t first = ++end;
    while (value[end] >= '0' && value[end] <= '9') ++end;
    if (end == first) return false;
  }
  if (strcmp(value + end, "Z") && strcmp(value + end, "+00:00")) return false;

  const int year = digits(value, 4), month = digits(value + 5, 2), day = digits(value + 8, 2);
  const int hour = digits(value + 11, 2), minute = digits(value + 14, 2), second = digits(value + 17, 2);
  static constexpr int monthDays[] = {31,28,31,30,31,30,31,31,30,31,30,31};
  const auto leap = [](int y) { return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0); };
  if (year < 2026 || month < 1 || month > 12 || day < 1 ||
      day > monthDays[month - 1] + (month == 2 && leap(year)) ||
      hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) return false;
  const auto leapDays = [](int y) { return y / 4 - y / 100 + y / 400; };
  int days = (year - 1970) * 365 + leapDays(year - 1) - leapDays(1969) + day - 1;
  for (int m = 1; m < month; ++m) days += monthDays[m - 1] + (m == 2 && leap(year));
  return int64_t(days) * 86400 + hour * 3600 + minute * 60 + second > now;
}
}

bool validHash(const char* hash) {
  if (!hash || strlen(hash) != 64) return false;
  for (size_t i = 0; i < 64; ++i) if (!hex(hash[i])) return false;
  return true;
}

bool serialize(const Request& request, char* buffer, size_t capacity) {
  JsonDocument doc;
  doc["request_id"] = request.id;
  auto firmware = doc["firmware"].to<JsonObject>();
  firmware["build"] = request.build;
  firmware["sha256"] = request.hash;
  if (request.version[0]) firmware["version"] = request.version;
  doc["ota_slot_size"] = request.slotSize;
  if (request.rssi >= -127 && request.rssi <= 0) doc["rssi"] = request.rssi;
  doc["events"].to<JsonArray>();
  return !doc.overflowed() && measureJson(doc) < capacity && serializeJson(doc, buffer, capacity);
}

Decision decide(const Request& request, int status, const char* body, size_t length,
                uint32_t retryAfter, time_t now, bool locallyAllowed) {
  if (!status) return {Result::NetworkError};
  if (status == 401) return {Result::Unauthorized};
  if (status == 409 || status == 422) return {Result::Conflict};
  if (status == 429 || status == 503) return {Result::RetryLater, retryAfter};
  if (status != 200) return {Result::HttpError};

  const Decision rejected{Result::Rejected};
  JsonDocument doc;
  JsonInput input{body, length};
  if (!length || length > maxBody ||
      deserializeJson(doc, input, DeserializationOption::NestingLimit(12)) || !input.finished() ||
      !equals(doc["request_id"], request.id)) return rejected;
  const JsonVariantConst offer = doc["ota"];
  if (offer.isUnbound()) return rejected;
  if (offer.isNull()) return {Result::NoOffer};
  if (!locallyAllowed || !offer.is<JsonObjectConst>() || !equals(doc["decision"], "offered")) return rejected;
  for (const char* key : {"offer_id", "deployment_id", "release_id"}) {
    if (!textField(offer[key], 36) || !uuid(offer[key].as<const char*>())) return rejected;
  }
  const char* release = offer["release_id"];
  char path[128];
  snprintf(path, sizeof(path), "%s/api/v1/releases/%s/firmware", origin, release);
  const auto version = offer["version"].as<JsonString>();
  if (version.isNull() || !version.size() || version.size() > 64 ||
      strlen(version.c_str()) != version.size() ||
      !equals(offer["url"], path) || !equals(offer["product"], product) ||
      !equals(offer["hardware_revision"], hardware) || !equals(offer["chip"], chip) ||
      !equals(offer["ota_layout"], layout) || !equals(offer["signing_profile"], signing) ||
      !offer["build"].is<int32_t>() || offer["build"].as<int32_t>() <= 0 ||
      offer["build"].as<uint32_t>() <= request.build || !offer["size"].is<uint32_t>() ||
      !offer["size"].as<uint32_t>() || offer["size"].as<uint32_t>() > request.slotSize ||
      !textField(offer["sha256"], 64) || !validHash(offer["sha256"]) ||
      equals(offer["sha256"], request.hash) || !futureUtc(offer["offer_expires_at"], now)) return rejected;

  Decision accepted{Result::Offered};
  memcpy(accepted.release, release, sizeof(accepted.release));
  accepted.build = offer["build"];
  return accepted;
}

const char* description(Result result) {
  switch (result) {
    case Result::NoOffer: return "no offer";
    case Result::Offered: return "valid offer (CHECK_ONLY)";
    case Result::Rejected: return "invalid or locally blocked response";
    case Result::Unauthorized: return "HTTP 401; replace token";
    case Result::Conflict: return "HTTP 409/422; check server configuration";
    case Result::RetryLater: return "HTTP 429/503; deferred";
    case Result::HttpError: return "unexpected HTTP status";
    case Result::NetworkError: return "DNS/TLS/HTTP transport failed";
  }
  return "unknown";
}
}
