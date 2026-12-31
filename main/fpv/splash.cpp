/* The start-up screen. */
#include <string.h>

#include "esp_partition.h"

#include "logo.h"
#include "monitor.hpp"

namespace fpv {

#ifdef SPLASH_FULL
/* The built-in splash is a whole screen (make_logo.py --full): RGB565 in flash,
   copied a row at a time (the SPI may not read flash directly). */
static void draw_builtin_splash(lgfx::LovyanGFX &d) {
    lgfx::rgb565_t row[SCR_W];   /* 960 B of the ui stack */
    const uint16_t *p = SPLASH_FULL_PX;
    for (int y = 0; y < SCR_H; y++) {
        for (int x = 0; x < SCR_W; x++) row[x] = lgfx::rgb565_t(*p++);
        d.pushImage(0, y, SCR_W, 1, row);
    }
}
#else
/* The splash logos (8-bit indexed, a palette each, see logo/make_logo.py), a row at a time. */
static void draw_logos(lgfx::LovyanGFX &d, int y0) {
    lgfx::rgb565_t pal[256], row[SCR_W];   /* 1.5 KB of the 8 KB ui stack; .bss has no room */
    for (const SplashLogo &l : LOGOS) {
        for (int i = 0; i < 256; i++)
            pal[i] = lgfx::rgb565_t((uint8_t)(l.pal[i] >> 16), (uint8_t)(l.pal[i] >> 8), (uint8_t)l.pal[i]);
        const uint8_t *p = l.px;
        for (int y = 0; y < l.h; y++) {
            for (int x = 0; x < l.w; x++) row[x] = pal[*p++];
            d.pushImage(l.x, y0 + y, l.w, 1, row);
        }
    }
}

static void draw_builtin_splash(lgfx::LovyanGFX &d) {
    const int logo_y = (SCR_H - LOGO_H - 24) / 2, text_y = logo_y + LOGO_H + 24;
    draw_logos(d, logo_y);
    d.setFont(&fonts::Font2);
    d.setTextColor(TFT_WHITE, TFT_BLACK);
    d.setTextDatum(textdatum_t::middle_center);
    d.drawString("FPV band monitor  ESP32-C5", SCR_W / 2, text_y);
}
#endif

/* A splash written from the web page (web/splash.html) into the "splash" partition:
   a 32-byte header (little-endian), then SCR_W x SCR_H RGB565, big-endian, row by row.
   Nothing there, or a bad header / CRC -> the built-in logos. */
struct SplashHeader {
    char magic[4];          /* "FSPL" */
    uint16_t version;       /* 1 */
    uint16_t w, h;
    uint16_t reserved0;
    uint32_t len;           /* w * h * 2 */
    uint32_t crc;           /* CRC-32 (zlib) of the pixels */
    uint8_t reserved[12];
};
static_assert(sizeof(SplashHeader) == 32, "splash header is 32 bytes");

static uint32_t crc32_update(uint32_t c, const uint8_t *p, size_t n) {
    c = ~c;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static bool draw_custom_splash(lgfx::LovyanGFX &d) {
    const esp_partition_t *part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "splash");
    if (!part) return false;
    SplashHeader h;
    if (esp_partition_read(part, 0, &h, sizeof(h)) != ESP_OK) return false;
    const uint32_t len = (uint32_t)SCR_W * SCR_H * 2;
    if (memcmp(h.magic, "FSPL", 4) != 0 || h.version != 1 || h.w != SCR_W || h.h != SCR_H ||
        h.len != len || sizeof(h) + len > part->size)
        return false;
    uint16_t row[SCR_W];   /* 960 B of the ui stack */
    uint32_t crc = 0;
    for (int y = 0; y < SCR_H; y++) {
        if (esp_partition_read(part, sizeof(h) + (size_t)y * sizeof(row), row, sizeof(row)) != ESP_OK) return false;
        crc = crc32_update(crc, (const uint8_t *)row, sizeof(row));
    }
    if (crc != h.crc) return false;
    for (int y = 0; y < SCR_H; y++) {
        if (esp_partition_read(part, sizeof(h) + (size_t)y * sizeof(row), row, sizeof(row)) != ESP_OK) break;
        d.pushImage(0, y, SCR_W, 1, (const lgfx::swap565_t *)row);
    }
    return true;
}

void draw_splash(lgfx::LovyanGFX &d) {
    if (!draw_custom_splash(d)) draw_builtin_splash(d);
}

}  // namespace fpv
