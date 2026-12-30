/* Continuous IQ capture test for the LCD monitor (FPV IQRING), after C5VRX:
 * the dump writer streams without a memory bank (pre-trigger circular mode
 * on TX_START, which never fires), MODEM_DIAG carries four bits of I and Q
 * to GPIO-matrix loopback pads, and PARLIO RX samples them at 40 MHz into a
 * cyclic GDMA ring.
 *
 * The LCD board uses GPIO0/1 (touch) of C5VRX's eight pads, so seven pads
 * carry I {9,8,7,6} and Q {9,8,7}; Q's lowest bit reads constant 0.
 *
 * Internal RAM has about 2 KB left, too little for the PARLIO driver, so
 * PARLIO is driven through its LL functions and only the GDMA channel comes
 * from the driver (~200 bytes). The ring and its descriptors sit in the
 * capture aperture (IQ_BUFFER), which is the CPU's while no bank is handed
 * to the dump writer. Everything is put back after the run: the next
 * sdr_hw_tune prepares the receiver again. Included by receiver.c
 * (FPV_LCD_MONITOR, ESP32-C5). */
#pragma once
#include "driver/gpio.h"
#include "esp_clk_tree.h"
#include "esp_private/esp_clk_tree_common.h"
#include "esp_private/gdma.h"
#include "esp_private/periph_ctrl.h"
#include "esp_rom_gpio.h"
#include "hal/dma_types.h"
#include "soc/ahb_dma_struct.h"
#include "hal/parlio_ll.h"
#include "hal/parlio_periph.h"
#include "soc/gpio_sig_map.h"

#define IQR_DUMP_CTRL     0x600a9004u
#define IQR_DUMP_PTR_MODE 0x600a9008u
#define IQR_DUMP_FORMAT   0x600a9018u
#define IQR_FE_PATH       0x600a20b4u
#define IQR_FE_ENABLE     0x600a0800u
#define IQR_SOURCE_CTRL   0x600a08ccu
#define IQR_SOURCE_MUX    0x600a70b8u
#define IQR_MODEM_CLOCK   0x600a9c04u
#define IQR_RATE_HZ       40000000u
#define IQR_NODE          4032u                     /* bytes per descriptor (<= 4095) */
#define IQR_NODES         12u
#define IQR_RING_BYTES    (IQR_NODE * IQR_NODES)    /* 48384: 1.2 ms */
/* the rest, up to the descriptors: 16 KB for the stream's user */
#define IQR_SPARE         ((uint8_t *)IQ_BUFFER + IQR_RING_BYTES)
#define IQR_SPARE_BYTES   (65536u - 256u - IQR_RING_BYTES)
/* the descriptors, after the ring in the 64 KB aperture */
#define IQR_DESC          ((dma_descriptor_t *)((uint8_t *)IQ_BUFFER + 65536u - 256u))

/* PARLIO data bit order, in this firmware's names: I (DIAG 0..9) on bits
 * 0..3, Q (DIAG 10..19) on bits 4..7 (C5VRX calls them the other way
 * round). -1: constant 0. */
static const int iqr_pins[8] = {-1, 2, 3, 4, 5, 7, 25, 27};
/* MODEM_DIAG line for each data bit, per lane (as C5VRX: Q on DIAG 4..9,
 * I on DIAG 14..19; bit 9 / 19 is the sign). */
static const uint8_t iqr_diag[3][8] = {
    {6, 7, 8, 9, 16, 17, 18, 19},   /* coarse    {9,8,7,6} */
    {5, 6, 7, 9, 15, 16, 17, 19},   /* fine      {9,7,6,5} */
    {4, 5, 6, 9, 14, 15, 16, 19},   /* ultrafine {9,6,5,4} */
};

