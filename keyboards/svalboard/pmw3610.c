// Copyright 2026 Morgan Venable
// SPDX-License-Identifier: GPL-2.0-or-later
//
// PMW3610 three-wire SPI and start sequence; see pmw3610.h.
#include "pmw3610.h"
#include "pointing_squal.h"

#ifdef SVAL_PMW3610_HOST_TEST
// The host test supplies the pins and a simulated sensor (tests/sval_pointing/pmw3610_test.c).
#    include "pmw3610_test_hal.h"
#else
#    include "quantum.h"
#    ifndef PMW3610_CS_PIN
#        define PMW3610_CS_PIN GP25
#        define PMW3610_SCLK_PIN GP26
#        define PMW3610_SDIO_PIN GP27
#    endif
static inline void pin_release(pin_t pin) { gpio_set_pin_input_high(pin); }
static inline void pin_drive(pin_t pin, bool high) { gpio_set_pin_output(pin); gpio_write_pin(pin, high); }
static inline void pin_set(pin_t pin, bool high) { gpio_write_pin(pin, high); } // already an output
static inline bool pin_read(pin_t pin) { return gpio_read_pin(pin); }
#    define p3610_wait_us(us) wait_us(us)
#    define p3610_wait_ms(ms) wait_ms(ms)
#endif

// Half a clock period: 1 us, so about 500 kHz with the GPIO calls.
#define HALF_US 1

uint8_t pmw3610_cpi_to_step(uint16_t cpi) {
    uint16_t step = (uint16_t)((cpi + PMW3610_CPI_STEP / 2) / PMW3610_CPI_STEP);
    if (step < PMW3610_CPI_MIN / PMW3610_CPI_STEP) step = PMW3610_CPI_MIN / PMW3610_CPI_STEP;
    if (step > PMW3610_CPI_MAX / PMW3610_CPI_STEP) step = PMW3610_CPI_MAX / PMW3610_CPI_STEP;
    return (uint8_t)step;
}

uint16_t pmw3610_step_to_cpi(uint8_t step) {
    return (uint16_t)(step & PMW3610_RES_STEP_MASK) * PMW3610_CPI_STEP;
}

static int16_t p3610_sign_extend12(uint16_t v) {
    return (int16_t)((v & 0x800) ? (v | 0xF000) : (v & 0x0FFF));
}

bool pmw3610_parse_burst(const uint8_t buf[4], pmw3610_burst_t *out) {
    out->motion = buf[0];
    out->dx     = p3610_sign_extend12((uint16_t)((buf[3] & 0xF0) << 4) | buf[1]);
    out->dy     = p3610_sign_extend12((uint16_t)((buf[3] & 0x0F) << 8) | buf[2]);
    return (buf[0] & PMW3610_MOTION_MOT) != 0;
}

void pmw3610_quality_read(const uint8_t *buf, struct sval_squal_read *q) {
    memset(q, 0, sizeof(*q));
    q->motion  = buf[0] & PMW3610_MOTION_MOT;
    q->squal   = buf[4];
    q->shutter = (uint16_t)((buf[5] << 8) | buf[6]);
}

void pmw3610_pace_init(pmw3610_pace_t *p, uint32_t now_us) {
    memset(p, 0, sizeof(*p));
    p->last_us   = now_us;
    p->due_us    = now_us;
    p->period_us = PMW3610_PACE_PERIOD_US;
}

void pmw3610_pace_report(pmw3610_pace_t *p, uint32_t now_us, int16_t x, int16_t y) {
    uint32_t gap = now_us - p->report_us;
    bool     steady = p->have_report && gap <= 2 * p->period_us;
    if (steady) { // the rate the sensor runs at: a running average, held to a sane range
        uint32_t g = gap < PMW3610_PACE_PERIOD_MIN_US ? PMW3610_PACE_PERIOD_MIN_US : gap > PMW3610_PACE_PERIOD_MAX_US ? PMW3610_PACE_PERIOD_MAX_US : gap;
        p->period_us = (3 * p->period_us + g) / 4;
    }
    p->report_us   = now_us;
    p->have_report = true;
    p->x += x;
    p->y += y;
    // Out by the next report. The reports keep the sensor's own steady clock, so the time due
    // moves on by one period, whenever the loop happened to read this one (up to a loop late),
    // pulled an eighth of the way toward this read's own guess (it was made about a loop ago, so
    // the next comes about 3/4 period from now) so it can't drift, and kept between half a
    // period and two periods ahead. The first after a pause goes now.
    if (!steady) {
        p->due_us = now_us;
    } else {
        uint32_t guess = now_us + p->period_us * 3 / 4;
        uint32_t due   = p->due_us + p->period_us;
        due += (uint32_t)((int32_t)(guess - due) / 8);
        if ((int32_t)(due - now_us) < (int32_t)(p->period_us / 2)) due = now_us + p->period_us / 2;
        if ((int32_t)(due - now_us) > (int32_t)(2 * p->period_us)) due = now_us + 2 * p->period_us;
        p->due_us = due;
    }
}

