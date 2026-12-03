// TrackPoint (PS/2) - Sprintek-specific configuration
// Uses svalboard/pointing_device_ps2 module for PS/2 integration

#include "quantum.h"
#include "pointing_device.h"
#include "pointing_device_ps2.h"
#include "ps2.h"
#include "svalboard.h"
#include "pointing_detect.h"
#include "pointer_speed.h"
#include "trackpoint.h"

// Whether a PS/2 device answered Get Device ID at init, and the ID it sent.
static bool    tp_found = false;
static uint8_t tp_id    = 0;

void sval_pointer_identity(sval_pointer_identity_t *id) {
    id->built_for  = SVAL_SENSOR_TRACKPOINT;
    id->detected   = tp_found ? SVAL_SENSOR_TRACKPOINT : SVAL_SENSOR_NO_RESPONSE;
    id->product_id = tp_id;
    if (tp_found) id->flags |= SVAL_POINTER_INIT_OK;
}

uint8_t sval_pointer_own_bus(void) {
    return SVAL_BUS_PS2;
}

#ifndef SVAL_POINTING_AUTO
// The PS/2 driver claims a PIO state machine and program each time it starts, so a
// TrackPoint build doesn't start it again: after the boot search, it stops looking.
uint8_t sval_pointer_retry_own(void) {
    return tp_found ? SVAL_RETRY_OK : SVAL_RETRY_STOP;
}
#endif

// The Pointer speed, as a DPI (800 is 1:1; pointer_speed.h). 0 until the half
// with the board's settings sends one, which is also 1:1. A TrackPoint has no
// DPI to set, so the speed is applied here, to its counts.
static uint16_t        tp_cpi = 0;
static sval_tp_scale_t tp_scale;

static void sval_tp_apply_cpi(uint16_t cpi) {
    tp_cpi = cpi;
}

#ifndef SVAL_POINTING_AUTO
void pointing_device_driver_set_cpi(uint16_t cpi) {
    sval_tp_apply_cpi(cpi);
}

uint16_t pointing_device_driver_get_cpi(void) {
    return tp_cpi;
}
#endif

// Drops every byte waiting in the PS/2 receive queue. While the stick streams,
// motion bytes and command ACKs share that queue, and ps2_host_send() takes the
// next byte in it as its ACK, so stale bytes must go before a command is sent.
// The short wait lets a byte already on the wire land first (one takes ~1.1 ms).
static void tp_drain_rx(void) {
    wait_ms(2);
    while (pbuf_has_data()) {
        ps2_host_recv();
    }
}

static void tp_configure(void);

// ---- Press to select (the IBM TrackPoint command set, as in Linux's
// drivers/input/mouse/trackpoint.c): E2 80 <addr> reads a RAM byte (the value
// follows the ACKs), E2 47 <addr> <mask> toggles the bits set in <mask>, and
// E2 81 <addr> <value> writes a byte. Press to select is bit 0 of 0x2C.
#define TP_COMMAND 0xE2
#define TP_READ_MEM 0x80
#define TP_WRITE_MEM 0x81
#define TP_TOGGLE 0x47
#define TP_REG_PTSON 0x2C
#define TP_MASK_PTSON 0x01

static bool          tp_pts_on = SVAL_TP_PRESS_TO_SELECT;
static volatile bool tp_pts_pending;  // a change waits for the pointing poll
static bool          tp_pts_ok;       // the last read back matched tp_pts_on
static uint8_t       tp_pts_reg;      // 0x2C as last read

// Sends E2 and its arguments; true when the stick ACKed every byte.
static bool tp_command(uint8_t sub, uint8_t addr, uint8_t value, uint8_t nargs) {
    ps2_error = PS2_ERR_NONE;
    bool ok   = ps2_host_send(TP_COMMAND) == PS2_ACK;
    ok        = ps2_host_send(sub) == PS2_ACK && ok;
    ok        = ps2_host_send(addr) == PS2_ACK && ok;
    if (nargs > 1) ok = ps2_host_send(value) == PS2_ACK && ok;
    return ok && ps2_error == PS2_ERR_NONE;
}