static void iqr_enable_stream(unsigned mode) {
    REG_WRITE(SRAM_OWNER_REG, (REG_READ(SRAM_OWNER_REG) & 0xfffef0ffu) | 0x00010000u);   /* no bank to RF */
    REG_WRITE(IQR_SOURCE_CTRL, REG_READ(IQR_SOURCE_CTRL) & 0xff87ffffu);
    REG_WRITE(IQR_SOURCE_MUX, (REG_READ(IQR_SOURCE_MUX) & 0xfffffff8u) | 1u);
    REG_WRITE(IQR_MODEM_CLOCK, UINT32_MAX);
    REG_WRITE(IQR_FE_ENABLE, REG_READ(IQR_FE_ENABLE) | 4u);
    REG_WRITE(IQR_FE_PATH, REG_READ(IQR_FE_PATH) & ~1u);
    if (!(mode & 4u)) {
        uint32_t v = REG_READ(IQR_DUMP_FORMAT);
        REG_WRITE(IQR_DUMP_FORMAT, (v & 0xff03ffffu) | 0x006c0000u);
        REG_WRITE(IQR_DUMP_FORMAT, (REG_READ(IQR_DUMP_FORMAT) & 0xfffc0fffu) | 0x0001a000u);
        REG_WRITE(IQR_DUMP_FORMAT, (REG_READ(IQR_DUMP_FORMAT) & 0xfffff03fu) | 0x00000640u);
        v = (REG_READ(IQR_DUMP_FORMAT) & 0xffffffc0u) | 0x18u;
        REG_WRITE(IQR_DUMP_FORMAT, v | 0x01000000u);
    }
    if (!(mode & 2u)) REG_WRITE(IQR_DUMP_PTR_MODE, (REG_READ(IQR_DUMP_PTR_MODE) & ~0x01fe0000u) | 0x00060000u);
    uint32_t ctrl = REG_READ(IQR_DUMP_CTRL);
    ctrl &= ~(0x80000000u | 0x00080000u | 0x00040000u);
    ctrl |= 0x00020000u;
    ctrl = (ctrl & ~0x0001ffffu) | 16384u;
    REG_WRITE(IQR_DUMP_CTRL, ctrl);
    __asm__ __volatile__("fence iorw, iorw" ::: "memory");
    REG_WRITE(IQR_DUMP_CTRL, ctrl | 0x80000000u);
    __asm__ __volatile__("fence iorw, iorw" ::: "memory");
}

static void iqr_parlio_start(void) {
    parl_io_dev_t *dev = &PARL_IO;
    uint32_t src_hz = 0;
    esp_clk_tree_enable_src((soc_module_clk_t)PARLIO_CLK_SRC_DEFAULT, true);
    esp_clk_tree_src_get_freq_hz((soc_module_clk_t)PARLIO_CLK_SRC_DEFAULT, ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED, &src_hz);
    hal_utils_clk_div_t div = {.integer = src_hz / IQR_RATE_HZ ? src_hz / IQR_RATE_HZ : 1};
    PERIPH_RCC_ATOMIC() {
        parlio_ll_enable_bus_clock(0, true);
        parlio_ll_reset_register(0);
    }
    PERIPH_RCC_ATOMIC() { parlio_ll_rx_reset_clock(dev); }
    parlio_ll_rx_reset_fifo(dev);
    PERIPH_RCC_ATOMIC() { parlio_ll_rx_enable_clock(dev, false); }
    parlio_ll_rx_start(dev, false);
    PERIPH_RCC_ATOMIC() {
        parlio_ll_rx_set_clock_source(dev, PARLIO_CLK_SRC_DEFAULT);
        parlio_ll_rx_set_clock_div(dev, &div);
    }
    parlio_ll_rx_set_bus_width(dev, 8);
    parlio_ll_rx_enable_clock_gating(dev, false);
    parlio_ll_rx_set_sample_clock_edge(dev, PARLIO_SAMPLE_EDGE_POS);
    parlio_ll_rx_set_bit_pack_order(dev, PARLIO_BIT_PACK_ORDER_LSB);
    parlio_ll_rx_set_soft_recv_mode(dev);
    parlio_ll_rx_set_recv_bit_len(dev, IQR_RING_BYTES * 8);
    parlio_ll_rx_set_eof_condition(dev, PARLIO_LL_RX_EOF_COND_RX_FULL);
    parlio_ll_rx_enable_timeout(dev, false);
    parlio_ll_rx_update_config(dev);
    for (int k = 0; k < 8; k++) {
        uint32_t sig = soc_parlio_signals[0].rx_units[0].data_sigs[k];
        if (iqr_pins[k] < 0) {
            esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ZERO_INPUT, sig, false);
        } else {
            gpio_input_enable(iqr_pins[k]);
            esp_rom_gpio_connect_in_signal(iqr_pins[k], sig, false);
        }
    }
}

static void iqr_parlio_stop(void) {
    parl_io_dev_t *dev = &PARL_IO;
    PERIPH_RCC_ATOMIC() { parlio_ll_rx_enable_clock(dev, false); }
    parlio_ll_rx_start_soft_recv(dev, false);
    parlio_ll_rx_start(dev, false);
    PERIPH_RCC_ATOMIC() { parlio_ll_enable_bus_clock(0, false); }
}