bool pmw3610_pace_take(pmw3610_pace_t *p, uint32_t now_us, int16_t *x, int16_t *y) {
    uint32_t from = p->last_us;
    p->last_us    = now_us;
    *x = *y = 0;
    if (p->x == 0 && p->y == 0) return false;
    int32_t left = (int32_t)(p->due_us - now_us);
    int32_t tx, ty;
    if (left <= 0) {
        tx = p->x;
        ty = p->y;
    } else {
        // This loop's share of what's left: the time since the last take over the time from it to due.
        int32_t span = (int32_t)(p->due_us - from);
        int32_t step = (int32_t)(now_us - from);
        tx = p->x * step / span;
        ty = p->y * step / span;
    }
    if (tx > INT16_MAX) tx = INT16_MAX;
    if (tx < -INT16_MAX) tx = -INT16_MAX;
    if (ty > INT16_MAX) ty = INT16_MAX;
    if (ty < -INT16_MAX) ty = -INT16_MAX;
    p->x -= tx;
    p->y -= ty;
    *x = (int16_t)tx;
    *y = (int16_t)ty;
    return tx || ty;
}

void pmw3610_orient(const pmw3610_burst_t *b, int16_t *x, int16_t *y) {
    *x = b->dy;
    *y = (int16_t)-b->dx;
}

// Mode 3: the clock idles high. The sensor takes a bit on the rising edge and puts its next
// bit out on the falling edge, so each bit is: clock low, data, wait, clock high, (sample), wait.
static void p3610_select_chip(void) {
    pin_drive(PMW3610_SCLK_PIN, true);
    pin_drive(PMW3610_CS_PIN, false);
    p3610_wait_us(PMW3610_T_NCS_SCLK);
}

static void p3610_deselect_chip(void) {
    pin_drive(PMW3610_CS_PIN, true);
}

static void p3610_send_byte(uint8_t byte) {
    pin_drive(PMW3610_SDIO_PIN, byte & 0x80);
    for (uint8_t i = 0; i < 8; i++) {
        pin_set(PMW3610_SCLK_PIN, false);
        pin_set(PMW3610_SDIO_PIN, byte & (0x80 >> i));
        p3610_wait_us(HALF_US);
        pin_set(PMW3610_SCLK_PIN, true);
        p3610_wait_us(HALF_US);
    }
}

// SDIO is released first, so the line has one driver at a time.
static uint8_t p3610_receive_byte(void) {
    uint8_t value = 0;
    for (uint8_t i = 0; i < 8; i++) {
        pin_set(PMW3610_SCLK_PIN, false);
        p3610_wait_us(HALF_US);
        pin_set(PMW3610_SCLK_PIN, true);
        value = (uint8_t)((value << 1) | pin_read(PMW3610_SDIO_PIN));
        p3610_wait_us(HALF_US);
    }
    return value;
}

uint8_t pmw3610_read(uint8_t reg) {
    p3610_select_chip();
    p3610_send_byte(reg & 0x7F);
    pin_release(PMW3610_SDIO_PIN);
    p3610_wait_us(PMW3610_T_SRAD);
    uint8_t value = p3610_receive_byte();
    p3610_deselect_chip();
    p3610_wait_us(PMW3610_T_SRX);
    return value;
}

void pmw3610_write(uint8_t reg, uint8_t value) {
    p3610_select_chip();
    p3610_send_byte(reg | 0x80);
    p3610_send_byte(value);
    p3610_wait_us(PMW3610_T_SCLK_NCS_WRITE);
    p3610_deselect_chip();
    pin_release(PMW3610_SDIO_PIN);
    p3610_wait_us(PMW3610_T_SWX);
}

static void p3610_clock_on(void) {
    pmw3610_write(PMW3610_REG_SPI_CLK_ON_REQ, PMW3610_SPI_CLK_ON);
    p3610_wait_us(PMW3610_T_CLK_ON);
}

static void p3610_clock_off(void) {
    pmw3610_write(PMW3610_REG_SPI_CLK_ON_REQ, PMW3610_SPI_CLK_OFF);
}

void pmw3610_write_clocked(uint8_t reg, uint8_t value) {
    p3610_clock_on();
    pmw3610_write(reg, value);
    p3610_clock_off();
}

