#pragma once

#ifdef OTA_CHECK_ONLY
#include <cstddef>
#include <cstdint>

namespace ota {
void begin();
void tick(uint32_t now, bool staAllowed, bool manualUpload);
void manualBegin();
void manualWrite(const uint8_t* bytes, size_t count);
void manualEnd(bool success);
}
#endif
