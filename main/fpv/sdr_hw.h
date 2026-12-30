/* Radio access for the LCD band monitor, implemented in the C5 receiver
 * (main/families/c5_c6_c61/receiver.c). Not thread-safe: one caller only. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Retune the LO to a whole MHz (recalibrates the RX path when it changes). */
bool sdr_hw_tune(unsigned mhz);
/* Analog filter in MHz; 0 = widest (what the PC monitor uses). */
void sdr_hw_bandwidth(unsigned mhz);
/* Manual gain-table index (not dB), or -1 for the hardware AGC. */
void sdr_hw_gain(int index);
int sdr_hw_gain_max(void);
/* One 80 MS/s snapshot of n IQ10 words (I bits 0..9, Q bits 10..19). The
 * pointer stays valid until the next capture. */
bool sdr_hw_capture(unsigned n, const uint32_t **iq);
/* The same at rate code 1 (40 MS/s), 2 (20) or 3 (10), triggered at esp_timer
 * time at_us (busy-waits with the scheduler stopped: call it at most ~2 ms
 * ahead). *start_us = when it was. */
bool sdr_hw_capture_at(int64_t at_us, unsigned n, unsigned rate, const uint32_t **iq, int64_t *start_us);

/* Continuous IQ test (FPV IQRING, after C5VRX): MODEM_DIAG -> GPIO loopback
 * -> PARLIO RX at 40 MHz into a ~32 KB cyclic ring, for ms. Each byte: Q in
 * bits 0..3 (bit 0 always 0 on this board), I in bits 4..7, sign on top.
 * lane 0/1/2 = ADC bits {9,8,7,6} / {9,7,6,5} / {9,6,5,4}. NULL: ran, the
 * ring (size bytes) valid until the next capture, valid unbroken bytes from
 * ring[oldest] on (wrapping); else why not. calls: descriptors filled,
 * gaps: times the reader fell behind. */
typedef struct {
    const uint8_t *ring;
    uint32_t size, oldest, valid, bytes, calls, gaps, span_us, heap_used;
} sdr_iq_ring_t;
/* The continuous stream for the video page: as above, running until
 * stopped; a tune, a filter change or a capture stops it. The receiver must
 * be tuned first. NULL: running (or already was). */
const char *sdr_hw_stream_start(unsigned lane);
/* Bytes (samples at 40 MS/s) in the ring since the start; call it at least
 * every millisecond or so (laps in between are put back from the clock). */
uint64_t sdr_hw_stream_written(void);
/* The ring: byte k since the start is ring[k % size]. */
const uint8_t *sdr_hw_stream_ring(unsigned *size);
void sdr_hw_stream_stop(void);
/* Internal RAM next to the ring, free while the stream runs (a capture
 * overwrites it). */
void *sdr_hw_stream_spare(unsigned *bytes);
bool sdr_hw_stream_on(void);
/* esp_timer time the stream started (byte 0 is about then) */
int64_t sdr_hw_stream_start_us(void);

/* mode (test) bits: 1 seed with a stock 40 MS/s capture first, 2 keep the
 * dump source / divider, 4 keep the packing (DUMP_FORMAT). lane 10+k puts
 * DIAG k..k+6 on data bits 1..7 (a survey of the lines). */
const char *sdr_hw_iq_ring(unsigned mhz, unsigned ms, unsigned lane, unsigned mode, sdr_iq_ring_t *out);

/* Receive only: tune the Wi-Fi driver (null mode, promiscuous, never
 * transmits) to a Wi-Fi channel with the hardware AGC and hand every frame
 * received in ms to cb (a wifi_promiscuous_cb_t). The next sdr_hw_tune
 * prepares the SDR receiver again; set the gain again too. */
bool sdr_hw_wifi_listen(unsigned channel, unsigned ms, void (*cb)(void *buf, int type));

/* Hand one stock ESP-SDR protocol line to the firmware's own handler. */
void sdr_hw_command(char *line);

/* First thing in app_main: deep-sleeps instead of starting on a flat battery. */
void fpv_monitor_early(void);
/* Entry point of the monitor; called from app_main, never returns. */
void fpv_monitor_main(void);

#ifdef __cplusplus
}
#endif
