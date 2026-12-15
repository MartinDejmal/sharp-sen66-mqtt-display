#ifdef OTA_CHECK_ONLY
#include "OtaClient.h"
#include "Protocol.h"
#include "Transport.h"

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_ota_ops.h>
#include <esp_timer.h>
#include <lwip/apps/sntp.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

namespace ota {
namespace {
constexpr char nvsNamespace[] = "ota_client";
constexpr unsigned maxToken = 256;
constexpr uint32_t interval = 15 * 60 * 1000;
constexpr uint32_t serviceWindow = 30000;
constexpr uint32_t initialDelay = 30000;
constexpr time_t earliestUtc = 1767225600;  // 2026-01-01 UTC
static_assert(OTA_BUILD > 0 && OTA_BUILD <= INT32_MAX, "OTA build out of range");

struct Credentials {
  char url[sizeof(origin)];
  char token[maxToken + 1];
  uint8_t rejected;
};

struct Binding {
  uint32_t address;
  uint32_t size;
  char hash[65];
};

struct Job {
  const esp_partition_t* partition;
  Binding binding;
  Request request;
  char token[maxToken + 1];
  bool verify;
};

struct Reply {
  bool verify;
  bool matched;
  Decision decision;
};

Credentials credentials{};
Binding binding{};
const esp_partition_t* running;
const esp_partition_t* nextSlot;
QueueHandle_t replies;
std::atomic<bool> cancel{false};
bool paired;
bool verifyNeeded;
bool busy;
bool conflict;
bool ntp;
uint32_t last;
uint32_t waitMs;
int64_t retryAt;
bool service;
uint32_t serviceAt;
char command[maxToken + 112];
size_t commandSize;
bool commandOverflow;

mbedtls_sha256_context uploadHash;
bool hashingUpload;
Binding uploadedImage{};

const char* slotKey(const esp_partition_t* partition) {
  if (partition && partition->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0) return "slot0";
  if (partition && partition->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1) return "slot1";
  return nullptr;
}

template <typename T>
bool read(const char* key, T& value) {
  Preferences store;
  return key && store.begin(nvsNamespace, true) &&
         store.getBytesLength(key) == sizeof(value) && store.getBytes(key, &value, sizeof(value)) == sizeof(value);
}

template <typename T>
bool save(const char* key, const T& value) {
  if (!key) return false;
  Preferences store;
  if (!store.begin(nvsNamespace) || store.putBytes(key, &value, sizeof(value)) != sizeof(value)) return false;
  T stored{};
  const bool verified = store.getBytes(key, &stored, sizeof(stored)) == sizeof(stored) &&
                        !memcmp(&stored, &value, sizeof(value));
  mbedtls_platform_zeroize(&stored, sizeof(stored));
  return verified;
}

bool validToken(const char* token) {
  if (!token[0] || strnlen(token, maxToken + 1) > maxToken) return false;
  return strspn(token, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~+/=") == strlen(token);
}

bool validBinding(const esp_partition_t* partition, const Binding& image) {
  return slotKey(partition) && image.address == partition->address && image.size &&
         image.size <= partition->size && image.hash[64] == '\0' && validHash(image.hash);
}

void hexHash(const unsigned char* bytes, char* hash) {
  constexpr char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; ++i) {
    hash[2 * i] = digits[bytes[i] >> 4];
    hash[2 * i + 1] = digits[bytes[i] & 15];
  }
  hash[64] = '\0';
}

bool verifyImage(const esp_partition_t* partition, const Binding& image) {
  if (!validBinding(partition, image)) return false;
  mbedtls_sha256_context hash;
  mbedtls_sha256_init(&hash);
  bool ok = mbedtls_sha256_starts_ret(&hash, 0) == 0;
  unsigned char buffer[1024];
  for (uint32_t offset = 0; ok && offset < image.size;) {
    const size_t count = std::min<size_t>(sizeof(buffer), image.size - offset);
    ok = esp_partition_read(partition, offset, buffer, count) == ESP_OK &&
         mbedtls_sha256_update_ret(&hash, buffer, count) == 0;
    offset += count;
    if (offset % 32768 == 0) vTaskDelay(1);
  }
  unsigned char digest[32];
  ok = ok && mbedtls_sha256_finish_ret(&hash, digest) == 0;
  mbedtls_sha256_free(&hash);
  if (!ok) return false;
  char actual[65];
  hexHash(digest, actual);
  return !strcmp(actual, image.hash);
}

void printStatus() {
  const char* status = "identity unpaired; use USB bind";
  if (!replies || !nextSlot) status = "unavailable (resources or OTA layout)";
  else if (!credentials.token[0]) status = "missing token";
  else if (credentials.rejected) status = "token rejected; replace via USB";
  else if (verifyNeeded) status = "image verification pending";
  else if (conflict) status = "check-in suspended; verify server configuration";
  else if (paired) status = time(nullptr) < earliestUtc ? "waiting for UTC" : "ready";
  USBSerial.printf("OTA CHECK_ONLY: %s\n", status);
}

bool savePair(char* args, bool withToken) {
  char* size = strchr(args, ' ');
  if (!size) return false;
  *size++ = '\0';
  if (!validHash(args)) return false;
  char* end;
  const unsigned long bytes = strtoul(size, &end, 10);
  if (end == size || !bytes || !running || bytes > running->size) return false;
  if (withToken ? *end != ' ' || !validToken(end + 1) : *end != '\0') return false;
  Binding candidate{};
  candidate.address = running->address;
  candidate.size = bytes;
  memcpy(candidate.hash, args, sizeof(candidate.hash));
  if (!verifyImage(running, candidate) || !save(slotKey(running), candidate)) return false;
  binding = candidate;
  paired = true;
  verifyNeeded = false;
  if (withToken) {
    Credentials updated{};
    strcpy(updated.url, origin);
    strcpy(updated.token, end + 1);
    const bool saved = save("config", updated);
    if (saved) credentials = updated;
    mbedtls_platform_zeroize(&updated, sizeof(updated));
    if (!saved) return false;
  }
  return true;
}

bool clearToken() {
  Credentials cleared{};
  strcpy(cleared.url, origin);
  if (!save("config", cleared)) return false;
  mbedtls_platform_zeroize(&credentials, sizeof(credentials));
  return true;
}

void clearCommand() {
  mbedtls_platform_zeroize(command, sizeof(command));
  commandSize = 0;
  commandOverflow = false;
}

void usbService(uint32_t now, bool manualUpload) {
  if (service && now - serviceAt >= serviceWindow) {
    service = false;
    clearCommand();
  }
  for (unsigned count = 0; count < 64 && USBSerial.available(); ++count) {
    const int c = USBSerial.read();
    if (c == '\r') continue;
    if (c != '\n') {
      if (c < 32 || c > 126 || commandSize == sizeof(command) - 1) commandOverflow = true;
      if (!commandOverflow) command[commandSize++] = c;
      continue;
    }
    command[commandSize] = '\0';
    if (!commandOverflow && !strcmp(command, "ota status")) {
      printStatus();
    } else if (!commandOverflow && !strcmp(command, "ota service") && !busy && !manualUpload) {
      service = true;
      serviceAt = now;
      USBSerial.println("OTA SERVICE READY");
    } else if (service) {
      service = false;
      bool ok = false;
      if (!commandOverflow && !busy && !manualUpload) {
        if (!strncmp(command, "ota set ", 8)) ok = savePair(command + 8, true);
        else if (!strncmp(command, "ota bind ", 9)) ok = savePair(command + 9, false);
        else if (!strcmp(command, "ota clear")) ok = clearToken();
      }
      if (ok) {
        conflict = false;
        retryAt = 0;
        last = now;
      }
      USBSerial.println(ok ? "OTA SERVICE OK" : "OTA SERVICE FAILED");
    }
    clearCommand();
  }
}

void worker(void* input) {
  auto* job = static_cast<Job*>(input);
  Reply reply{};
  reply.verify = job->verify;
  if (job->verify) reply.matched = verifyImage(job->partition, job->binding);
  else reply.decision = checkIn(job->request, job->token, cancel);
  mbedtls_platform_zeroize(job->token, sizeof(job->token));
  delete job;
  xQueueSend(replies, &reply, 0);
  vTaskDelete(nullptr);
}

void makeUuid(char* id) {
  uint8_t bytes[16];
  esp_fill_random(bytes, sizeof(bytes));
  bytes[6] = (bytes[6] & 0x0f) | 0x40;
  bytes[8] = (bytes[8] & 0x3f) | 0x80;
  snprintf(id, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
           bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
}

void startJob(bool verify) {
  auto* job = new (std::nothrow) Job{};
  if (!job) return;
  job->verify = verify;
  job->partition = running;
  job->binding = binding;
  if (!verify) {
    makeUuid(job->request.id);
    strcpy(job->request.hash, binding.hash);
    const auto* app = esp_ota_get_app_description();
    if (app) memcpy(job->request.version, app->version, sizeof(app->version));
    job->request.build = OTA_BUILD;
    job->request.slotSize = nextSlot->size;
    job->request.rssi = WiFi.RSSI();
    strcpy(job->token, credentials.token);
  }
  cancel.store(false);
  busy = xTaskCreate(worker, "ota-check", 10240, job, tskIDLE_PRIORITY, nullptr) == pdPASS;
  if (!busy) {
    mbedtls_platform_zeroize(job->token, sizeof(job->token));
    delete job;
  }
}

void finishJob(bool allowed) {
  Reply reply;
  if (!replies || xQueueReceive(replies, &reply, 0) != pdTRUE) return;
  busy = false;
  if (reply.verify) {
    paired = reply.matched;
    verifyNeeded = false;
    printStatus();
    return;
  }
  const Decision& decision = reply.decision;
  if (decision.result == Result::Unauthorized) {
    credentials.rejected = 1;
    if (!save("config", credentials)) USBSerial.println("OTA: failed to persist token rejection");
  } else if (decision.result == Result::Conflict) {
    conflict = true;
  } else if (decision.result == Result::RetryLater) {
    retryAt = esp_timer_get_time() + int64_t(decision.retryAfter) * 1000000;
  }
  USBSerial.printf("OTA: %s\n", decision.result == Result::Offered && !allowed
                                    ? "offer discarded outside STA window"
                                    : description(decision.result));
  if (decision.result == Result::Offered && allowed) {
    USBSerial.printf("OTA: release=%s build=%lu\n", decision.release, (unsigned long)decision.build);
  }
}

void configureNtp(bool start) {
  if (start == ntp) return;
  if (start) configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");
  else sntp_stop();
  ntp = start;
}
}

void begin() {
  USBSerial.setRxBufferSize(512);
  USBSerial.setTxTimeoutMs(0);
  USBSerial.begin(115200);
  running = esp_ota_get_running_partition();
  const auto* next = esp_ota_get_next_update_partition(nullptr);
  if (slotKey(running) && slotKey(next) && next->address != running->address && next->size &&
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, nullptr)) nextSlot = next;
  if (read("config", credentials) &&
      (memcmp(credentials.url, origin, sizeof(origin)) || !validToken(credentials.token))) {
    mbedtls_platform_zeroize(&credentials, sizeof(credentials));
  }
  verifyNeeded = read(slotKey(running), binding) && validBinding(running, binding);
  if (initTransport()) replies = xQueueCreate(1, sizeof(Reply));
  last = millis();
  waitMs = initialDelay;
  printStatus();
}

void tick(uint32_t now, bool staAllowed, bool manualUpload) {
  const bool allowed = staAllowed && !manualUpload;
  if (!allowed) cancel.store(true);
  finishJob(allowed && !cancel.load());
  usbService(now, manualUpload);
  const bool eligible = replies && nextSlot && credentials.token[0] && !credentials.rejected && !conflict;
  configureNtp(eligible && paired && allowed);
  if (!eligible || !allowed || busy || service || now - last < waitMs) return;
  if (verifyNeeded) {
    startJob(true);
    last = now;
    waitMs = busy ? 0 : initialDelay;
    return;
  }
  if (!paired || time(nullptr) < earliestUtc || esp_timer_get_time() < retryAt) return;
  last = now;
  waitMs = interval;
  startJob(false);
}

void manualBegin() {
  cancel.store(true);
  service = false;
  const auto* target = esp_ota_get_next_update_partition(nullptr);
  if (!slotKey(target)) return;
  uploadedImage = {};
  uploadedImage.address = target->address;
  mbedtls_sha256_init(&uploadHash);
  hashingUpload = mbedtls_sha256_starts_ret(&uploadHash, 0) == 0;
  if (!hashingUpload) mbedtls_sha256_free(&uploadHash);
}

void manualWrite(const uint8_t* bytes, size_t count) {
  if (!hashingUpload) return;
  if (mbedtls_sha256_update_ret(&uploadHash, bytes, count) != 0) {
    manualEnd(false);
    return;
  }
  uploadedImage.size += count;
}

void manualEnd(bool success) {
  if (!hashingUpload) return;
  hashingUpload = false;
  unsigned char hash[32];
  const bool complete = success && uploadedImage.size && mbedtls_sha256_finish_ret(&uploadHash, hash) == 0;
  mbedtls_sha256_free(&uploadHash);
  if (!complete) return;
  hexHash(hash, uploadedImage.hash);
  const auto* target = esp_ota_get_boot_partition();  // Update.end(true) arms this slot.
  if (!validBinding(target, uploadedImage) || !save(slotKey(target), uploadedImage)) {
    USBSerial.println("OTA: unable to bind manual upload; pair via USB");
  }
}
}
#endif