static bool tp_read_mem(uint8_t addr, uint8_t *value) {
    if (!tp_command(TP_READ_MEM, addr, 0, 1)) return false;
    *value = ps2_host_recv_response();
    return ps2_error == PS2_ERR_NONE;
}

// Reads 0x2C and changes it only if bit 0 differs from the setting, then reads
// it back. A toggle with mask 0 (what the start sent before) changes nothing.
// The toggle is what Linux sends; a stick that ignores it gets the byte written.
static void tp_apply_press_to_select(void) {
    uint8_t reg;
    bool    want = tp_pts_on;
    tp_pts_ok    = false;
    if (!tp_read_mem(TP_REG_PTSON, &reg)) return;
    if (((reg & TP_MASK_PTSON) != 0) != want) {
        tp_command(TP_TOGGLE, TP_REG_PTSON, TP_MASK_PTSON, 2);
        if (!tp_read_mem(TP_REG_PTSON, &reg)) return;
        if (((reg & TP_MASK_PTSON) != 0) != want) {
            tp_command(TP_WRITE_MEM, TP_REG_PTSON, reg ^ TP_MASK_PTSON, 2);
            if (!tp_read_mem(TP_REG_PTSON, &reg)) return;
        }
    }
    tp_pts_reg = reg;
    tp_pts_ok  = ((reg & TP_MASK_PTSON) != 0) == want;
}

void sval_tp_set_press_to_select(bool on) {
    tp_pts_on      = on;
    tp_pts_ok      = false;
    tp_pts_pending = true;
}

bool sval_tp_press_to_select(void) {
    return tp_pts_on;
}

bool sval_tp_press_to_select_confirmed(uint8_t *reg) {
    if (reg) *reg = tp_pts_reg;
    return tp_pts_ok && !tp_pts_pending;
}

// Override get_report to apply axis rotation for svalboard orientation, then the Pointer speed
report_mouse_t pointing_device_driver_get_report(report_mouse_t mouse_report) {
    mouse_report = ps2_mouse_get_report(mouse_report);

    // The stick reset itself mid-stream (the PS/2 module saw its self-test result):
    // its settings are back at their defaults and its stream may be off.
    if (ps2_mouse_take_reset()) {
        tp_drain_rx();
        ps2_mouse_disable_data_reporting();
        tp_drain_rx();
        tp_configure();
    }

    // Press to select changed: the stream stops while the stick is set, so the
    // commands read their own ACKs and the packets after start on a boundary.
    if (tp_pts_pending && tp_found) {
        tp_pts_pending = false;
        tp_drain_rx();
        ps2_mouse_disable_data_reporting();
        tp_drain_rx();
        tp_apply_press_to_select();
        ps2_mouse_enable_data_reporting();
    }

    // 90° rotation: x=y, y=-x
    int16_t swap = mouse_report.x;
    mouse_report.x = mouse_report.y;
    mouse_report.y = -swap;

    // At 800 (and before any speed is set) the counts pass through untouched.
    int32_t x, y;
    sval_tp_scale(&tp_scale, tp_cpi, mouse_report.x, mouse_report.y, &x, &y);
    const int32_t lim = (1L << (8 * sizeof(mouse_xy_report_t) - 1)) - 1;
    mouse_report.x    = x > lim ? lim : x < -lim ? -lim : x;
    mouse_report.y    = y > lim ? lim : y < -lim ? -lim : y;

    return mouse_report;
}

