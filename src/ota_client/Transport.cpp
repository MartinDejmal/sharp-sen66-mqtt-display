#ifdef OTA_CHECK_ONLY
#include "Transport.h"

#include <Arduino.h>
#include <esp_tls.h>
#include <esp_timer.h>
#include <http_parser.h>
#include <lwip/dns.h>
#include <lwip/tcpip.h>
#include <mbedtls/ssl.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <strings.h>
#include <tuple>

extern const unsigned char certificateStart[] asm("_binary__pio_ota_myslenka_net_crt_start");
extern const unsigned char certificateEnd[] asm("_binary__pio_ota_myslenka_net_crt_end");

namespace ota {
namespace {
struct DnsResult {
  uintptr_t id;
  ip_addr_t address;
};

QueueHandle_t dnsResults;
uintptr_t dnsId;
constexpr size_t maxWireBytes = 8192;
constexpr int64_t timeoutUs = 5000000;

bool certificateDates(const mbedtls_x509_crt* chain, const tm& utc) {
  if (!chain) return false;
  const auto current = std::make_tuple(utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                                       utc.tm_hour, utc.tm_min, utc.tm_sec);
  const auto stamp = [](const mbedtls_x509_time& date) {
    return std::tie(date.year, date.mon, date.day, date.hour, date.min, date.sec);
  };
  for (const auto* cert = chain; cert; cert = cert->next) {
    if (current < stamp(cert->valid_from) || current > stamp(cert->valid_to)) return false;
  }
  return true;
}

void dnsDone(const char*, const ip_addr_t* address, void* context) {
  DnsResult result{};
  result.id = reinterpret_cast<uintptr_t>(context);
  if (address) result.address = *address;
  xQueueOverwrite(dnsResults, &result);
}

void startDns(void* context) {
  ip_addr_t address;
  const auto status = dns_gethostbyname(hostname, &address, dnsDone, context);
  if (status != ERR_INPROGRESS) dnsDone(hostname, status == ERR_OK ? &address : nullptr, context);
}

struct Response {
  char body[maxBody];
  size_t size = 0;
  bool complete = false;
  uint32_t retryAfter = 0;
  char header[16] = {};
  size_t headerLength = 0;
  char value[24] = {};
  size_t valueLength = 0;
  bool inValue = false;

  void finishHeader() {
    if (headerLength == 11 && !strncasecmp(header, "Retry-After", 11) &&
        valueLength < sizeof(value)) {
      const char* first = value;
      const char* last = value + valueLength;
      while (first != last && (*first == ' ' || *first == '\t')) ++first;
      while (last != first && (last[-1] == ' ' || last[-1] == '\t')) --last;
      uint32_t seconds = 0;
      for (const char* digit = first; digit != last; ++digit) {
        if (*digit < '0' || *digit > '9') return;
        const uint32_t number = *digit - '0';
        if (seconds > (UINT32_MAX - number) / 10) {
          seconds = UINT32_MAX;
        } else {
          seconds = seconds * 10 + number;
        }
      }
      if (seconds > retryAfter) retryAfter = seconds;
    }
  }

  static int field(http_parser* parser, const char* bytes, size_t count) {
    auto& response = *static_cast<Response*>(parser->data);
    if (response.inValue) {
      response.finishHeader();
      response.headerLength = response.valueLength = 0;
      response.inValue = false;
    }
    if (response.headerLength + count < sizeof(response.header)) {
      memcpy(response.header + response.headerLength, bytes, count);
    }
    response.headerLength += count;
    return 0;
  }

  static int headerValue(http_parser* parser, const char* bytes, size_t count) {
    auto& response = *static_cast<Response*>(parser->data);
    response.inValue = true;
    if (response.valueLength + count < sizeof(response.value)) {
      memcpy(response.value + response.valueLength, bytes, count);
    }
    response.valueLength += count;
    return 0;
  }

  static int headersDone(http_parser* parser) {
    auto& response = *static_cast<Response*>(parser->data);
    response.finishHeader();
    return 0;
  }

  static int append(http_parser* parser, const char* bytes, size_t count) {
    auto& response = *static_cast<Response*>(parser->data);
    if (count > maxBody - response.size) return 1;
    memcpy(response.body + response.size, bytes, count);
    response.size += count;
    return 0;
  }

