#include "ota_client/Protocol.h"

#include <ArduinoJson.h>
#include <cassert>
#include <cstring>
#include <iostream>
#include <string>

using ota::Result;
constexpr char id[] = "712892b1-ec8a-4ec8-b5f8-03c9c49b163a";
constexpr char release[] = "99a42a73-22ef-4b40-aac9-a2bb80bc33b6";
constexpr time_t now = 1792756800;  // 2026-10-23 12:00:00 UTC

namespace {
ota::Request request{"712892b1-ec8a-4ec8-b5f8-03c9c49b163a",
                     "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                     "2.0.17", 101, 1310720, -67};

struct FakeTransport {
  int status = 200;
  std::string body;
  uint32_t retryAfter = 0;
  bool allowed = true;

  ota::Decision check() const {
    return ota::decide(request, status, body.c_str(), body.size(), retryAfter, now, allowed);
  }
};

JsonDocument response(bool offered) {
  JsonDocument doc;
  doc["request_id"] = id;
  doc["unknown"] = true;
  if (!offered) {
    doc["decision"] = "no_assignment";
    doc["ota"] = nullptr;
    return doc;
  }
  doc["decision"] = "offered";
  auto offer = doc["ota"].to<JsonObject>();
  offer["offer_id"] = "fe1d3d05-4763-4d68-ac67-b275fb5a623f";
  offer["deployment_id"] = "4ee9dd76-b7df-4c58-bdf0-75e685d18772";
  offer["release_id"] = release;
  offer["build"] = 102;
  offer["version"] = "2.0.17";
  offer["product"] = "sharp-sen66";
  offer["hardware_revision"] = "c3-devkitm1-v1";
  offer["chip"] = "esp32c3";
  offer["ota_layout"] = "ab-c3-v1";
  offer["signing_profile"] = "lab-check-only";
  offer["size"] = 1310720;
  offer["sha256"] = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
  offer["url"] = "https://ota.myslenka.net:8443/api/v1/releases/99a42a73-22ef-4b40-aac9-a2bb80bc33b6/firmware";
  offer["offer_expires_at"] = "2026-10-23T12:10:00.123+00:00";
  offer["unknown"] = "extension";
  return doc;
}

FakeTransport fake(const JsonDocument& doc) {
  FakeTransport transport;
  serializeJson(doc, transport.body);
  return transport;
}

template <typename T>
void rejects(const char* field, T value) {
  auto doc = response(true);
  doc["ota"][field] = value;
  assert(fake(doc).check().result == Result::Rejected);
}
}

int main() {
  char payload[384];
  assert(ota::serialize(request, payload, sizeof(payload)));
  JsonDocument sent;
  assert(!deserializeJson(sent, payload));
  assert(sent["request_id"] == id && sent["ota_slot_size"] == 1310720 && sent["rssi"] == -67);
  assert(sent["firmware"]["build"] == 101 && sent["firmware"]["sha256"] == request.hash);
  assert(sent["events"].is<JsonArray>() && sent["events"].size() == 0 && sent["battery_mv"].isUnbound());
  assert(!ota::serialize(request, payload, 10));

  assert(fake(response(false)).check().result == Result::NoOffer);
  auto offer = fake(response(true));
  auto accepted = offer.check();
  assert(accepted.result == Result::Offered && accepted.build == 102 && !strcmp(accepted.release, release));
  assert(fake(response(false)).check().result == Result::NoOffer);

  rejects("offer_id", "fe1d3d05-4763-1d68-ac67-b275fb5a623f");
  rejects("deployment_id", nullptr);
  rejects("release_id", "99a42a73-22ef-4b40-0ac9-a2bb80bc33b6");
  rejects("url", "https://ota.myslenka.net.evil.example:8443/api/v1/releases/99a42a73-22ef-4b40-aac9-a2bb80bc33b6/firmware");
  rejects("url", "https://ota.myslenka.net:8443/api/v1/releases/99a42a73-22ef-4b40-aac9-a2bb80bc33b6/firmware?attempt_id=1");
  rejects("url", "http://ota.myslenka.net:8443/api/v1/releases/99a42a73-22ef-4b40-aac9-a2bb80bc33b6/firmware");
  rejects("url", "https://ota.myslenka.net:8443/api/v1/releases/fe1d3d05-4763-4d68-ac67-b275fb5a623f/firmware");
  for (const char* field : {"product", "hardware_revision", "chip", "ota_layout", "signing_profile"})
    rejects(field, "different");
  rejects("sha256", request.hash);
  rejects("sha256", "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB");
  rejects("build", 101);
  rejects("build", 102.2);
  rejects("build", uint32_t(2147483648));
  rejects("size", 1310721);
  rejects("size", 0);
  rejects("size", -1);
  rejects("version", "");
  rejects("offer_expires_at", "2026-10-23T12:00:00Z");
  rejects("offer_expires_at", "2026-11-31T12:10:00Z");
  rejects("offer_expires_at", "2026-10-23T12:10:00+02:00");
  offer.allowed = false;
  assert(offer.check().result == Result::Rejected);

  auto bad = response(true);
  bad["request_id"] = release;
  assert(fake(bad).check().result == Result::Rejected);
  bad = response(false);
  bad.remove("ota");
  assert(fake(bad).check().result == Result::Rejected);
  offer.body.pop_back();
  assert(offer.check().result == Result::Rejected);
  offer = fake(response(false));
  offer.body += "{}";
  assert(offer.check().result == Result::Rejected);
  offer.body.assign(ota::maxBody + 1, ' ');
  assert(offer.check().result == Result::Rejected);

  offer.status = 401;
  assert(offer.check().result == Result::Unauthorized);
  for (int status : {409, 422}) {
    offer.status = status;
    assert(offer.check().result == Result::Conflict);
  }
  for (int status : {429, 503}) {
    offer.status = status;
    offer.retryAfter = 1200;
    assert(offer.check().result == Result::RetryLater && offer.check().retryAfter == 1200);
  }
  offer.status = 302;
  assert(offer.check().result == Result::HttpError);
  offer.status = 0;
  assert(offer.check().result == Result::NetworkError);
  std::cout << "PASS: OTA check-in payload, null/offer/null, invalid manifests, HTTP errors and retry policy\n";
}