void pointing_device_init_kb(void) {
    // TrackPoint-specific initialization. The Sprintek commands below are the IBM
    // TrackPoint set: E2 47 <addr> <mask> toggles RAM bits and E2 81 <addr> <value> writes
    // one; the stick ACKs each byte and sends nothing else, so nothing waits for a reply
    // (a wait would time out, 100 ms each). Only E2 80 <addr> (read) answers with a byte.
    ps2_mouse_disable_data_reporting();

    // Get Device ID: a PS/2 device ACKs (0xFA) and sends its ID. The stream has been on
    // since the PS/2 module started it, so motion bytes can sit in the receive queue ahead
    // of the ACK, and ps2_host_send() takes the next queued byte as its ACK. Empty the queue
    // first (the short wait lets a byte already on the wire land; one takes ~1.1 ms), and
    // try again if a byte other than the ACK came back. No answer at all ends it.
    tp_found = false;
    for (uint8_t tries = 0; tries < 3 && !tp_found; tries++) {
        wait_ms(2);
        while (pbuf_has_data()) {
            ps2_host_recv();
        }
        ps2_error = PS2_ERR_NONE;
        tp_found  = ps2_host_send(0xF2) == PS2_ACK;
        if (ps2_error == PS2_ERR_NODATA) break;
    }
    tp_id = tp_found ? ps2_host_recv_response() : 0;

    tp_configure();

    pointing_device_init_user();
}

// The stick's settings, then the stream on: at the start, and again when the stick
// resets itself mid-stream (a power dip), which puts them back at their defaults.
static void tp_configure(void) {
    // Press to select (Z tap) as set; off unless a build or a setting turns it on.
    if (tp_found) {
        tp_pts_pending = false;
        tp_apply_press_to_select();
    }

    // Disable drift correction (Sprintek command)
    uint8_t val;
    PS2_MOUSE_SEND(0xE2, "pts: 0xE2");
    PS2_MOUSE_SEND(0x80, "pts: 0x80");
    PS2_MOUSE_SEND(0xFA, "pts: 0xFA");
    val = ps2_host_recv_response();

    if (~val & 0x10) {
        PS2_MOUSE_SEND(0xE2, "pts: 0xE2");
        PS2_MOUSE_SEND(0x47, "pts: 0x47");
        PS2_MOUSE_SEND(0xFA, "pts: 0xFA");
        PS2_MOUSE_SEND(0x10, "pts: 0x10");
    }

    // Set deadzone (increase to reduce tail drift)
    PS2_MOUSE_SEND(0xE2, "pts: 0xE2");
    PS2_MOUSE_SEND(0x81, "pts: 0x81");
    PS2_MOUSE_SEND(0x92, "pts: 0x92");
    PS2_MOUSE_SEND(0x15, "pts: 0x15");  // Experiment with this value if needed

    // Disable double Z tap
    PS2_MOUSE_SEND(0xE2, "pts: 0xE2");
    PS2_MOUSE_SEND(0x81, "pts: 0x81");
    PS2_MOUSE_SEND(0x5E, "pts: 0x5E");
    PS2_MOUSE_SEND(0x00, "pts: 0x00");

    ps2_mouse_enable_data_reporting();
}

void recalibrate_pointer(void) {
    // Stop the stream and empty the queue, so each command reads its own ACK,
    // and the packets that follow start on a packet boundary.
    tp_drain_rx();
    ps2_mouse_disable_data_reporting();
    tp_drain_rx();

    // Recalibrate (Sprintek E2 51). The device answers each byte with an ACK
    // and sends nothing else.
    PS2_MOUSE_SEND(0xE2, "pts: 0xE2");
    PS2_MOUSE_SEND(0x51, "pts: 0x51");
    tp_drain_rx();

    // Turn the stream back on. The stick may still be recalibrating and miss
    // the first request, so try again until it ACKs.
    for (uint8_t tries = 0; tries < 3; tries++) {
        if (ps2_host_send(PS2_MOUSE_CMD_ENABLE_DATA_REPORTING) == PS2_ACK) {
            break;
        }
        tp_drain_rx();
    }
}