/* ---- the stream: runs until stopped (sdr_hw_stream_*) ---- */
static const uint32_t iqr_regs[] = {SRAM_OWNER_REG, IQR_SOURCE_CTRL, IQR_SOURCE_MUX, IQR_MODEM_CLOCK, IQR_FE_ENABLE,
                                    IQR_FE_PATH, IQR_DUMP_FORMAT, IQR_DUMP_PTR_MODE, IQR_DUMP_CTRL};
static struct {
    bool on;
    gdma_channel_handle_t ch;
    uint32_t saved[sizeof(iqr_regs) / sizeof(iqr_regs[0])];
    unsigned analog[2];
    unsigned next;          /* descriptor that fills next */
    uint64_t done;          /* descriptors filled since the start */
    int64_t t0;             /* esp_timer time of byte 0 (kept up to date) */
    int64_t last;           /* time of the last look */
    int64_t start;          /* esp_timer time of the start, fixed */
    int chan_id;            /* the GDMA channel's number */
} iqr;

static void iqr_stop(void) {
    if (!iqr.on && !iqr.ch) return;
    PERIPH_RCC_ATOMIC() { parlio_ll_rx_enable_clock(&PARL_IO, false); }
    if (iqr.ch) gdma_stop(iqr.ch);
    REG_WRITE(IQR_DUMP_CTRL, REG_READ(IQR_DUMP_CTRL) & ~0x80000000u);
    iqr_parlio_stop();
    for (int k = 0; k < 8; k++)
        if (iqr_pins[k] >= 0) gpio_reset_pin(iqr_pins[k]);
    for (int k = (int)(sizeof(iqr_regs) / sizeof(iqr_regs[0])) - 1; k >= 0; k--) REG_WRITE(iqr_regs[k], iqr.saved[k]);
    if (iqr.ch) {
        gdma_disconnect(iqr.ch);
        gdma_del_channel(iqr.ch);
        iqr.ch = 0;
    }
    if (iqr.on) rx_analog_restore(iqr.analog);
    iqr.on = false;
    rx_ready = false;                   /* the next tune prepares the receiver again */
}

/* The receiver must be tuned (prepare_rx). 0 or why not. */
static const char *iqr_start(unsigned lane, unsigned mode) {
    static char msg[64];
    if (iqr.on) return 0;
    if (lane > 2 && lane < 10) lane = 0;
    prepare_rx();
    rx_analog_apply(iqr.analog);
    for (unsigned k = 0; k < sizeof(iqr_regs) / sizeof(iqr_regs[0]); k++) iqr.saved[k] = REG_READ(iqr_regs[k]);
    iqr.on = true;
    gdma_channel_alloc_config_t ac = {0};
    esp_err_t e = gdma_new_ahb_channel(&ac, NULL, &iqr.ch);
    if (e != ESP_OK) {
        iqr.ch = 0;
        snprintf(msg, sizeof(msg), "gdma %s", esp_err_to_name(e));
        iqr_stop();
        return msg;
    }
    gdma_connect(iqr.ch, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_PARLIO, 0));
    gdma_get_channel_id(iqr.ch, &iqr.chan_id);
    gdma_strategy_config_t sc = {.owner_check = false, .auto_update_desc = true};
    gdma_apply_strategy(iqr.ch, &sc);
    gdma_transfer_config_t tc = {.max_data_burst_size = 32, .access_ext_mem = false};
    gdma_config_transfer(iqr.ch, &tc);

    uint8_t *ring = (uint8_t *)IQ_BUFFER;
    dma_descriptor_t *d = IQR_DESC;
    memset(ring, 0, IQR_RING_BYTES);
    for (unsigned k = 0; k < IQR_NODES; k++) {
        memset(&d[k], 0, sizeof(d[k]));
        d[k].dw0.size = IQR_NODE;
        d[k].dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
        d[k].dw0.suc_eof = k == IQR_NODES - 1;
        d[k].buffer = ring + k * IQR_NODE;
        d[k].next = &d[(k + 1) % IQR_NODES];
    }
    iqr_parlio_start();
    /* MODEM_DIAG out on the loopback pads (PARLIO reads them back) */
    for (int k = 0; k < 8; k++) {
        if (iqr_pins[k] < 0) continue;
        gpio_set_direction(iqr_pins[k], GPIO_MODE_INPUT_OUTPUT);
        gpio_pullup_dis(iqr_pins[k]);
        gpio_pulldown_dis(iqr_pins[k]);
        unsigned line = lane >= 10 ? lane - 10 + (unsigned)k - 1 : iqr_diag[lane][k];
        if (line > 31) line = 31;
        esp_rom_gpio_connect_out_signal(iqr_pins[k], MODEM_DIAG0_IDX + line, false, false);
    }
    iqr_enable_stream(mode);
    iqr.next = 0;
    iqr.done = 0;
    gdma_start(iqr.ch, (intptr_t)&d[0]);
    parlio_ll_rx_start_soft_recv(&PARL_IO, true);
    parlio_ll_rx_start(&PARL_IO, true);
    PERIPH_RCC_ATOMIC() { parlio_ll_rx_enable_clock(&PARL_IO, true); }
    iqr.t0 = iqr.last = iqr.start = esp_timer_get_time();
    return 0;
}

