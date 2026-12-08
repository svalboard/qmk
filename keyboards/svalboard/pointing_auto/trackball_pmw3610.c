// Copyright 2026 Morgan Venable
// SPDX-License-Identifier: GPL-2.0-or-later
//
// PMW3610 trackball (pmw3610.h) as a pointing_auto driver. The boot probe finds it by its
// three-wire Product_ID pair (pointing_detect.c); this starts it, reads its motion when its
// MOTION line (GP23, active low) says there is some, paces that motion out over the main
// loop's passes (pmw3610.h), and keeps it running: a health check
// every 3 s, and restarts after a loss, as the PMW33xx path does (trackball/trackball.c).
#include "quantum.h"
#include "pointing_device.h"
#include "pointing_detect.h"
#include "pointing_auto.h"
#include "squal.h"
#include "../pmw3610.h"

#ifndef PMW3610_MOTION_PIN
#    define PMW3610_MOTION_PIN GP23
#endif
// Without a MOTION edge the sensor is still read this often, in case the line is not wired.
#define PMW3610_POLL_MS 8
#define PMW3610_CHECK_MS 3000
#define PMW3610_RECOVER_FIRST_MS 1000
#define PMW3610_RECOVER_TRIES 5
#define PMW3610_SLOW_PROBE_MS 30000

static uint16_t cached_cpi   = 0;  // the CPI asked for (0: none yet, the sensor's own)
static uint8_t  res_step     = 0;  // RES_STEP as read back after the last start or change
static uint8_t  perf_shadow  = 0;  // PERFORMANCE as written
static bool     running      = false;
static bool     was_running  = false;
static uint8_t  product_id   = 0;
static uint8_t  inverse_id   = 0;
static uint8_t  start_result = 0xFF; // enum pmw3610_start_result of the last start (0xFF: none)
static uint8_t  last_motion  = 0;
static bool     have_motion  = false;
static uint32_t poll_at      = 0;
static uint32_t check_at     = 0;
static uint32_t recover_at   = 0;
static uint16_t recover_wait = 0;
static uint8_t  recover_fails = 0;
static bool     gave_up      = false;
// Diagnostics (Scan Lab op 0x13): reads, reads that had motion, and the MOTION line's low reads.
static uint16_t n_reads = 0, n_moving = 0, n_motion_low = 0;
static pmw3610_pace_t pace;

// The ChibiOS system timer runs at 1 MHz on the RP2040 (scanlab.c reads it the same way).
_Static_assert(CH_CFG_ST_FREQUENCY == 1000000, "pacing assumes a 1 MHz system timer");
static inline uint32_t sensor_now_us(void) {
    return (uint32_t)chVTGetSystemTimeX();
}

static bool rest_wanted(void) {
    return (global_saved_values.idle_flags & SVAL_IDLE_POINTER_REST) != 0;
}

static bool pmw3610_drv_init(void) {
    gpio_set_pin_input_high(PMW3610_MOTION_PIN);
    bool    rest = rest_wanted();
    uint8_t r    = pmw3610_start(cached_cpi ? cached_cpi : 800, rest);
    start_result = r;
    uint8_t p = pmw3610_read(PMW3610_REG_PRODUCT_ID), i = pmw3610_read(PMW3610_REG_INV_PRODUCT_ID);
    if (!was_running || sval_pmw33xx_classify(p, i) != SVAL_SENSOR_NO_RESPONSE) {
        product_id = p;
        inverse_id = i;
    }
    running = r == PMW3610_START_OK;
    if (running) {
        sval_squal_set_capable(SVAL_SQUAL_SENSOR_PMW3610); // Sval 0x39 (squal.c)
        perf_shadow   = rest ? PMW3610_PERFORMANCE_REST : PMW3610_PERFORMANCE_AWAKE;
        res_step      = pmw3610_read_res_step();
        was_running   = true;
        recover_fails = 0;
        gave_up       = false;
        check_at      = timer_read32();
        pmw3610_pace_init(&pace, sensor_now_us());
    } else {
        sval_squal_set_down();
        dprintf("PMW3610: start failed (%u)\n", r);
    }
    return running;
}