void pmw3610_burst(uint8_t *buf, uint8_t len) {
    p3610_select_chip();
    p3610_send_byte(PMW3610_REG_BURST_READ);
    pin_release(PMW3610_SDIO_PIN);
    p3610_wait_us(PMW3610_T_SRAD);
    for (uint8_t i = 0; i < len; i++) buf[i] = p3610_receive_byte();
    p3610_deselect_chip(); // ends the burst (tBEXIT)
    p3610_wait_us(PMW3610_T_SRX);
}

void pmw3610_release_pins(void) {
    pin_release(PMW3610_SDIO_PIN);
    pin_release(PMW3610_SCLK_PIN);
    pin_release(PMW3610_CS_PIN);
}

// Page 1 RES_STEP, read with the clock on and page 1 selected, then page 0 again.
uint8_t pmw3610_read_res_step(void) {
    p3610_clock_on();
    pmw3610_write(PMW3610_REG_SPI_PAGE, PMW3610_PAGE1);
    uint8_t v = pmw3610_read(PMW3610_REG_RES_STEP_P1);
    pmw3610_write(PMW3610_REG_SPI_PAGE, PMW3610_PAGE0);
    p3610_clock_off();
    return v;
}

bool pmw3610_set_cpi(uint16_t cpi, uint8_t *step_out) {
    uint8_t step = pmw3610_cpi_to_step(cpi);
    p3610_clock_on();
    pmw3610_write(PMW3610_REG_SPI_PAGE, PMW3610_PAGE1);
    uint8_t v = pmw3610_read(PMW3610_REG_RES_STEP_P1);
    v       = (uint8_t)((v & (uint8_t)~PMW3610_RES_STEP_MASK) | step);
    pmw3610_write(PMW3610_REG_RES_STEP_P1, v);
    uint8_t back = pmw3610_read(PMW3610_REG_RES_STEP_P1);
    pmw3610_write(PMW3610_REG_SPI_PAGE, PMW3610_PAGE0);
    p3610_clock_off();
    if (step_out) *step_out = back;
    return (back & PMW3610_RES_STEP_MASK) == step;
}

void pmw3610_set_rest(bool rest) {
    pmw3610_write_clocked(PMW3610_REG_PERFORMANCE, rest ? PMW3610_PERFORMANCE_REST : PMW3610_PERFORMANCE_AWAKE);
}

uint8_t pmw3610_start(uint16_t cpi, bool rest) {
    // The serial port reset (nCS high, low, high), then the power-up reset.
    pin_drive(PMW3610_SCLK_PIN, true);
    pin_drive(PMW3610_CS_PIN, true);
    p3610_wait_us(10);
    pin_drive(PMW3610_CS_PIN, false);
    p3610_wait_us(10);
    pin_drive(PMW3610_CS_PIN, true);
    p3610_wait_us(10);
    pmw3610_write(PMW3610_REG_POWER_UP_RESET, PMW3610_POWER_UP_RESET);
    p3610_wait_ms(PMW3610_RESET_MS);
    if (pmw3610_read(PMW3610_REG_PRODUCT_ID) != PMW3610_PRODUCT_ID || pmw3610_read(PMW3610_REG_INV_PRODUCT_ID) != PMW3610_INV_PRODUCT_ID) return PMW3610_START_NO_ID;
    // The self-test: clear OBSERVATION; a running sensor sets its low bits again within 10 ms.
    p3610_clock_on();
    pmw3610_write(PMW3610_REG_OBSERVATION, 0x00);
    p3610_clock_off();
    p3610_wait_ms(PMW3610_OBSERVATION_MS);
    if ((pmw3610_read(PMW3610_REG_OBSERVATION) & PMW3610_OBSERVATION_OK) != PMW3610_OBSERVATION_OK) return PMW3610_START_OBSERVATION;
    // Motion, Delta_X_L, Delta_Y_L and Delta_XY_H read once, whatever they hold.
    for (uint8_t reg = PMW3610_REG_MOTION; reg <= PMW3610_REG_DELTA_XY_H; reg++) pmw3610_read(reg);
    p3610_clock_on();
    pmw3610_write(PMW3610_REG_PERFORMANCE, rest ? PMW3610_PERFORMANCE_REST : PMW3610_PERFORMANCE_AWAKE);
    pmw3610_write(PMW3610_REG_RUN_DOWNSHIFT, PMW3610_RUN_DOWNSHIFT_INIT);
    pmw3610_write(PMW3610_REG_REST1_RATE, PMW3610_REST1_RATE_INIT);
    pmw3610_write(PMW3610_REG_REST1_DOWNSHIFT, PMW3610_REST1_DOWNSHIFT_INIT);
    p3610_clock_off();
    if (!pmw3610_set_cpi(cpi, NULL)) return PMW3610_START_CPI;
    pin_release(PMW3610_SDIO_PIN);
    return PMW3610_START_OK;
}