  static int done(http_parser* parser) {
    auto& response = *static_cast<Response*>(parser->data);
    if (response.complete) return 1;
    response.complete = true;
    return 0;
  }
};
}

bool initTransport() {
  dnsResults = xQueueCreate(1, sizeof(DnsResult));
  return dnsResults != nullptr;
}

Decision checkIn(const Request& request, const char* token, const std::atomic<bool>& cancel) {
  const Decision failed{Result::NetworkError};
  const auto deadline = esp_timer_get_time() + timeoutUs;
  const auto active = [&] { return !cancel.load() && esp_timer_get_time() < deadline; };

  // Resolve on lwIP's thread. A late reply owns no worker state and is ignored.
  const uintptr_t id = ++dnsId;
  if (tcpip_try_callback(startDns, reinterpret_cast<void*>(id)) != ERR_OK) return failed;
  DnsResult dns{};
  while (active()) {
    if (xQueueReceive(dnsResults, &dns, 1) == pdTRUE && dns.id == id) break;
  }
  char ip[48];
  if (!active() || dns.id != id || ip_addr_isany(&dns.address) ||
      !ipaddr_ntoa_r(&dns.address, ip, sizeof(ip))) return failed;

  esp_tls_cfg_t tlsConfig{};
  tlsConfig.cacert_buf = certificateStart;
  tlsConfig.cacert_bytes = certificateEnd - certificateStart;
  tlsConfig.common_name = hostname;  // Also sets SNI while connecting to the numeric address.
  tlsConfig.non_block = true;
  std::unique_ptr<esp_tls_t, decltype(&esp_tls_conn_destroy)> tls(esp_tls_init(), esp_tls_conn_destroy);
  if (!tls) return failed;
  int connected = 0;
  while (!connected && active()) {
    const int64_t remainingMs = (deadline - esp_timer_get_time()) / 1000;
    if (remainingMs <= 0) return failed;
    tlsConfig.timeout_ms = std::min<int64_t>(remainingMs, 20);
    // IDF 4.4's select() consumes these sets, including on a connect poll timeout.
    if (tls->conn_state == ESP_TLS_CONNECTING) {
      FD_ZERO(&tls->rset);
      FD_SET(tls->sockfd, &tls->rset);
      tls->wset = tls->rset;
    }
    connected = esp_tls_conn_new_async(ip, strlen(ip), port, &tlsConfig, tls.get());
    if (!connected) vTaskDelay(1);
  }
  if (connected != 1 || !active()) return failed;

  // The Arduino 2.0.17 C3 SDK checks the chain and hostname but its mbedTLS
  // build omits HAVE_TIME_DATE. Enforce UTC validity before sending a token.
  const time_t now = time(nullptr);
  tm utc{};
  if (!gmtime_r(&now, &utc) || !certificateDates(tls->cacert_ptr, utc) ||
      !certificateDates(mbedtls_ssl_get_peer_cert(&tls->ssl), utc)) return failed;

  char payload[384];
  if (!serialize(request, payload, sizeof(payload))) return failed;
  char message[1024];
  const int length = snprintf(message, sizeof(message),
      "POST %s HTTP/1.1\r\nHost: %s:%d\r\nAuthorization: Bearer %s\r\n"
      "Content-Type: application/json\r\nAccept: application/json\r\n"
      "Connection: close\r\nContent-Length: %u\r\n\r\n%s",
      checkInPath, hostname, port, token, static_cast<unsigned>(strlen(payload)), payload);
  if (length <= 0 || size_t(length) >= sizeof(message)) return failed;
  for (int sent = 0; sent < length;) {
    if (!active()) return failed;
    const auto count = esp_tls_conn_write(tls.get(), message + sent, length - sent);
    if (count > 0) sent += count;
    else if (count == MBEDTLS_ERR_SSL_WANT_READ || count == MBEDTLS_ERR_SSL_WANT_WRITE) vTaskDelay(1);
    else return failed;
  }

  std::unique_ptr<Response> response(new (std::nothrow) Response);
  if (!response) return failed;
  http_parser parser;
  http_parser_init(&parser, HTTP_RESPONSE);
  parser.data = response.get();
  http_parser_settings settings{};
  settings.on_header_field = Response::field;
  settings.on_header_value = Response::headerValue;
  settings.on_headers_complete = Response::headersDone;
  settings.on_body = Response::append;
  settings.on_message_complete = Response::done;
  size_t wireBytes = 0;
  while (!response->complete && active()) {
    char part[512];
    const auto count = esp_tls_conn_read(tls.get(), part, sizeof(part));
    if (count == MBEDTLS_ERR_SSL_WANT_READ || count == MBEDTLS_ERR_SSL_WANT_WRITE) {
      vTaskDelay(1);
      continue;
    }
    if (count < 0) return failed;
    wireBytes += count;
    if (wireBytes > maxWireBytes ||
        http_parser_execute(&parser, &settings, part, count) != size_t(count) ||
        HTTP_PARSER_ERRNO(&parser) != HPE_OK || parser.upgrade) return failed;
    if (!count) break;
  }
  if (!response->complete || !active()) return failed;
  tls.reset();
  return decide(request, parser.status_code, response->body, response->size, response->retryAfter,
                time(nullptr), !cancel.load());
}
}
#endif