// Product_ID, Inverse_Product_ID and PERFORMANCE as the start left them (page 0 reads only).
// A sensor that lost power answers nothing, or its PERFORMANCE is back at its default.
static bool sensor_answers(void) {
    return pmw3610_read(PMW3610_REG_PRODUCT_ID) == PMW3610_PRODUCT_ID && pmw3610_read(PMW3610_REG_INV_PRODUCT_ID) == PMW3610_INV_PRODUCT_ID && pmw3610_read(PMW3610_REG_PERFORMANCE) == perf_shadow;
}

static bool sensor_running(void) {
    uint32_t now = timer_read32();
    if (running) {
        if (timer_elapsed32(check_at) < PMW3610_CHECK_MS) return true;
        check_at = now;
        if (sensor_answers()) return true;
        wait_us(500);
        if (sensor_answers()) return true;
        running      = false;
        sval_squal_set_down();
        recover_wait = 0;
        recover_at   = now;
        dprintf("PMW3610: failed its health check, restarting\n");
    }
    if (!was_running) return false; // the search starts a sensor that never ran
    if (gave_up) {
        if (timer_elapsed32(recover_at) < PMW3610_SLOW_PROBE_MS) return false;
        recover_at = now;
        if (pmw3610_read(PMW3610_REG_PRODUCT_ID) != PMW3610_PRODUCT_ID) return false;
        return pmw3610_drv_init();
    }
    if (timer_elapsed32(recover_at) < recover_wait) return false;
    recover_at = now;
    if (pmw3610_drv_init()) {
        recover_wait = 0;
        return true;
    }
    if (++recover_fails >= PMW3610_RECOVER_TRIES) {
        gave_up = true;
        return false;
    }
    recover_wait = recover_wait ? recover_wait * 2 : PMW3610_RECOVER_FIRST_MS;
    return false;
}

// Reads the sensor when its MOTION line says there is a report (or every PMW3610_POLL_MS),
// and hands a report with motion to the pacing.
static void pmw3610_read_motion(uint32_t now_us) {
    bool line_low = !gpio_read_pin(PMW3610_MOTION_PIN);
    if (!line_low && timer_elapsed32(poll_at) < PMW3610_POLL_MS) return;
    poll_at = timer_read32();
    if (line_low && n_motion_low < 0xFFFF) n_motion_low++;
    // While a host polls Sval 0x39 (squal.c) the burst runs on into SQUAL and the shutter.
    bool    quality = sval_squal_wanted();
    uint8_t buf[PMW3610_BURST_MAX_LEN];
    uint8_t len = quality ? PMW3610_BURST_QUALITY_LEN : PMW3610_BURST_MOTION_LEN;
    pmw3610_burst(buf, len);
    pmw3610_burst_t b;
    bool            moved = pmw3610_parse_burst(buf, &b);
    last_motion = b.motion;
    have_motion = true;
    if (n_reads < 0xFFFF) n_reads++;
    if (quality) {
        sval_squal_read_t q;
        pmw3610_quality_read(buf, &q);
        sval_squal_record(&q);
    }
    if (!moved) return;
    if (n_moving < 0xFFFF) n_moving++;
    int16_t x, y;
    pmw3610_orient(&b, &x, &y); // the trackball mount's turn (pmw3610.h)
    pmw3610_pace_report(&pace, now_us, x, y);
}

static report_mouse_t pmw3610_drv_get_report(report_mouse_t mouse_report) {
    if (!sensor_running()) return mouse_report;
    uint32_t now_us = sensor_now_us();
    pmw3610_read_motion(now_us);
    int16_t x, y;
    if (pmw3610_pace_take(&pace, now_us, &x, &y)) { // smooth at the loop's rate (pmw3610.h)
        mouse_report.x = CONSTRAIN_HID_XY(x);
        mouse_report.y = CONSTRAIN_HID_XY(y);
    }
    return mouse_report;
}