/* Bytes in the ring since the start, whole descriptors. The DMA says which
 * descriptor comes next (in_dscr: x + 1 of the one it fills, x); the
 * clock (40 bytes a microsecond) says which lap that is, so this may be
 * called seldom. Everything before descriptor x is complete. */
static uint64_t iqr_written(void) {
    if (!iqr.on) return 0;
    uint32_t a = AHB_DMA.channel[iqr.chan_id].in.in_dscr.val;
    uint32_t off = a - (uint32_t)(uintptr_t)IQR_DESC;
    int64_t now = esp_timer_get_time();
    if (off % sizeof(dma_descriptor_t) || off / sizeof(dma_descriptor_t) >= IQR_NODES) return iqr.done * IQR_NODE;
    int64_t k = (int64_t)((off / sizeof(dma_descriptor_t) + IQR_NODES - 1) % IQR_NODES);   /* x, being filled */
    /* where the clock says the DMA is, in descriptors (it fills mid-way on average) */
    int64_t est = (now - iqr.t0) * (int64_t)(IQR_RATE_HZ / 1000000u) / (int64_t)IQR_NODE;
    int64_t laps = (est - k + (int64_t)IQR_NODES / 2) / (int64_t)IQR_NODES;
    if (est - k + (int64_t)IQR_NODES / 2 < 0) laps = 0;
    int64_t x = k + laps * (int64_t)IQR_NODES;
    if (x < (int64_t)iqr.done) x = (int64_t)iqr.done;   /* never backwards */
    iqr.done = (uint64_t)x;
    /* the clock follows: the DMA is somewhere in descriptor x */
    int64_t lo = iqr.t0 + x * (int64_t)IQR_NODE / (int64_t)(IQR_RATE_HZ / 1000000u);
    int64_t hi = lo + (int64_t)IQR_NODE / (int64_t)(IQR_RATE_HZ / 1000000u);
    if (now < lo) iqr.t0 -= lo - now;
    else if (now > hi) iqr.t0 += now - hi;
    iqr.last = now;
    return iqr.done * IQR_NODE;
}

/* Test (FPV IQRING): the stream for ms, then stopped with the ring left as
 * it was. 0 or why not. */
static const char *sdr_iq_ring_run(unsigned ms, unsigned lane, unsigned mode, sdr_iq_ring_t *out) {
    memset(out, 0, sizeof(*out));
    size_t free_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const char *why = iqr_start(lane, mode);
    if (why) return why;
    out->heap_used = (uint32_t)(free_before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    int64_t t0 = esp_timer_get_time(), first = 0, now = t0, end = t0 + (int64_t)(ms ? ms : 1) * 1000;
    uint64_t w0 = 0, w = 0;
    while ((now = esp_timer_get_time()) < end + 2000) {
        uint64_t x = iqr_written();
        if (x != w) {
            if (!w) { first = now; w0 = x; }
            w = x;
            if (now >= end) break;      /* just after a descriptor: the ring is one stretch */
        } else if (!w && now - t0 > 50000) {
            why = "no data (PARLIO/DMA did not run)";
            break;
        }
    }
    unsigned last = (unsigned)((iqr.done + IQR_NODES - 1) % IQR_NODES);   /* the last complete one */
    PERIPH_RCC_ATOMIC() { parlio_ll_rx_enable_clock(&PARL_IO, false); }
    out->calls = (uint32_t)((w - w0) / IQR_NODE) + 1;   /* descriptors seen complete */
    out->bytes = (uint32_t)(w - w0) + IQR_NODE;
    out->span_us = (uint32_t)(now - first);
    out->gaps = 0;
    out->oldest = ((last + 2) % IQR_NODES) * IQR_NODE;
    out->valid = (IQR_NODES - 1) * IQR_NODE;
    out->size = IQR_RING_BYTES;
    iqr_stop();
    if (!why) out->ring = (const uint8_t *)IQ_BUFFER;
    return why;
}