static uint16_t pmw3610_drv_get_cpi(void) {
    return running ? pmw3610_step_to_cpi(res_step) : pmw3610_step_to_cpi(pmw3610_cpi_to_step(cached_cpi ? cached_cpi : 800));
}

static void pmw3610_drv_set_cpi(uint16_t cpi) {
    if (cpi == cached_cpi) return;
    cached_cpi = cpi;
    if (!running) return;
    uint8_t back = 0;
    if (!pmw3610_set_cpi(cpi, &back)) pmw3610_set_cpi(cpi, &back);
    res_step = back;
}

static void pmw3610_identity(sval_pointer_identity_t *id) {
    id->built_for          = SVAL_SENSOR_PMW3610;
    id->product_id         = product_id;
    id->inverse_product_id = inverse_id;
    id->detected           = sval_pmw33xx_classify(product_id, inverse_id);
    if (running) id->flags |= SVAL_POINTER_INIT_OK;
}

static void pmw3610_rest_apply(void) {
    if (!running) return;
    bool rest   = rest_wanted();
    perf_shadow = rest ? PMW3610_PERFORMANCE_REST : PMW3610_PERFORMANCE_AWAKE;
    pmw3610_set_rest(rest);
}

// sensor_config2 carries PERFORMANCE here (0xFD: always awake; 0x0D: rest modes allowed).
static void pmw3610_status(sval_idle_status_t *st) {
    st->sensor_present = running;
    st->sensor_config2 = perf_shadow;
    st->sensor_mode    = 0;
    if (running && have_motion) st->sensor_mode = 0x80;
}

// Scan Lab op 0x13 (scanlab.c): a live look at the sensor's registers, for bring-up. Only the
// half with USB reads the bus here (from the main loop); on the other half the split link's
// callback asks, and it can preempt a read in progress, so that half sends what it has.
static void pmw3610_regs(uint8_t *out, uint8_t len) {
    if (len < 22) return;
    out[0] = SVAL_SENSOR_PMW3610;
    out[1] = running;
    out[2] = start_result;
    out[14] = last_motion;
    out[15] = recover_fails | (gave_up ? 0x80 : 0);
    out[16] = n_reads & 0xFF;
    out[17] = n_reads >> 8;
    out[18] = n_moving & 0xFF;
    out[19] = n_moving >> 8;
    out[20] = n_motion_low & 0xFF;
    out[21] = n_motion_low >> 8;
    if (!is_keyboard_master()) {
        out[3] = product_id;
        out[4] = inverse_id;
        return;
    }
    out[3] = pmw3610_read(PMW3610_REG_PRODUCT_ID);
    out[4] = pmw3610_read(PMW3610_REG_INV_PRODUCT_ID);
    out[5] = pmw3610_read(PMW3610_REG_REVISION_ID);
    out[6] = pmw3610_read(PMW3610_REG_OBSERVATION);
    out[7] = pmw3610_read(PMW3610_REG_PERFORMANCE);
    out[8] = pmw3610_read(PMW3610_REG_RUN_DOWNSHIFT);
    out[9] = pmw3610_read(PMW3610_REG_REST1_RATE);
    out[10] = pmw3610_read(PMW3610_REG_REST1_DOWNSHIFT);
    out[11] = pmw3610_read(PMW3610_REG_SQUAL);
    out[12] = pmw3610_read_res_step();
    out[13] = !gpio_read_pin(PMW3610_MOTION_PIN);
}

const sval_pointer_driver_t sval_driver_pmw3610 = {
    .sensor     = SVAL_SENSOR_PMW3610,
    .init       = pmw3610_drv_init,
    .get_report = pmw3610_drv_get_report,
    .get_cpi    = pmw3610_drv_get_cpi,
    .set_cpi    = pmw3610_drv_set_cpi,
    .identity   = pmw3610_identity,
    .rest_apply = pmw3610_rest_apply,
    .status     = pmw3610_status,
    .regs       = pmw3610_regs,
};
