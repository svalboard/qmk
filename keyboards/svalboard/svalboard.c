#include "svalboard.h"
#include "pointing_detect.h"
#include "pointer_reprobe.h"
#if VIA_ENABLE
#    include "via.h"
#endif
#include "version.h"
#include "split_common/transactions.h"
#include <string.h>
#include <stddef.h>
#include QMK_KEYBOARD_H
#include "usb_main.h"
#include "suspend.h"
#include "scanlab.h"
#include "keytest.h"
#include "typing_pause.h"
#include "flicker_latch.h"
#include "squal.h"
#include "debounce_sval.h"
#include "pad_gestures.h"
#include "scroll_speed.h"
#include "pointer_speed.h"
#include "wheel_pace.h"
#include "sval.h"
#include "pointing_motion.h" // after sval.h: needs the generated fragment ids
#include "identity.h"
#include "automouse_threshold.h"
#ifdef SVAL_SCROLL_TEST
#    include "scroll_test.h"
#endif
#include "build_reset.h"
#include "app_rules_kb.h"
#include "link_light.h"
#include "status_report.h"
#include "usb_wake.h"
#include "nvm_via.h"
#ifdef SVAL_EITHER_HAND
#    include "side.h"
#endif
#ifdef SVAL_AZOTEQ_MULTITOUCH
#    include "azoteq/multitouch.h"
#endif
#ifdef SVAL_NATIVE_PTP
#    include "azoteq/ptp.h"
#endif
#ifdef SVAL_PERF_STATS
#    include "perf.h"
#endif
#ifdef SVAL_UPDATER
#    include "updater/updater.h"
#    include "updater/update_split.h"
#    include "session_watchdog.h"
#    include "split_pause.h"
#    include "split_common/transport.h"
_Static_assert(sizeof(((presence_rsp_t *)0)->update) == UPDATE_PRESENCE_BYTES, "presence reply: update_presence_t");
_Static_assert(sizeof(presence_rsp_t) <= RPC_S2M_BUFFER_SIZE, "presence reply fits the split RPC buffer");
_Static_assert(sizeof(presence_rpc_t) <= RPC_M2S_BUFFER_SIZE, "presence ping fits the split RPC buffer");
_Static_assert(offsetof(presence_rpc_t, debounce_mode) == 18, "presence ping: the debounce mode follows the updater light");
_Static_assert(offsetof(presence_rpc_t, pad_gestures) == 19, "presence ping: the tap setting follows the debounce mode");
_Static_assert(offsetof(presence_rpc_t, pad_tuning) == 20, "presence ping: the touchpad tuning follows the tap setting");
_Static_assert(offsetof(presence_rpc_t, pad_palm) == 22, "presence ping: the palm rejection follows the touchpad tuning");
_Static_assert(offsetof(presence_rpc_t, pad_mode) == 23, "presence ping: the touchpad mode follows the palm rejection");
_Static_assert(offsetof(presence_rpc_t, link_quiet) == 24, "presence ping: the link light's quiet byte follows the touchpad mode");
#endif
// The debounce mode took the last spare bit of the first byte: the settings
// keep their size, so a board that updates keeps them and reads it as 0 (on).
_Static_assert(offsetof(saved_values_t, left_dpi_index) == 1, "saved_values: the flag bits stay one byte");

// The optical keys' debounce mode (debounce_sval.c). The half with USB owns
// the saved setting; the other half uses the mode its presence ping carries.
bool sval_optical_debounce_on(void) {
    return !global_saved_values.optical_debounce_off;
}

// USB remote wakeup status bit (from USB spec, not exported by QMK headers)
#ifndef USB_GETSTATUS_REMOTE_WAKEUP_ENABLED
#    define USB_GETSTATUS_REMOTE_WAKEUP_ENABLED (2U)
#endif

saved_values_t global_saved_values;

// The touchpad tap setting (pad_gestures.h). Not in saved_values_t, which has
// no spare byte: growing it would change the settings' size and layout stamp,
// and every board would lose its settings. It is stored in its own two bytes
// right after the settings' magic (read_eeprom_kb), and 0 is the defaults, so
// a board that never changed it runs as before.
static uint8_t pad_gestures = 0;

uint8_t sval_pad_gestures(void) {
    return pad_gestures;
}

static void pad_gestures_set(uint8_t s) {
    s &= SVAL_PAD_KNOWN;
    if (s == pad_gestures) return;
    pad_gestures = s;
    sval_pad_gestures_changed();
}

// The touchpad tuning (pad_gestures.h): the dead zone, tap time and scroll
// distance. Stored in its own four bytes after the tap setting's record, the
// same way, and 0 is the defaults (a 1.2 mm dead zone).
static uint16_t pad_tuning = 0;

uint16_t sval_pad_tuning(void) {
    return pad_tuning;
}

static void pad_tuning_set(uint16_t t) {
    t &= SVAL_PAD_TUNE_KNOWN;
    if (t == pad_tuning) return;
    pad_tuning = t;
    sval_pad_gestures_changed();
}

// The touchpad palm rejection (pad_gestures.h): an area threshold, 0 off.
// Stored in its own two bytes after the tuning's record, the same way. The
// firmware applies it (azoteq/multitouch.c, ptp.c); nothing goes to the chip.
static uint8_t pad_palm = 0;

uint8_t sval_pad_palm(void) {
    return pad_palm;
}

static void pad_palm_set(uint16_t p) {
    pad_palm = sval_pad_palm_clamp(p); // a write above 56 stores 56 (docs/protocol.md)
}

// The touchpad mode (pad_gestures.h): Automatic (0, the default) or built-in
// gestures (1). Its own two bytes after the palm rejection's record.
static uint8_t pad_mode = SVAL_PAD_MODE_AUTO;

bool sval_pad_builtin_gestures(void) {
    return pad_mode == SVAL_PAD_MODE_BUILTIN;
}

static void pad_mode_set(uint8_t m) {
    pad_mode = m == SVAL_PAD_MODE_BUILTIN ? SVAL_PAD_MODE_BUILTIN : SVAL_PAD_MODE_AUTO;
}

// If we need more, add them at the end: saved indexes stay valid. Each module's list stops at its own
// maximum (pointer_speed.h): the pad 1200, PMW3360 12000, PMW3389 16000, TrackPoint 3200 (a software speed).
const uint16_t dpi_choices[] = {200, 400, 600, 800, 1200, 1600, 2400, 3200, 4800, 6400, 12000, 16000};
#define DPI_CHOICES_LENGTH (sizeof(dpi_choices) / sizeof(dpi_choices[0]))

// Scroll speed (scroll_speed.h): a percent per hand (0 left, 1 right), 20 to
// 1000, in its own record after the touchpad mode's. The half with USB does
// all the scroll conversion, so nothing syncs.
static uint16_t scroll_speed[2] = {SVAL_SCROLL_SPEED_DEFAULT, SVAL_SCROLL_SPEED_DEFAULT};
// The first boot of firmware with a Scroll speed finds no record. Each hand's
// speed then starts from its DPI (the 800 DPI feel is 1.0x), once its module
// is known: a touchpad caps at 1210 DPI and a TrackPoint stays at 1.0x. Bit 0
// left, bit 1 right: speeds still to settle, and saved DPI indexes still to
// check against the pad's maximum.
static uint8_t  scroll_speed_pending = 0;
static uint8_t  scroll_dpi_pending   = 3;
static uint8_t  tp_speed_pending     = 0; // first boot of this firmware: a TrackPoint hand's index starts at 800 (1:1)
static uint16_t scroll_legacy_pct    = 0; // the test build's touchpad speed (VIA value 60), 0 none

uint16_t sval_scroll_speed(uint8_t hand) {
    return scroll_speed[hand & 1];
}

static void scroll_speed_set(uint8_t hand, uint16_t pct) {
    hand &= 1;
    scroll_speed[hand] = sval_scroll_speed_clamp(pct);
    scroll_speed_pending &= ~(1u << hand); // a hand set by a host is no longer migrated
}

static uint16_t scroll_speed_from_saved_dpi(uint8_t hand, uint8_t kind) {
    uint8_t idx = hand ? global_saved_values.right_dpi_index : global_saved_values.left_dpi_index;
    if (idx >= DPI_CHOICES_LENGTH) idx = DPI_CHOICES_LENGTH - 1;
    return sval_scroll_speed_from_dpi(dpi_choices[idx], kind);
}

// Builds without an Azoteq driver: nothing to write, and no capability.
__attribute__((weak)) void     sval_pad_gestures_changed(void) {}
__attribute__((weak)) uint16_t sval_pad_scroll_in_force_mm100(void) {
    return 0;
}
__attribute__((weak)) uint16_t sval_pad_scroll_build_mm100(void) {
    return 0;
}
__attribute__((weak)) bool sval_pad_touch_supported(void) {
    return false;
}
__attribute__((weak)) bool sval_pad_palm_supported(void) {
    return false;
}
__attribute__((weak)) bool sval_pad_gestures_supported(void) {
    return false;
}
// The turbo index the half with USB sent in the last presence ping (half
// without USB only). Used only for a wait of 0, which only an older half with
// USB sends (sval_timing_effective).
uint8_t sval_ping_turbo = 0;

uint8_t sval_active_layer = 0;

static int8_t hw_rev_cache = -1;
uint8_t       sval_hw_rev(void) {
    if (hw_rev_cache < 0) {
#if defined(SVAL_HW_REV_FORCE)
        hw_rev_cache = SVAL_HW_REV_FORCE;
#else
        if (sval_main_board() == SVAL_MAIN_BOARD_MINI_V1_0) {
            // SvalMCUMini V1.0, found from GP3 (mainboard.c): its own scan timing.
            hw_rev_cache = SVAL_HW_REV_FLIPFET;
        } else {
            // Otherwise the GP22 strap (revision B boards), as before.
            gpio_set_pin_input_high(SVAL_HW_REV_PIN);
            wait_us(200);
            hw_rev_cache = gpio_read_pin(SVAL_HW_REV_PIN) ? SVAL_HW_REV_A : SVAL_HW_REV_FLIPFET;
        }
#endif
    }
    return (uint8_t)hw_rev_cache;
}

bool sval_hw_rev_is_flipfet(void) {
    return sval_hw_rev() == SVAL_HW_REV_FLIPFET;
}

// Thumb handedness strap. A left thumb (TCL Gen 2) with R7 fitted has 10k
// from LED_DIN to GND; a right thumb (TCR) with its R7 fitted has 10k from
// LED_DIN to the thumb row. LED_DIN is the WS2812 data pin. Read once at
// boot, before the LED driver, the matrix and split init touch the pins. A
// diagnostic only: the side comes from side.c, never from this read.
//
// The thumb row is switched on for the read, so a right thumb's pull-up has a
// row to pull to. GPIO8 drives a P-channel FET's gate directly on every main
// board (V3.2, CV3.3, Mini1.0): low is on. On V3.2 the FET is reversed and its
// body diode keeps the row near 2.6 V even when off; on CV3.3 and Mini1.0 the
// row floats when off. The row-off pull-down read is kept for diagnosis only.
static uint8_t thumb_hand_class = SVAL_THUMB_HAND_NOT_PROBED;
static uint8_t thumb_hand_raw   = 0;

static void sval_thumb_hand_probe(void) {
#if defined(POINTING_DEVICE_IS_PIMORONI)
    // GP19 is I2C1 SCL on the Pimoroni build: no probe.
    thumb_hand_class = SVAL_THUMB_HAND_SKIPPED;
#else
    const pin_t row = SVAL_THUMB_ROW_PIN;
    gpio_set_pin_output(row);
    gpio_write_pin_high(row); // thumb row off
    gpio_set_pin_input_low(SVAL_THUMB_HAND_PIN);
    wait_us(200);
    const uint8_t down_off = gpio_read_pin(SVAL_THUMB_HAND_PIN) ? 1 : 0;

    gpio_write_pin_low(row); // thumb row on
    wait_us(200);
    const uint8_t down = gpio_read_pin(SVAL_THUMB_HAND_PIN) ? 1 : 0;

    gpio_set_pin_input_high(SVAL_THUMB_HAND_PIN);
    wait_us(200);
    uint8_t ones = 0;
    for (uint8_t i = 0; i < 8; i++) {
        if (i) wait_us(10);
        ones += gpio_read_pin(SVAL_THUMB_HAND_PIN) ? 1 : 0;
    }
    const uint8_t up = ones >= 5 ? 1 : 0; // majority of 8 (4/8 counts as low)

    gpio_set_pin_input(SVAL_THUMB_HAND_PIN); // plain input, no pull
    gpio_write_pin_high(row);                // thumb row off; matrix_init() takes the pin over

    if (!up && !down) {
        thumb_hand_class = SVAL_THUMB_HAND_LEFT;
    } else if (up && down) {
        thumb_hand_class = SVAL_THUMB_HAND_RIGHT;
    } else if (up && !down) {
        thumb_hand_class = SVAL_THUMB_HAND_DEFAULT; // no strap: never means right
    } else {
        thumb_hand_class = SVAL_THUMB_HAND_ANOMALY;
    }
    thumb_hand_raw = (uint8_t)(down | (up << 1) | (down_off << 2) | (ones << 4));
#endif
}

uint8_t sval_thumb_hand(void) {
    return thumb_hand_class;
}

uint8_t sval_thumb_hand_raw(void) {
    return thumb_hand_raw;
}

// Every keyboard setting lives in the settings area (settings_area.h), one
// record per group (settings_ids.h). The 100-byte VIA custom config is no
// longer read or written; VIA_EEPROM_CUSTOM_CONFIG_SIZE stays 100 only so the
// keymap and macros keep their addresses.

// Auto Mouse layers (automouse_layers.h): Everywhere, no layers, until a record says otherwise.
uint8_t  sval_automouse_layers_mode = SVAL_AUTOMOUSE_LAYERS_EVERYWHERE;
uint16_t sval_automouse_layer_mask  = 0;

#if VIA_ENABLE
#    include "eeprom.h"
#    include "settings_area.h"
_Static_assert(SVAL_SETTINGS_USED_BYTES <= SVAL_SETTINGS_AREA_SIZE, "every setting fits the settings area (settings_ids.h)");
_Static_assert(SVAL_SETTINGS_AREA_SIZE <= 0xFFFF, "the settings area's offsets are 16-bit");
_Static_assert(DYNAMIC_KEYMAP_LAYER_COUNT * 3 <= SVAL_SET_LAYER_COLORS_CAP, "a color for every layer");
_Static_assert(SVAL_PAD_RECORD_BYTES <= SVAL_SET_PAD_GESTURES_CAP && SVAL_PAD_TUNE_RECORD_BYTES <= SVAL_SET_PAD_TUNING_CAP && SVAL_PAD_PALM_RECORD_BYTES <= SVAL_SET_PAD_PALM_CAP && SVAL_PAD_MODE_RECORD_BYTES <= SVAL_SET_PAD_MODE_CAP && SVAL_SCROLL_SPEED_RECORD_BYTES <= SVAL_SET_SCROLL_SPEED_CAP && SVAL_AUTOMOUSE_LAYERS_RECORD_BYTES <= SVAL_SET_AUTOMOUSE_LAYERS_CAP, "the touchpad, scroll and Auto Mouse layers records fit");

static void area_read(uint16_t off, void *buf, uint16_t len) {
    eeprom_read_block(buf, (const void *)(uintptr_t)(SVAL_SETTINGS_AREA_ADDR + off), len);
}
static void area_write(uint16_t off, const void *buf, uint16_t len) {
    eeprom_update_block(buf, (void *)(uintptr_t)(SVAL_SETTINGS_AREA_ADDR + off), len);
}
static const settings_area_store_t area_store = {area_read, area_write, SVAL_SETTINGS_AREA_SIZE};

static bool svalboard_eeprom_is_valid(void) {
    settings_area_use(&area_store);
    return settings_area_valid();
}

void svalboard_eeprom_set_valid(void) {
    settings_area_use(&area_store);
    if (!settings_area_valid()) settings_area_format();
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

// The saved_values groups as records. Fields are only ever appended, so a
// record from older firmware fills the front and the rest keep their defaults.
static void pointer_pack(uint8_t r[SVAL_SET_POINTER_CAP]) {
    memcpy(r, &global_saved_values, 1); // the eight flag bits (offsetof(left_dpi_index) == 1)
    r[1] = global_saved_values.left_dpi_index;
    r[2] = global_saved_values.right_dpi_index;
    r[3] = global_saved_values.mh_timer_index;
    r[4] = global_saved_values.automouse_10ms;
    put16(r + 5, global_saved_values.automouse_threshold);
    r[7] = global_saved_values.automouse_decay;
}
static void pointer_unpack(const uint8_t r[SVAL_SET_POINTER_CAP]) {
    memcpy(&global_saved_values, r, 1);
    global_saved_values.left_dpi_index      = r[1];
    global_saved_values.right_dpi_index     = r[2];
    global_saved_values.mh_timer_index      = r[3];
    global_saved_values.automouse_10ms      = r[4];
    global_saved_values.automouse_threshold = get16(r + 5);
    global_saved_values.automouse_decay     = sval_automouse_decay_setting(r[7]);
}
static void scan_pack(uint8_t r[SVAL_SET_SCAN_CAP]) {
    put16(r + 0, global_saved_values.scan_prewait_us);
    put16(r + 2, global_saved_values.scan_postwait_us);
    put16(r + 4, global_saved_values.scan_period_us);
    put16(r + 6, global_saved_values.scan_idle_period_ms);
    put16(r + 8, global_saved_values.scan_idle_after_ms);
    put16(r + 10, global_saved_values.scan_deep_after_s);
    put16(r + 12, global_saved_values.scan_deep_period_ms);
    r[14] = global_saved_values.idle_flags;
    r[15] = global_saved_values.scan_deep_clock_idx;
}
static void scan_unpack(const uint8_t r[SVAL_SET_SCAN_CAP]) {
    global_saved_values.scan_prewait_us     = get16(r + 0);
    global_saved_values.scan_postwait_us    = get16(r + 2);
    global_saved_values.scan_period_us      = get16(r + 4);
    global_saved_values.scan_idle_period_ms = get16(r + 6);
    global_saved_values.scan_idle_after_ms  = get16(r + 8);
    global_saved_values.scan_deep_after_s   = get16(r + 10);
    global_saved_values.scan_deep_period_ms = get16(r + 12);
    global_saved_values.idle_flags          = r[14];
    global_saved_values.scan_deep_clock_idx = r[15];
}

static void saved_values_save(void) {
    uint8_t r[SVAL_SET_LAYER_COLORS_CAP];
    pointer_pack(r);
    settings_area_put(SVAL_SET_POINTER, r, SVAL_SET_POINTER_CAP);
    memcpy(r, global_saved_values.layer_colors, DYNAMIC_KEYMAP_LAYER_COUNT * 3);
    settings_area_put(SVAL_SET_LAYER_COLORS, r, DYNAMIC_KEYMAP_LAYER_COUNT * 3);
    scan_pack(r);
    settings_area_put(SVAL_SET_SCAN, r, SVAL_SET_SCAN_CAP);
}

// Over the defaults already in global_saved_values: each record that is
// stored replaces what it holds.
static void saved_values_load(void) {
    uint8_t r[SVAL_SET_LAYER_COLORS_CAP];
    pointer_pack(r);
    settings_area_get(SVAL_SET_POINTER, r, SVAL_SET_POINTER_CAP, NULL);
    pointer_unpack(r);
    memcpy(r, global_saved_values.layer_colors, DYNAMIC_KEYMAP_LAYER_COUNT * 3);
    settings_area_get(SVAL_SET_LAYER_COLORS, r, DYNAMIC_KEYMAP_LAYER_COUNT * 3, NULL);
    memcpy(global_saved_values.layer_colors, r, DYNAMIC_KEYMAP_LAYER_COUNT * 3);
    scan_pack(r);
    settings_area_get(SVAL_SET_SCAN, r, SVAL_SET_SCAN_CAP, NULL);
    scan_unpack(r);
}

static void pad_gestures_save(void) {
    uint8_t rec[SVAL_PAD_RECORD_BYTES];
    sval_pad_record_write(pad_gestures, rec);
    settings_area_put(SVAL_SET_PAD_GESTURES, rec, SVAL_PAD_RECORD_BYTES);
    uint8_t tune[SVAL_PAD_TUNE_RECORD_BYTES];
    sval_pad_tune_record_write(pad_tuning, tune);
    settings_area_put(SVAL_SET_PAD_TUNING, tune, SVAL_PAD_TUNE_RECORD_BYTES);
    uint8_t palm[SVAL_PAD_PALM_RECORD_BYTES];
    sval_pad_palm_record_write(pad_palm, palm);
    settings_area_put(SVAL_SET_PAD_PALM, palm, SVAL_PAD_PALM_RECORD_BYTES);
    uint8_t mode[SVAL_PAD_MODE_RECORD_BYTES];
    sval_pad_mode_record_write(pad_mode, mode);
    settings_area_put(SVAL_SET_PAD_MODE, mode, SVAL_PAD_MODE_RECORD_BYTES);
    uint8_t aml[SVAL_AUTOMOUSE_LAYERS_RECORD_BYTES];
    sval_automouse_layers_record_write(sval_automouse_layers_mode, sval_automouse_layer_mask, aml);
    settings_area_put(SVAL_SET_AUTOMOUSE_LAYERS, aml, SVAL_AUTOMOUSE_LAYERS_RECORD_BYTES);
    // Until each hand has settled, the speeds in memory are a guess from the
    // DPI: store them only after that.
    if (scroll_speed_pending == 0) {
        uint8_t speed[SVAL_SCROLL_SPEED_RECORD_BYTES];
        sval_scroll_speed_record_write(scroll_speed[0], scroll_speed[1], speed);
        settings_area_put(SVAL_SET_SCROLL_SPEED, speed, SVAL_SCROLL_SPEED_RECORD_BYTES);
    }
}

// A record that is not stored reads as zeros, which each record reader takes
// as its default (the same as the blank bytes it was read from before).
static void pad_gestures_load(void) {
    uint8_t rec[SVAL_PAD_RECORD_BYTES] = {0};
    settings_area_get(SVAL_SET_PAD_GESTURES, rec, sizeof(rec), NULL);
    pad_gestures_set(sval_pad_record_read(rec));
    uint8_t tune[SVAL_PAD_TUNE_RECORD_BYTES] = {0};
    settings_area_get(SVAL_SET_PAD_TUNING, tune, sizeof(tune), NULL);
    pad_tuning_set(sval_pad_tune_record_read(tune));
    uint8_t palm[SVAL_PAD_PALM_RECORD_BYTES] = {0};
    settings_area_get(SVAL_SET_PAD_PALM, palm, sizeof(palm), NULL);
    pad_palm_set(sval_pad_palm_record_read(palm));
    uint8_t mode[SVAL_PAD_MODE_RECORD_BYTES] = {0};
    settings_area_get(SVAL_SET_PAD_MODE, mode, sizeof(mode), NULL);
    pad_mode_set(sval_pad_mode_record_read(mode));
    // No record (a board reset by this firmware before it saved one) fails
    // the check and reads as Everywhere, so the board behaves as it did.
    uint8_t aml[SVAL_AUTOMOUSE_LAYERS_RECORD_BYTES] = {0};
    settings_area_get(SVAL_SET_AUTOMOUSE_LAYERS, aml, sizeof(aml), NULL);
    sval_automouse_layers_record_read(aml, &sval_automouse_layers_mode, &sval_automouse_layer_mask);
    uint8_t speed[SVAL_SCROLL_SPEED_RECORD_BYTES] = {0};
    settings_area_get(SVAL_SET_SCROLL_SPEED, speed, sizeof(speed), NULL);
    uint16_t sl, sr;
    if (sval_scroll_speed_record_read(speed, &sl, &sr)) {
        scroll_speed[0]      = sl;
        scroll_speed[1]      = sr;
        scroll_speed_pending = 0;
    } else {
        // No stored speed: from the DPI now (as a trackball), and settled per
        // hand once its module is known (sval_scroll_speed_task).
        scroll_legacy_pct    = 0;
        scroll_speed[0]      = scroll_speed_from_saved_dpi(0, SVAL_SCROLL_KIND_BALL);
        scroll_speed[1]      = scroll_speed_from_saved_dpi(1, SVAL_SCROLL_KIND_BALL);
        scroll_speed_pending = 3;
        tp_speed_pending     = 3;
    }
}

void write_eeprom_kb(void) {
    settings_area_use(&area_store);
    saved_values_save();
    pad_gestures_save();
}
#else
static void pad_gestures_load(void) {}
static void saved_values_load(void) {}
static bool svalboard_eeprom_is_valid(void) {
    return true;
}
void svalboard_eeprom_set_valid(void) {}
void write_eeprom_kb(void) {}
#endif

#define HSV(c) (struct layer_hsv){(c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF}

// Factory defaults for every saved keyboard setting, in RAM only.
void svalboard_saved_values_defaults(void) {
    memset(&global_saved_values, 0, sizeof(global_saved_values));

    global_saved_values.right_dpi_index     = 3;
    global_saved_values.left_dpi_index      = 3;
    global_saved_values.mh_timer_index      = 3;
    global_saved_values.left_scroll         = true;
    global_saved_values.auto_mouse          = true;
    global_saved_values.axis_scroll_lock    = true;
    global_saved_values.automouse_10ms      = 50; // 500 ms, mh_timer_choices[3]
    global_saved_values.natural_scroll      = false;
    global_saved_values.left_automouse      = true;
    global_saved_values.right_automouse     = true;
    global_saved_values.automouse_threshold = 15;
    global_saved_values.automouse_decay     = SVAL_AUTOMOUSE_DECAY_DEFAULT; // 70ms
    // Revision B settles more slowly; start it on conservative timing.
    // Revision A starts on the first preset, 90 / 90 us, as it always has.
    global_saved_values.scan_prewait_us     = sval_hw_rev_is_flipfet() ? SVAL_FLIPFET_DEFAULT_PREWAIT_US : sval_turbo_us[0];
    global_saved_values.scan_postwait_us    = sval_hw_rev_is_flipfet() ? SVAL_FLIPFET_DEFAULT_POSTWAIT_US : sval_turbo_us[0];
    global_saved_values.scan_period_us      = sval_hw_rev_is_flipfet() ? SVAL_FLIPFET_DEFAULT_SCAN_PERIOD_US : 0;
    global_saved_values.scan_idle_period_ms = sval_hw_rev_is_flipfet() ? SVAL_FLIPFET_DEFAULT_IDLE_PERIOD_MS : 0;
    global_saved_values.scan_idle_after_ms  = sval_hw_rev_is_flipfet() ? SVAL_FLIPFET_DEFAULT_IDLE_AFTER_MS : 0;
    global_saved_values.scan_deep_after_s   = sval_hw_rev_is_flipfet() ? SVAL_FLIPFET_DEFAULT_DEEP_AFTER_S : 0;
    global_saved_values.scan_deep_period_ms = sval_hw_rev_is_flipfet() ? SVAL_FLIPFET_DEFAULT_DEEP_PERIOD_MS : 0;
    global_saved_values.idle_flags          = SVAL_IDLE_FLAGS_DEFAULT;
    global_saved_values.scan_deep_clock_idx = 0;

    // Layer colors
    global_saved_values.layer_colors[0]  = HSV(0x55FFFF); // Green
    global_saved_values.layer_colors[1]  = HSV(0x15FFFF); // Orange
    global_saved_values.layer_colors[2]  = HSV(0x95FFFF); // Azure
    global_saved_values.layer_colors[3]  = HSV(0x0BB0FF); // Coral
    global_saved_values.layer_colors[4]  = HSV(0x2BFFFF); // Yellow
    global_saved_values.layer_colors[5]  = HSV(0x80FF80); // Teal
    global_saved_values.layer_colors[6]  = HSV(0x00FFFF); // Red
    global_saved_values.layer_colors[7]  = HSV(0x00FFFF); // Red
    global_saved_values.layer_colors[8]  = HSV(0xEAFFFF); // Pink
    global_saved_values.layer_colors[9]  = HSV(0xBFFF80); // Purple
    global_saved_values.layer_colors[10] = HSV(0x0BB0FF); // Coral
    global_saved_values.layer_colors[11] = HSV(0x6AFFFF); // Spring Green
    global_saved_values.layer_colors[12] = HSV(0x80FF80); // Teal
    global_saved_values.layer_colors[13] = HSV(0x80FFFF); // Turquoise
    global_saved_values.layer_colors[14] = HSV(0x2BFFFF); // Yellow
    global_saved_values.layer_colors[15] = HSV(0xD5FFFF); // Magenta
}

// The stored keycodes were written under a different keycode numbering than
// this firmware's: reset what the Sval module stores outside the VIA keymap too.
void via_keycodes_reset_kb(void) {
    sval_eeprom_invalidate();
}

// GET_INFO byte 18 (sval.c): bit 2, settings were reset because a different
// firmware build was installed; bit 1 also covers a build record that could
// not be saved, since the next boot then resets again.
uint8_t sval_storage_flags_kb(void) {
    return (build_reset_notice_pending() ? 4 : 0) | (build_reset_record_failed() ? 2 : 0);
}

void sval_storage_reset_clear_kb(void) {
    build_reset_notice_clear();
}

// Runs after the EEPROM driver is up and before anything validates or resets
// stored settings.
void keyboard_pre_init_kb(void) {
#ifdef SVAL_UPDATER
    session_watchdog_off(); // no hardware watchdog outside an update session
#endif
    identity_init();
    sval_thumb_hand_probe(); // before ws2812/rgblight and split init use GP19
#ifdef SVAL_EITHER_HAND
    sval_side_init(); // the side, before split_pre_init() asks and before the build reset formats the settings
#endif
    build_reset_pre_init(); // a different firmware build: reset stored settings
    keyboard_pre_init_user();
}

void read_eeprom_kb(void) {
    // Check if EEPROM data is valid (matches current firmware version)
    if (!svalboard_eeprom_is_valid()) {
        // Fresh EEPROM - apply defaults
        svalboard_saved_values_defaults();
        pad_gestures_set(0);
        pad_tuning_set(0);
        pad_palm_set(0);
        pad_mode_set(SVAL_PAD_MODE_AUTO);
        sval_automouse_layers_mode = SVAL_AUTOMOUSE_LAYERS_EVERYWHERE;
        sval_automouse_layer_mask  = 0;
        scroll_speed[0] = scroll_speed[1] = SVAL_SCROLL_SPEED_DEFAULT; // a new board starts at 1.0x on the default 800 DPI
        scroll_speed_pending              = 0;
        write_eeprom_kb();
        svalboard_eeprom_set_valid();
    } else {
        svalboard_saved_values_defaults();
        saved_values_load();
        // Once, on settings saved by firmware with the turbo setting: a wait of
        // 0 meant "the turbo table". Fill it in from the saved turbo index, so
        // the board keeps the timing it ran, and free that byte.
        uint16_t pre = global_saved_values.scan_prewait_us, post = global_saved_values.scan_postwait_us; // packed: work on copies
        if (sval_timing_migrate(&pre, &post, &global_saved_values.automouse_10ms)) {
            global_saved_values.scan_prewait_us  = pre;
            global_saved_values.scan_postwait_us = post;
            write_eeprom_kb();
        }
        pad_gestures_load();
    }
    sval_app_rules_load(); // after a fresh area is formatted: no rules
    sval_active_layer = 0;
}

extern bool is_mac;

// Boost state lives in keymaps/keymap_support.c; surfaced here for the status report.
#include "axis_scale.h"
extern uint8_t      boost_hold_2, boost_hold_3, boost_hold_5;
extern bool         boost_toggle_2, boost_toggle_3, boost_toggle_5;
extern axis_scale_t boost_x;

// The status report (status_report.h): what SV_OUTPUT_STATUS types and
// STATUS_REPORT (Sval 0x3F) returns, gathered in one place.
static const char status_build[] = QMK_KEYBOARD ":" QMK_KEYMAP " @ " QMK_VERSION;

static void sval_status_collect(sval_status_t *st) {
    memset(st, 0, sizeof *st);
    const saved_values_t *v = &global_saved_values;
    st->flags_a = (v->left_scroll ? SVAL_STATUS_A_LEFT_SCROLL : 0) | (v->right_scroll ? SVAL_STATUS_A_RIGHT_SCROLL : 0) | (v->axis_scroll_lock ? SVAL_STATUS_A_AXIS_LOCK : 0) | (v->natural_scroll ? SVAL_STATUS_A_NATURAL_SCROLL : 0) | (v->auto_mouse ? SVAL_STATUS_A_AUTO_MOUSE : 0) | (v->left_automouse ? SVAL_STATUS_A_LEFT_AUTO_MOUSE : 0) | (v->right_automouse ? SVAL_STATUS_A_RIGHT_AUTO_MOUSE : 0) | (is_mac ? SVAL_STATUS_A_MAC : 0);
    st->flags_b = (sval_hw_rev_is_flipfet() ? SVAL_STATUS_B_HW_REV_B : 0) | (sval_optical_debounce_on() ? SVAL_STATUS_B_OPTICAL_DEBOUNCE : 0) | (sval_storage_was_reset() ? SVAL_STATUS_B_STORAGE_RESET : 0) | (sval_storage_write_failed() ? SVAL_STATUS_B_WRITE_FAILED : 0);
#ifdef OS_DETECTION_ENABLE
    st->host_os = (uint8_t)detected_host_os();
#endif
    st->left_cpi      = dpi_choices[v->left_dpi_index];
    st->right_cpi     = dpi_choices[v->right_dpi_index];
    st->am_timeout_ms = sval_automouse_timeout(v->mh_timer_index, v->automouse_10ms);
    st->boost_hold[0] = boost_hold_2;
    st->boost_hold[1] = boost_hold_3;
    st->boost_hold[2] = boost_hold_5;
    st->boost_toggle  = (boost_toggle_2 ? 1 : 0) | (boost_toggle_3 ? 2 : 0) | (boost_toggle_5 ? 4 : 0);
    st->boost_mult    = boost_x.mult;
    sval_scan_timing(&st->prewait_us, &st->postwait_us);
    st->period_us      = v->scan_period_us;
    st->idle_period_ms = v->scan_idle_period_ms;
    st->idle_after_ms  = v->scan_idle_after_ms;
    st->deep_period_ms = v->scan_deep_period_ms;
    st->deep_after_s   = v->scan_deep_after_s;
    sval_scan_stats(&st->frame_us, &st->led_us, &st->stage);
    st->idle_flags = v->idle_flags;
    st->deep_mhz   = sval_deep_clock_mhz();
    st->clock_mhz  = sval_clock_mhz();
}

// SV_OUTPUT_STATUS: types the report, one line at a time (status_report.h).
void output_keyboard_info(void) {
    sval_status_t st;
    sval_status_collect(&st);
    char line[192];
    for (uint8_t i = 0; sval_status_text_line(&st, status_build, i, line, sizeof line); i++) {
        if (line[0]) send_string(line);
    }
}

// STATUS_REPORT (Sval 0x3F): data is [page] [arg] in; the page out
// (status_report.h, docs/protocol.md "Device Status"). Unknown page: format 0.
void sval_status_report_kb(uint8_t *data, uint8_t length) {
    const uint8_t page = data[0], arg = length > 1 ? data[1] : 0;
    if (page == SVAL_STATUS_PAGE_STATE) {
        sval_status_t st;
        sval_status_collect(&st);
        if (sval_status_pack(&st, data, length)) return;
    } else if (page == SVAL_STATUS_PAGE_BUILD) {
        if (sval_status_pack_build(status_build, arg, data, length)) return;
    }
    memset(data, 0, length);
    data[0] = page;
}

// SV_TURBO_SCAN: both scan waits to the next faster preset (sval_turbo_us,
// 90 down to 15 us), and back to 90 after the fastest; saved.
void change_turbo_scan(void) {
    uint16_t pre = global_saved_values.scan_prewait_us, post = global_saved_values.scan_postwait_us; // packed: work on copies
    sval_timing_step(&pre, &post);
    global_saved_values.scan_prewait_us  = pre;
    global_saved_values.scan_postwait_us = post;
    write_eeprom_kb();
}

void increase_left_dpi(void) {
    if (global_saved_values.left_dpi_index < sval_hand_dpi_limit(0)) {
        global_saved_values.left_dpi_index++;
        set_left_dpi(global_saved_values.left_dpi_index);
        write_eeprom_kb();
    }
}

void decrease_left_dpi(void) {
    if (global_saved_values.left_dpi_index > 0) {
        global_saved_values.left_dpi_index--;
        set_left_dpi(global_saved_values.left_dpi_index);
        write_eeprom_kb();
    }
}

void increase_right_dpi(void) {
    if (global_saved_values.right_dpi_index < sval_hand_dpi_limit(1)) {
        global_saved_values.right_dpi_index++;
        set_right_dpi(global_saved_values.right_dpi_index);
        write_eeprom_kb();
    }
}

void decrease_right_dpi(void) {
    if (global_saved_values.right_dpi_index > 0) {
        global_saved_values.right_dpi_index--;
        set_right_dpi(global_saved_values.right_dpi_index);
        write_eeprom_kb();
    }
}

int16_t get_left_dpi() {
    return dpi_choices[global_saved_values.left_dpi_index];
}

int16_t get_right_dpi() {
    return dpi_choices[global_saved_values.right_dpi_index];
}

void set_left_dpi(uint8_t index) {
    dprintf("LDPI: %d %d\n", index, dpi_choices[index]);
    pointing_device_set_cpi_on_side(true, dpi_choices[index]);
}

void set_right_dpi(uint8_t index) {
    dprintf("RDPI: %d %d\n", index, dpi_choices[index]);
    pointing_device_set_cpi_on_side(false, dpi_choices[index]);
}

void set_dpi_from_eeprom(void) {
    set_left_dpi(global_saved_values.left_dpi_index);
    set_right_dpi(global_saved_values.right_dpi_index);
}

// ---- Host activity. Deep idle paces the whole main loop off the nap length, so a config
// app talking over raw HID would get one request/response round trip per nap (20 ms on the
// master). A bootstrap is hundreds of round trips, which is long enough that the host gives
// up before the board has said anything wrong. Every host packet stamps the clock here; while
// the stamp is fresh the pacing gate keeps full speed and 1 ms naps. The scan period itself
// is left alone, so the sensor LEDs stay in deep idle and the power saving is kept.
static uint32_t host_last_ms  = 0;
static bool     host_seen_any = false;

void sval_host_packet_kb(void) {
    host_last_ms  = timer_read32();
    host_seen_any = true;
}

uint32_t sval_host_idle_ms(void) {
    return host_seen_any ? timer_elapsed32(host_last_ms) : UINT32_MAX;
}

// ---- Typing pause (Sval 0x3C, typing_pause.c). Its lease follows one client's
// packets, never the host-activity stamp above: another app polling the board
// must not keep it mute.
void sval_client_packet_kb(uint32_t client_id) {
    sval_typing_pause_client_packet(client_id);
}

// GET_INFO byte 20 (the third feature byte): main board (0x38, mainboard.c),
// typing pause (0x3C), flicker latch (0x3D) and, on Azoteq builds, the
// touchpad tap setting (VIA values 51-54) and tuning (55-57), and on native
// touchpad builds the touch page of 0x2D.
uint8_t sval_get_feature_flags3_kb(void) {
    return sval_flag3_main_board | sval_flag3_typing_pause | sval_flag3_flicker_latch | (sval_pad_gestures_supported() ? sval_flag3_pad_gestures | sval_flag3_pad_tuning : 0) | (sval_pad_touch_supported() ? sval_flag3_pad_touch | sval_flag3_pad_fingers : 0);
}

// GET_INFO byte 21 (the fourth feature byte): on native touchpad builds, the
// touchpad palm rejection (VIA value 58).
uint8_t sval_get_feature_flags4_kb(void) {
    uint8_t flags = sval_pad_palm_supported() ? sval_flag4_pad_palm | sval_flag4_pad_mode : 0;
    flags |= sval_flag4_pointing_sensor; // 0x39 (squal.c)
    flags |= sval_flag4_scroll_speed;                                              // VIA values 61 and 62 (scroll_speed.h)
    flags |= sval_flag4_trackpoint_speed;                                          // a TrackPoint's DPI list scales it (pointer_speed.h)
    if (sval_pad_gestures_supported()) flags |= sval_flag4_pad_scroll_speed_alias; // VIA value 60, as the test build
#ifdef CONSOLE_ENABLE
    flags |= sval_flag4_automouse_layers; // VIA values 63 and 64 (automouse_layers.h)
    flags |= sval_flag4_debug_console; // 0x3E (debug_console.c)
#endif
    return flags;
}

// GET_INFO byte 22 (the fifth feature byte): app rules (0x40, 0x41;
// app_rules_kb.c), the status report (0x3F) and Sval Leader (sval_leader.c).
uint8_t sval_get_feature_flags5_kb(void) {
    return sval_flag5_app_rules | sval_flag5_status_report
#ifdef SVAL_LEADER_ENABLE
           | sval_flag5_sval_leader
#endif
        ;
}

void sval_app_foreground_kb(uint8_t *data, uint8_t length) {
    sval_app_foreground_command(data, length);
}

void sval_app_rules_kb(uint8_t *data, uint8_t length) {
    sval_app_rules_command(data, length);
}

uint8_t sval_layer_lookup_kb(keypos_t key) {
    return sval_app_rules_lookup(key);
}

void sval_pointing_sensor_kb(uint8_t *data, uint8_t length) {
    sval_squal_command(data, length);
}

void sval_flicker_latch_kb(uint8_t *data, uint8_t length) {
    sval_flicker_command(data, length);
}

void sval_typing_pause_kb(uint8_t *data, uint8_t length) {
    sval_typing_pause_command(data, length);
}

bool sval_host_recent(void) {
    return host_seen_any && timer_elapsed32(host_last_ms) < SVAL_HOST_ACTIVE_MS;
}

// RGB idle dimming and the host-sleep blackout: rgb_idle.c.

__attribute__((weak)) void sval_pointer_rest_apply(void) {}
__attribute__((weak)) void sval_pointer_status(sval_idle_status_t *st) {
    st->sensor_present = 0;
}
__attribute__((weak)) void    sval_pointer_identity(sval_pointer_identity_t *id) {}
__attribute__((weak)) void    sval_pointer_regs(uint8_t *out, uint8_t len) {}
__attribute__((weak)) uint8_t sval_pointer_own_bus(void) {
    return 0;
}
// Starts the driver for what the probe found; a build with every driver in uses it (pointing_auto).
__attribute__((weak)) void sval_pointer_select(const sval_probe_result_t *found) {}

__attribute__((weak)) uint8_t sval_pointer_retry_own(void) {
    return SVAL_RETRY_NONE;
}

// While this half has no working pointing module, it looks again for 30 s (pointer_reprobe.c).
#define SVAL_POINTER_PROBE_AFTER_MS SVAL_REPROBE_FIRST_MS

// This half's side and pointing module.
static void sval_local_pointer_identity(sval_pointer_identity_t *id) {
    memset(id, 0, sizeof(*id));
    sval_pointer_identity(id);
    // The other buses found something (or nothing) where the build's own module didn't answer;
    // a later search's find replaces it.
    bool                       own_missing = id->built_for == SVAL_SENSOR_NONE || id->detected == SVAL_SENSOR_NO_RESPONSE;
    const sval_probe_result_t *found       = sval_pointer_found();
    if (sval_pointer_searched() && own_missing && (found->detected != SVAL_SENSOR_NO_RESPONSE || id->built_for == SVAL_SENSOR_NONE)) {
        id->detected           = found->detected;
        id->product_id         = found->id0;
        id->inverse_product_id = found->id1;
    }
    id->flags |= SVAL_POINTER_REPORTED | (is_keyboard_left() ? SVAL_POINTER_LEFT : 0);
#ifdef SVAL_EITHER_HAND
    if (!sval_side_known()) id->flags = (id->flags & ~SVAL_POINTER_LEFT) | SVAL_POINTER_SIDE_UNKNOWN;
#endif
}

void sval_idle_status(sval_idle_status_t *st) {
    memset(st, 0, sizeof(*st));
    sval_pointer_status(st);
    st->rgb_val_now   = rgblight_get_val();
    st->rgb_val_awake = sval_rgb_awake_val();
    st->rgb_stage     = sval_rgb_idle_stage();
    st->rgb_enabled   = rgblight_is_enabled();
}

void sval_set_active_layer(uint32_t layer, bool save) {
    if (layer > 15) layer = 15;
    sval_active_layer = layer;
    // Layer callbacks first run from quantum_init(), before rgblight_init(). Right
    // after settings are initialized the RGB defaults are already enabled in RAM,
    // and driving the uninitialized LEDs blocks the first boot for good.
    // keyboard_post_init_kb() applies the colour once lighting is up.
    if (!is_rgblight_initialized) return;
    struct layer_hsv cols  = global_saved_values.layer_colors[layer];
    uint8_t          awake = sval_rgb_awake_val();
    uint8_t          shown = sval_rgb_shown_val();
    if (save) {
        rgblight_sethsv(cols.hue, cols.sat, awake); // store with the awake brightness
        if (shown != awake) rgblight_sethsv_noeeprom(cols.hue, cols.sat, shown);
    } else {
        rgblight_sethsv_noeeprom(cols.hue, cols.sat, shown);
    }
}

// RPC listener for split keyboard sync
// The lighting after the halves pair (again). QMK sends the other half the lighting
// state only when something changed, and that half redraws only on a mode or
// color change: a layer mask that arrives alone is stored, not shown. A half that
// restarted may also take the first sync before it is ready. So for a few pings
// after a pairing the half with USB marks the whole state changed again
// (sval_rgb_resync), and the other half redraws from what it holds.
#define SVAL_RGB_SYNC_PINGS 6
static uint8_t       rgb_resyncs;                     // the half with USB: pings left that resend everything
static uint8_t       rgb_redraws = SVAL_RGB_SYNC_PINGS; // the other half: pings left that redraw (from boot)
static volatile bool rgb_redraw_due;
// The other half: the idle flags changed in a ping, so the trackball's rest mode is applied
// from housekeeping. The link's handler runs in its own thread and must not write the
// sensor between the main loop's SPI steps (a burst read, a firmware upload).
static volatile bool pointer_rest_due;

void kb_sync_listener(uint8_t in_buflen, const void *in_data, uint8_t out_buflen, void *out_data) {
    const presence_rpc_t *in                = (const presence_rpc_t *)in_data;
    sval_ping_turbo                         = in->turbo_scan; // only for a wait of 0 from an older half
    global_saved_values.scan_prewait_us     = in->scan_prewait_us;
    global_saved_values.scan_postwait_us    = in->scan_postwait_us;
    global_saved_values.scan_period_us      = in->scan_period_us;
    global_saved_values.scan_idle_period_ms = in->scan_idle_period_ms;
    global_saved_values.scan_idle_after_ms  = in->scan_idle_after_ms;
    global_saved_values.scan_deep_after_s   = in->scan_deep_after_s;
    global_saved_values.scan_deep_period_ms = in->scan_deep_period_ms;
    if (global_saved_values.idle_flags != in->idle_flags) {
        global_saved_values.idle_flags = in->idle_flags;
        pointer_rest_due               = true; // applied from housekeeping, not from the link's handler
    }
    global_saved_values.scan_deep_clock_idx = in->scan_deep_clock_idx;
    // The master's optical debounce mode, when its ping carries it (RAM only, as above).
    bool has_debounce                        = in_buflen >= offsetof(presence_rpc_t, debounce_mode) + 1;
    global_saved_values.optical_debounce_off = !sval_debounce_sync_mode(has_debounce, has_debounce ? in->debounce_mode : 0, sval_optical_debounce_on());
    // The master's touchpad tap setting, when its ping carries it (RAM only).
    bool has_pad = in_buflen >= offsetof(presence_rpc_t, pad_gestures) + 1;
    pad_gestures_set(sval_pad_sync_setting(has_pad, has_pad ? in->pad_gestures : 0, pad_gestures));
    // And its touchpad tuning (RAM only).
    bool has_tune = in_buflen >= offsetof(presence_rpc_t, pad_tuning) + sizeof(in->pad_tuning);
    pad_tuning_set(sval_pad_tune_sync_setting(has_tune, has_tune ? in->pad_tuning : 0, pad_tuning));
    // And its palm rejection (RAM only).
    bool has_palm = in_buflen >= offsetof(presence_rpc_t, pad_palm) + 1;
    pad_palm_set(sval_pad_palm_sync_setting(has_palm, has_palm ? in->pad_palm : 0, pad_palm));
    // And its touchpad mode (RAM only).
    bool has_mode = in_buflen >= offsetof(presence_rpc_t, pad_mode) + 1;
    pad_mode_set(sval_pad_mode_sync_setting(has_mode, has_mode ? in->pad_mode : 0, pad_mode));
    // A ping from the half with USB: the link light's pairing (link_light.h).
    bool    has_quiet = in_buflen >= offsetof(presence_rpc_t, link_quiet) + 1;
    sval_link_ping_seen(has_quiet ? in->link_quiet : 0); // noted here, paired from housekeeping
    if (rgb_redraws) rgb_redraw_due = true; // drawn from housekeeping, not from the link's handler
#ifdef SVAL_UPDATER
    // The master's updater light (D24), when its ping carries it. Measured to
    // its own byte: the ping has grown past it since.
    bool has_light = in_buflen >= offsetof(presence_rpc_t, update_light) + 1;
    updater_split_light_seen(has_light, has_light ? in->update_light : 0);
#endif
    // Tell the master this half's side and sensor (Sval 0x2C). Older masters ignore it.
    if (out_data && out_buflen >= offsetof(presence_rsp_t, board_magic)) {
        presence_rsp_t *out = (presence_rsp_t *)out_data;
        if (out_buflen >= sizeof(presence_rsp_t)) {
            out->board_magic = SVAL_BOARD_RPC_MAGIC;
            sval_local_board_identity(&out->board);
        }
        out->magic[0] = SVAL_PRESENCE_RSP_MAGIC0;
        out->magic[1] = SVAL_PRESENCE_RSP_MAGIC1;
        sval_local_pointer_identity(&out->pointer);
#ifdef SVAL_UPDATER
        // And this build's version, for the master's mismatch check (D17, V).
        update_split_presence_fill(out->update, sizeof(out->update));
#endif
    }
}

// Scan Lab requests from the master run here on the other half.
static void scanlab_rpc_listener(uint8_t in_buflen, const void *in_data, uint8_t out_buflen, void *out_data) {
#ifdef SVAL_AZOTEQ_MULTITOUCH
    // The native touchpad's requests for this half's pad share this RPC
    // (azoteq/multitouch.h): the split message table stays the same.
    if (sval_mt_rpc(in_buflen, (const uint8_t *)in_data, out_buflen, (uint8_t *)out_data)) return;
    if (sval_touch_rpc(in_buflen, (const uint8_t *)in_data, out_buflen, (uint8_t *)out_data)) return; // the touch page
#endif
#ifdef SVAL_PERF_STATS
    if (sval_perf_split_rpc(in_buflen, (const uint8_t *)in_data, out_buflen, (uint8_t *)out_data)) return;
#endif
    if (sval_flicker_split_rpc(in_buflen, (const uint8_t *)in_data, out_buflen, (uint8_t *)out_data)) return; // Sval 0x3D for this half
    if (sval_squal_split_rpc(in_buflen, (const uint8_t *)in_data, out_buflen, (uint8_t *)out_data)) return;   // Sval 0x39 for this half
#ifdef SVAL_LINK_TEST
    if (sval_link_test_rpc(in_buflen, (const uint8_t *)in_data, out_buflen, (uint8_t *)out_data)) return; // dev builds: link light tests
#endif
#ifdef SVAL_EITHER_HAND
    if (sval_side_rpc(in_buflen, (const uint8_t *)in_data, out_buflen, (uint8_t *)out_data)) return; // Sval 0x33 for this half
#endif
    uint8_t req[SCANLAB_REQ_LEN] = {0};
    uint8_t rsp[SCANLAB_RSP_LEN] = {0};
    memcpy(req, in_data, in_buflen < SCANLAB_REQ_LEN ? in_buflen : SCANLAB_REQ_LEN);
    scanlab_handle(req, rsp);
    memcpy(out_data, rsp, out_buflen < SCANLAB_RSP_LEN ? out_buflen : SCANLAB_RSP_LEN);
}

void keyboard_post_init_kb(void) {
#ifndef DEBUG_MATRIX_SCAN_RATE
    // Debug off at every power-up, whatever the eeconfig debug byte says: the
    // debug console prints key events while it is on, and any program on the
    // host can read the console. Only a host turns it on (Sval 0x3E,
    // debug_console.c), in RAM. A keymap's keyboard_post_init_user still may.
    debug_config.raw = 0;
#endif
    build_reset_post_init(); // the settings were reset in quantum_init()
#ifdef SVAL_AZOTEQ_MULTITOUCH
    sval_mt_init();
#endif
    read_eeprom_kb();
    sval_pointer_rest_apply(); // the sensor was initialised before the flags were read
    sval_sleep_gating_init();
    set_dpi_from_eeprom();
    keyboard_post_init_user();
    scanlab_init();
#ifdef SVAL_UPDATER
    update_split_init(); // before kb_sync_listener can answer a presence ping
#endif
    transaction_register_rpc(KEYBOARD_SYNC_A, kb_sync_listener);
    transaction_register_rpc(KEYBOARD_SYNC_B, scanlab_rpc_listener);
    if (is_keyboard_master()) {
        sval_set_active_layer(sval_active_layer, false);
    }
}

// The presence ping to the other half (housekeeping_task_kb, shutdown_kb).
static void presence_fill(presence_rpc_t *p, uint8_t link_quiet) {
    *p = (presence_rpc_t){sval_timing_ping_turbo(global_saved_values.scan_prewait_us, global_saved_values.scan_postwait_us), global_saved_values.scan_prewait_us, global_saved_values.scan_postwait_us, global_saved_values.scan_period_us, global_saved_values.scan_idle_period_ms, global_saved_values.scan_idle_after_ms, global_saved_values.scan_deep_after_s, global_saved_values.scan_deep_period_ms, global_saved_values.idle_flags, global_saved_values.scan_deep_clock_idx};
#ifdef SVAL_UPDATER
    p->update_light = updater_split_light();
#endif
    p->debounce_mode = sval_debounce_sync_byte(sval_optical_debounce_on());
    p->pad_gestures  = sval_pad_sync_byte(pad_gestures);
    p->pad_tuning    = sval_pad_tune_sync_word(pad_tuning);
    p->pad_palm      = sval_pad_palm_sync_byte(pad_palm);
    p->pad_mode      = sval_pad_mode_sync_byte(pad_mode);
    p->link_quiet    = link_quiet;
}

// A restart on purpose (a soft reset, the bootloader): the half with USB tells the
// other half first, so neither shows the link light for it (link_light.h).
void sval_link_stopping(void) {
    sval_link_stopped();
    if (is_keyboard_master() && sval_other_half_connected()) {
        presence_rpc_t rpcout;
        presence_fill(&rpcout, SVAL_LINK_QUIET_STOPPING);
        presence_rsp_t rpcin = {0};
        transaction_rpc_exec(KEYBOARD_SYNC_A, sizeof(presence_rpc_t), &rpcout, sizeof(presence_rsp_t), &rpcin);
    }
}

bool shutdown_kb(bool jump_to_bootloader) {
    if (!shutdown_user(jump_to_bootloader)) return false;
#ifdef SVAL_UPDATER
    // The boot ROM's USB bootloader never feeds the session watchdog.
    if (jump_to_bootloader) session_watchdog_off();
#endif
    sval_link_stopping();
    return true;
}

#ifdef SVAL_UPDATER
// While USB is suspended the main loop runs no updater pass (chibios.c's
// suspend loop): no session watchdog. The first pass after the wake turns it
// on again if the session is still active.
void suspend_power_down_kb(void) {
    session_watchdog_off();
    suspend_power_down_user();
}
#endif

static bool is_connected = false;
bool        sval_other_half_connected(void) {
    return is_connected;
}

// A settings consolidation erases the whole store, 64 KiB at a time, and this
// half's main loop (and with it the presence ping) stops for several seconds:
// before each erase, the half with USB sends the other half a BUSY ping, so it
// allows a longer silence and shows no link light over a working cable
// (link_light.h). Called from the wear-leveling driver between erases, with
// interrupts on (platforms/chibios/drivers/wear_leveling/wear_leveling_rp2040_flash.c).
// Never from inside a split transaction (the transport's lock is not
// recursive): a write from there would wait here forever, so it is skipped.
void wear_leveling_rp2040_erasing_unit(void) {
    if (!is_keyboard_master() || !is_connected || chMtxGetNextMutexX() != NULL) return;
#ifdef SVAL_UPDATER
    if (sval_split_paused()) return; // only the updater's own requests cross a paused link
#endif
    presence_rpc_t rpcout;
    presence_fill(&rpcout, SVAL_LINK_QUIET_BUSY);
    presence_rsp_t rpcin = {0};
    transaction_rpc_exec(KEYBOARD_SYNC_A, sizeof(presence_rpc_t), &rpcout, sizeof(presence_rsp_t), &rpcin);
}

// The other half's pointer identity from its last ping reply (zero = not reported).
static sval_pointer_identity_t other_pointer;

// Sval POINTING_HARDWARE (0x2C) reply, after [0xDF] [0x2C]:
// [format = 1] [this half: 5 bytes] [other half: 5 bytes], each a sval_pointer_identity_t.
// The other half's block stays zero while it is disconnected or runs firmware without this.
void sval_pointing_hardware_kb(uint8_t *out, uint8_t length) {
    if (length < 1 + 2 * sizeof(sval_pointer_identity_t)) return;
    sval_pointer_identity_t mine;
    sval_local_pointer_identity(&mine);
    out[0] = 1;
    memcpy(&out[1], &mine, sizeof(mine));
    if (is_connected) memcpy(&out[1 + sizeof(mine)], &other_pointer, sizeof(other_pointer));
#ifdef SVAL_AZOTEQ_MULTITOUCH
    // The OS drives these pads as a touchpad: the pointer settings don't apply.
    for (uint8_t b = 0; b < 2; b++) {
        sval_pointer_identity_t *id = (sval_pointer_identity_t *)&out[1 + b * sizeof(mine)];
        if ((id->flags & SVAL_POINTER_REPORTED) && sval_mt_os_touchpad((id->flags & SVAL_POINTER_LEFT) ? 0 : 1)) id->flags |= SVAL_POINTER_OS_TOUCHPAD;
        if ((id->flags & SVAL_POINTER_REPORTED) && sval_mt_os_asks((id->flags & SVAL_POINTER_LEFT) ? 0 : 1)) id->flags |= SVAL_POINTER_OS_ASKS;
    }
#endif
}

// The identity block for one hand: this half's, or the other half's while it is connected.
static inline bool sval_pointer_for_hand(bool left, sval_pointer_identity_t *id, bool *local) {
    sval_local_pointer_identity(id);
    *local = true;
    if (((id->flags & SVAL_POINTER_LEFT) != 0) == left) return true;
    *local = false;
    if (is_connected && (other_pointer.flags & SVAL_POINTER_REPORTED) && ((other_pointer.flags & SVAL_POINTER_LEFT) != 0) == left) {
        *id = other_pointer;
        return true;
    }
    return false;
}

// Hands whose pointing module is an Azoteq pad (bit 0 left, bit 1 right), for
// the native touchpad (azoteq/multitouch.c) and Velocity Scroll.
uint8_t sval_pad_hands(void) {
    uint8_t mask = 0;
    for (uint8_t hand = 0; hand < 2; hand++) {
        sval_pointer_identity_t id;
        bool                    local;
        if (sval_pointer_for_hand(hand == 0, &id, &local) && id.detected == SVAL_SENSOR_AZOTEQ) mask |= 1u << hand;
    }
    return mask;
}

// The scroll kind of each hand's module (enum sval_scroll_kind), and whether
// the hand has settled: its module answered, or the boot search gave up on one.
#define SVAL_SCROLL_SETTLE_MS (SVAL_POINTER_PROBE_AFTER_MS + 1000)
// A hand no half reports (the other half, before or without the link) never
// settles (sval_scroll_hand_settled).
static bool scroll_hand_kind(uint8_t hand, uint8_t *kind) {
    sval_pointer_identity_t id;
    bool                    local  = false;
    uint8_t                 state  = SVAL_SCROLL_MODULE_ANSWERED;
    const bool              passed = timer_read32() >= SVAL_SCROLL_SETTLE_MS;
    *kind                          = SVAL_SCROLL_KIND_BALL;
    if (!sval_pointer_for_hand(hand == 0, &id, &local)) {
        state = SVAL_SCROLL_MODULE_UNSEEN;
    } else {
        if (id.detected == SVAL_SENSOR_AZOTEQ) *kind = SVAL_SCROLL_KIND_PAD;
        if (id.detected == SVAL_SENSOR_TRACKPOINT) *kind = SVAL_SCROLL_KIND_TRACKPOINT;
        if (id.detected == SVAL_SENSOR_NONE) state = SVAL_SCROLL_MODULE_UNCHECKED;
        if (id.detected == SVAL_SENSOR_NO_RESPONSE) state = SVAL_SCROLL_MODULE_NO_ANSWER;
    }
    return sval_scroll_hand_settled(state, local, sval_pointer_searched(), passed);
}

// The module a hand's DPI list is held to (enum sval_dpi_module): SVAL_DPI_MODULE_ANY until it is found.
static uint8_t hand_dpi_module(uint8_t hand) {
    sval_pointer_identity_t id;
    bool                    local;
    if (!sval_pointer_for_hand((hand & 1) == 0, &id, &local)) return SVAL_DPI_MODULE_ANY;
    switch (id.detected) {
        case SVAL_SENSOR_PMW3360: return SVAL_DPI_MODULE_PMW3360;
        case SVAL_SENSOR_PMW3389: return SVAL_DPI_MODULE_PMW3389;
        case SVAL_SENSOR_PMW3610: return SVAL_DPI_MODULE_PMW3610;
        case SVAL_SENSOR_AZOTEQ: return SVAL_DPI_MODULE_PAD;
        case SVAL_SENSOR_TRACKPOINT: return SVAL_DPI_MODULE_TRACKPOINT;
        default: return SVAL_DPI_MODULE_ANY;
    }
}

uint8_t sval_hand_dpi_limit(uint8_t hand) {
    return sval_dpi_index_limit(dpi_choices, DPI_CHOICES_LENGTH, hand_dpi_module(hand));
}

uint8_t sval_hand_dpi_clamp(uint8_t hand, uint8_t index) {
    return sval_dpi_index_clamp(dpi_choices, DPI_CHOICES_LENGTH, hand_dpi_module(hand), index);
}

// The kind of module a hand's scroll conversion uses, read every 100 ms.
uint8_t sval_hand_scroll_kind(uint8_t hand) {
    static uint8_t  kinds[2];
    static uint32_t read_at;
    static bool     read_once;
    if (!read_once || timer_elapsed32(read_at) >= 100) {
        read_once = true;
        read_at   = timer_read32();
        for (uint8_t h = 0; h < 2; h++) scroll_hand_kind(h, &kinds[h]);
    }
    return kinds[hand & 1];
}

// Once a hand's module is known (sval_scroll_migrate): its Scroll speed from
// the DPI it had (or the test build's touchpad speed), then its saved DPI index
// lowered to the pad's maximum, which changes nothing, since the pad stopped
// gaining there. Run from the main loop.
void sval_scroll_speed_task(void) {
    if (!scroll_speed_pending && !scroll_dpi_pending) return;
    bool changed = false;
    for (uint8_t hand = 0; hand < 2; hand++) {
        uint8_t kind;
        if (!scroll_hand_kind(hand, &kind)) continue;
        const uint8_t bit = 1u << hand;
        uint8_t *idx = hand ? &global_saved_values.right_dpi_index : &global_saved_values.left_dpi_index;
        uint16_t speed;
        uint8_t  lower;
        sval_scroll_migrate(kind, *idx, scroll_legacy_pct, dpi_choices, DPI_CHOICES_LENGTH, &speed, &lower);
        if (scroll_speed_pending & bit) {
            scroll_speed[hand] = speed;
            scroll_speed_pending &= ~bit;
            changed = true;
        }
        if (scroll_dpi_pending & bit) {
            scroll_dpi_pending &= ~bit;
            // Every hand's saved index is held to its module's maximum (a
            // trackball's, a touchpad's). A TrackPoint ignored its DPI before it
            // had a software speed, so on the first boot of this firmware its
            // index is set to 800, which is 1:1, the motion it has always had.
            uint8_t held = sval_dpi_index_clamp(dpi_choices, DPI_CHOICES_LENGTH, hand_dpi_module(hand), lower);
            if (kind == SVAL_SCROLL_KIND_TRACKPOINT && (tp_speed_pending & bit)) held = sval_trackpoint_base_index(dpi_choices, DPI_CHOICES_LENGTH);
            tp_speed_pending &= ~bit;
            if (held != *idx) {
                *idx    = held;
                changed = true;
            }
            // The hand's module takes the index it now has (a TrackPoint's speed has been set from the old one).
            if (hand) set_right_dpi(*idx); else set_left_dpi(*idx);
        }
    }
    if (changed) write_eeprom_kb();
}

#ifdef SVAL_FRAGMENT_IDX_LEFT_POINTING
// Each hand's pointing fragment (Sval 0x18) from the module identity 0x2C reports.
// 0xFF until that half has settled: not checked yet, or its own module missing before the
// boot probe of the other buses has run (the other half's probe runs on its own clock, so
// allow it a second more).
#    define SVAL_POINTER_SETTLED_MS (SVAL_POINTER_PROBE_AFTER_MS + SVAL_DETECT_TP_SETTLE_MS + 1000)
uint8_t sval_fragment_detect(uint8_t instance_idx) {
    bool left;
    if (instance_idx == SVAL_FRAGMENT_IDX_LEFT_POINTING)
        left = true;
    else if (instance_idx == SVAL_FRAGMENT_IDX_RIGHT_POINTING)
        left = false;
    else
        return SVAL_FRAGMENT_ID_NONE;
    sval_pointer_identity_t id;
    bool                    local;
    if (!sval_pointer_for_hand(left, &id, &local)) return SVAL_FRAGMENT_ID_NONE;
    if (id.detected == SVAL_SENSOR_NO_RESPONSE && (local ? !sval_pointer_searched() : timer_read32() < SVAL_POINTER_SETTLED_MS)) return SVAL_FRAGMENT_ID_NONE;
    return sval_pointing_fragment_for_detected(id.detected);
}
#endif

__attribute__((weak)) void sval_pointing_modes(sval_pointing_modes_t *m) {
    memset(m, 0, sizeof(*m));
}

#if defined(POINTING_DEVICE_ENABLE) && defined(SPLIT_POINTING_ENABLE) && defined(POINTING_DEVICE_COMBINED)
// Motion since the last POINTING_MOTION (0x2D) read, per physical hand ([0] left).
static sval_motion_acc_t motion_acc[2];
static uint32_t          motion_last_read;
static bool              motion_read_once = false;

// Both halves' reports after rotation and invert, before sniper, boost and scroll
// conversion (keymap_support.c). Counted only while a host app is reading them.
report_mouse_t pointing_device_task_combined_kb(report_mouse_t left_report, report_mouse_t right_report) {
#    if defined(SVAL_AZOTEQ_MULTITOUCH) && defined(MOUSE_EXTENDED_REPORT)
    // The other half's pad news counter rides in boot_x (azoteq.c); take it
    // off before anything else sees the report.
    sval_mt_remote_hint((uint8_t)(is_keyboard_left() ? right_report.boot_x : left_report.boot_x));
    left_report.boot_x = right_report.boot_x = 0;
#    endif
    if (motion_read_once && timer_elapsed32(motion_last_read) < SVAL_HOST_ACTIVE_MS) {
        sval_motion_accumulate(&motion_acc[0], left_report.x, left_report.y, left_report.h, left_report.v, left_report.buttons);
        sval_motion_accumulate(&motion_acc[1], right_report.x, right_report.y, right_report.h, right_report.v, right_report.buttons);
    }
#    ifdef SVAL_AZOTEQ_MULTITOUCH
    // While the native touchpad has the pads, their mouse output is zero; a
    // hand with a trackball or TrackPoint is never touched.
    if (sval_mt_suppress_hand(0)) left_report = (report_mouse_t){0};
    if (sval_mt_suppress_hand(1)) right_report = (report_mouse_t){0};
#    endif
#    ifdef SVAL_EITHER_HAND
    // As keys (side.c): nothing from a hand whose side is not sound.
    if (!sval_side_row_allowed(0)) left_report = (report_mouse_t){0};
    if (!sval_side_row_allowed(MATRIX_ROWS / 2)) right_report = (report_mouse_t){0};
#    endif
#    ifdef SVAL_SCROLL_TEST
    sval_scroll_test_motion(&left_report, &right_report);
#    endif
    return pointing_device_task_combined_user(left_report, right_report);
}

void sval_pointing_motion_kb(uint8_t *out, uint8_t length) {
    if (length < SVAL_MOTION_REPORT_LEN) return;
    sval_pointing_modes_t modes;
    sval_pointing_modes(&modes);
    out[0]           = SVAL_MOTION_FORMAT;
    out[1]           = modes.global_bits & 0x3F;
    out[2]           = sval_motion_elapsed(!motion_read_once, timer_elapsed32(motion_last_read));
    motion_last_read = timer_read32();
    motion_read_once = true;
    for (uint8_t hand = 0; hand < 2; hand++) {
        bool                    left = hand == 0;
        sval_pointer_identity_t id;
        bool                    local;
        if (!sval_pointer_for_hand(left, &id, &local) || !(id.flags & SVAL_POINTER_INIT_OK)) continue; // block stays zero
        uint8_t flags = SVAL_MOTION_VALID;
        if (left ? modes.left_scroll : modes.right_scroll) flags |= SVAL_MOTION_SCROLLING;
        if (left ? modes.left_automouse : modes.right_automouse) flags |= SVAL_MOTION_AUTOMOUSE;
        sval_motion_pack_hand(&out[left ? SVAL_MOTION_LEFT_OFF : SVAL_MOTION_RIGHT_OFF], &motion_acc[hand], flags);
    }
    out[SVAL_MOTION_AXIS_OFF] = modes.axis_state;
    if (modes.has_vs && length >= SVAL_MOTION_VS_OFF + SVAL_MOTION_VS_LEN) sval_motion_pack_vs(&out[SVAL_MOTION_VS_OFF], &modes.vs);
    if (modes.sniper_div && length >= SVAL_MOTION_FACTORS_OFF + SVAL_MOTION_FACTORS_LEN) {
        out[SVAL_MOTION_FACTORS_OFF]     = SVAL_MOTION_FACTORS_MAGIC;
        out[SVAL_MOTION_FACTORS_OFF + 1] = modes.sniper_div > 255 ? 255 : (uint8_t)modes.sniper_div;
        out[SVAL_MOTION_FACTORS_OFF + 2] = modes.boost_mult > 255 ? 255 : (uint8_t)modes.boost_mult;
    }
    memset(motion_acc, 0, sizeof(motion_acc));
}
#endif

#ifdef POINTING_DEVICE_ENABLE
// Every source's wheel counts, at most one detent per axis per report, the
// rest carried (wheel_pace.h). A Mac reads counts as lines: no change there.
static sval_wheel_pace_t wheel_pace;
report_mouse_t           pointing_device_task_kb(report_mouse_t mouse_report) {
    int16_t      h  = mouse_report.h, v = mouse_report.v;
    os_variant_t os = detected_host_os();
    sval_wheel_pace(&wheel_pace, &h, &v, os == OS_MACOS || os == OS_IOS);
    mouse_report.h = h;
    mouse_report.v = v;
    return pointing_device_task_user(mouse_report);
}
#endif

#ifdef SVAL_NATIVE_PTP
// POINTING_CONTACTS (Sval 0x2F, docs/protocol.md): every touch contact on its
// pad, from the native touchpad. Only the USB half has it.
void sval_pointing_contacts_kb(uint8_t *out, uint8_t length) {
    if (!is_keyboard_master()) return;
    sval_ptp_contacts(out, length);
}
#endif

// Custom USB wake handler for split keyboards with NO_USB_STARTUP_CHECK
// This replaces the wake functionality that NO_USB_STARTUP_CHECK disables
static void sval_usb_wake_handler(void) {
    // Only master half handles USB wake
    if (!is_keyboard_master()) return;

    // Check if USB is in suspended state
    if (USB_DRIVER.state == USB_SUSPENDED) {
        // Check if host has enabled remote wakeup capability
        if (USB_DRIVER.status & USB_GETSTATUS_REMOTE_WAKEUP_ENABLED) {
            // Check for wake condition (key pressed)
            if (sval_usb_wake_key_down()) {
                usbWakeupHost(&USB_DRIVER);
#if USB_SUSPEND_WAKEUP_DELAY > 0
                wait_ms(USB_SUSPEND_WAKEUP_DELAY);
#endif
            }
        }
    }
}

#if defined(SVAL_TOUCH_DEV) || defined(SVAL_PERF_STATS) || defined(SVAL_SCROLL_TEST)
// Raw HID 0xFC (modules/svalboard/core/client_wrapper.c): the dev builds'
// touchpad command (op 0x42), timing counters (op 0x43) and scroll test
// motion (op 0x44). Not a released
// protocol; release builds have neither.
void sval_dev_command(uint8_t *data, uint8_t length) {
    if (length != RAW_EPSIZE) return;
    uint8_t op = data[6];
#    ifdef SVAL_PERF_STATS
    if (op == 0x43) {
        sval_perf_command(data, length);
        return;
    }
#    endif
#    ifdef SVAL_SCROLL_TEST
    if (op == 0x44) {
        sval_scroll_test_command(data, length);
        return;
    }
#    endif
#    ifdef SVAL_TOUCH_DEV
    if (op == 0x42) {
        sval_mt_command(data, length);
        return;
    }
#    endif
    memset(data + 6, 0, length - 6);
    data[6] = 0x80 | op;
    data[7] = 2; // unknown op
}
#endif

void housekeeping_task_kb(void) {
#ifdef SVAL_PERF_STATS
    sval_perf_loop();
#endif
#ifdef SVAL_AZOTEQ_MULTITOUCH
#    ifdef SVAL_PERF_STATS
    uint32_t mt_started = sval_perf_now_us();
    sval_mt_task();
    sval_perf_section(SVAL_PERF_SEC_TOUCH_TASK, sval_perf_now_us() - mt_started);
#    else
    sval_mt_task();
#    endif
    sval_touch_task();
#endif
    sval_pointer_probe_task();
    sval_scroll_speed_task();
    sval_app_rules_task();
#ifdef SVAL_EITHER_HAND
    sval_side_task();
#endif
    sval_usb_wake_handler();
    if (is_keyboard_master()) sval_typing_pause_task();
    scanlab_housekeeping();
    sval_link_task();
    if (pointer_rest_due) { // the other half, after a ping changed the idle flags
        pointer_rest_due = false;
        sval_pointer_rest_apply();
    }
    if (rgb_redraw_due) { // the other half, after a ping: draw what the half with USB sent
        rgb_redraw_due = false;
        rgb_redraws--;
        rgblight_set();
    }
#ifdef SVAL_KEYTEST
    keytest_task();
#endif
#ifdef SVAL_UPDATER
    // The updater owns the LEDs and the flash while active: no idle dimming,
    // and no identity reboot. On the half without USB, the session the other
    // half runs over KEYBOARD_UPDATE does its slow work here first (M2).
    if (!is_keyboard_master()) update_split_slave_task();
    updater_task();
    if (!updater_active()) identity_task();
#else
    identity_task();
#endif

    if (is_keyboard_master()) {
#ifdef SVAL_UPDATER
        if (!updater_active())
#endif
            sval_rgb_idle_task();
        sval_rgb_host_sleep_task();
        static uint32_t last_ping = 0;
#ifdef SVAL_UPDATER
        // No presence ping while the split link is paused (D15); the first
        // pass after the resume pings.
        if (timer_elapsed(last_ping) > 500 && !sval_split_paused()) {
#else
        if (timer_elapsed(last_ping) > 500) {
#endif
            presence_rpc_t rpcout;
            presence_fill(&rpcout, sval_link_quiet() ? SVAL_LINK_QUIET_SUSPEND : 0);
            if (rgb_resyncs) { // a few pings after a pairing: resend the whole lighting state
                rgb_resyncs--;
                sval_rgb_resync();
            }
            presence_rsp_t rpcin = {0};
            if (transaction_rpc_exec(KEYBOARD_SYNC_A, sizeof(presence_rpc_t), &rpcout, sizeof(presence_rsp_t), &rpcin)) {
                if (rpcin.magic[0] == SVAL_PRESENCE_RSP_MAGIC0 && rpcin.magic[1] == SVAL_PRESENCE_RSP_MAGIC1 && (rpcin.pointer.flags & SVAL_POINTER_REPORTED)) {
                    other_pointer = rpcin.pointer;
                } else {
                    memset(&other_pointer, 0, sizeof(other_pointer));
                }
                // The other half's main board block (Sval 0x38), when its firmware sends one.
                sval_other_board_set(rpcin.board_magic == SVAL_BOARD_RPC_MAGIC && (rpcin.board.flags & SVAL_BOARD_REPORTED) ? &rpcin.board : NULL);
#ifdef SVAL_EITHER_HAND
                {
                    const uint8_t f = other_pointer.flags;
                    sval_side_other_set(true, (f & SVAL_POINTER_REPORTED) != 0, (f & SVAL_POINTER_SIDE_UNKNOWN) ? SVAL_SIDE_UNKNOWN : (f & SVAL_POINTER_LEFT) ? SVAL_SIDE_LEFT : SVAL_SIDE_RIGHT);
                }
#endif
#ifdef SVAL_UPDATER
                // The other half's update_presence_t, after the pointer block.
                update_split_presence_result(true, rpcin.update, sizeof(rpcin.update));
#endif
                if (!is_connected) {
                    is_connected = true;
                    sval_rgb_resync(); // the other half may have restarted (it is powered over the cable)
                    rgb_resyncs = SVAL_RGB_SYNC_PINGS;
#ifdef SVAL_UPDATER
                    // D21: no settings write while an update runs (the other
                    // half reconnects after its commit, while this one may be
                    // staging its own update).
                    if (!updater_active())
#endif
                        sval_on_reconnect();
                }
            } else {
#ifdef SVAL_UPDATER
                update_split_presence_result(false, NULL, 0);
#endif
                sval_other_board_set(NULL);
#ifdef SVAL_EITHER_HAND
                sval_side_other_set(false, false, SVAL_SIDE_UNKNOWN);
#endif
                is_connected = false;
            }
            last_ping = timer_read32();
        }
    }
}

// QMK sends the other half the lighting state only when something changed
// (quantum/split_common/transactions.c, PUT_RGBLIGHT). A half that restarted
// while the link was down never gets the current mode, color or layers that
// way: mark them all changed, and the next exchange sends them.
#if defined(RGBLIGHT_ENABLE) && defined(RGBLIGHT_SPLIT)
extern rgblight_status_t rgblight_status; // quantum/rgblight/rgblight.c
#endif
void sval_rgb_resync(void) {
#if defined(RGBLIGHT_ENABLE) && defined(RGBLIGHT_SPLIT)
    if (is_keyboard_master()) rgblight_status.change_flags |= RGBLIGHT_STATUS_CHANGE_MODE | RGBLIGHT_STATUS_CHANGE_HSVS | RGBLIGHT_STATUS_CHANGE_LAYERS | RGBLIGHT_STATUS_CHANGE_TIMER;
#endif
}

// The link light cleared (link_light.h): show the current state at once on both
// halves, whatever the idle dimming did meanwhile. From housekeeping (sval_link_task).
void sval_link_recovered(void) {
    sval_rgb_wake();
    sval_rgb_resync();
    rgb_resyncs = SVAL_RGB_SYNC_PINGS;
    rgb_redraws = SVAL_RGB_SYNC_PINGS;
    // The other half: the ping that brought the pairing back has been handled
    // already, so the first redraw is due now, as that ping would have made it.
    if (!is_keyboard_master()) rgb_redraw_due = true;
}

void sval_on_reconnect(void) {
    // Reset colors, or it won't communicate the right color.
    rgblight_sethsv_noeeprom(0, 0, rgblight_get_val()); // reuse existing val, so brightness doesn't reset
    sval_set_active_layer(sval_active_layer, true);
}

#ifndef SVALBOARD_REENABLE_BOOTMAGIC_LITE
// This is to override `bootmagic_lite` feature (see docs/feature_bootmagic.md),
// which can't be turned off in the usual way (via info.json) because setting
// `VIA_ENABLE` forces `BOOTMAGIC_ENABLE` in `builddefs/common_features.mk`.
//
// Obviously if you find this feature useful, you might want to define the
// SVALBOARD_... gating macro, and then possibly also (re-)define the
// `"bootmagic": { "matrix": [X,Y] },` in `info.json` to point the matrix at
// a more useful key than the [0,0] default. Ideally a center key, which is
// normally ~always present. Because the default (thumb knuckle) means that
// if you boot with the key pulled out, the eeprom gets cleared.

void bootmagic_lite(void) {
    // boo!
}
#endif

__attribute__((weak)) void recalibrate_pointer(void) {}

const char chordal_hold_layout[MATRIX_ROWS][MATRIX_COLS] PROGMEM = LAYOUT('R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'R', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', 'L', '*', '*', '*', '*', '*', '*', '*', '*', '*', '*', '*', '*');

#if VIA_ENABLE
// VIA custom keyboard value IDs (channel 1)
enum sval_via_value_id {
    id_left_dpi            = 0,
    id_left_scroll         = 1,
    id_right_dpi           = 2,
    id_right_scroll        = 3,
    id_automouse_enable    = 4,
    id_automouse_timeout   = 5,
    id_automouse_threshold = 6,
    id_natural_scroll      = 7,
    id_axis_lock           = 8,
    id_turbo_scan          = 9,  // older hosts: a write sets both scan waits from the preset; a read returns the preset they match, or 0xFF
    id_automouse_decay     = 10, // Accumulator decay time in 10ms units
    id_left_automouse      = 11, // Left pointer movement activates the mouse layer
    id_right_automouse     = 12, // Right pointer movement activates the mouse layer
    id_scan_prewait_us     = 13, // u16: row-on settle time, us (a write of 0 stores 90)
    id_scan_postwait_us    = 14, // u16: row-off recovery time, us (a write of 0 stores 90)
    id_hw_revision         = 15, // read-only: 0 = revision A, 1 = revision B (flipfet)
    // 16-19: tapping settings
    id_scan_period_us      = 20, // u16: frame period while active (0 = unpaced)
    id_scan_idle_period_ms = 21, // u16: light idle frame period, ms (<= active = no change)
    id_scan_idle_after_ms  = 22, // u16: light idle timeout since last matrix change, ms (0 = never)
    id_scan_deep_after_s   = 23, // u16: deep idle timeout, seconds (0 = never)
    id_scan_deep_period_ms = 24, // u16: deep idle frame period, ms
    id_idle_pointer_rest   = 25, // toggle: trackball sensor rest modes
    id_idle_rgb_dim        = 26, // toggle: dim RGB in light idle, off in deep idle
    id_idle_cpu_sleep      = 27, // toggle: sleep the core between paced frames
    id_idle_low_clock      = 28, // toggle: 48 MHz system clock in deep idle
    id_idle_long_nap       = 29, // toggle: long naps in deep idle
    id_scan_deep_clock_idx = 30, // u8 dropdown: deep-idle clock 0 = 48 MHz, 1 = 24 MHz, 2 = 12 MHz
    id_thumb_hand          = 31, // read-only: [0] class (enum sval_thumb_hand), [1] raw bits (sval_thumb_hand_raw)
    // 16-19 are reserved: an old "Tapping" menu used them without a handler. The
    // tapping term and hold options are QMK settings 7 and 22-24 (Sval 0x11/0x12).
    // 31: id_thumb_hand (above)
    id_layer0_color = 32,
    // 32-47 are layer colors (id_layer0_color + layer)
    id_optical_debounce     = 48, // toggle: debounce the optical keys (1, the default) or not (0); the thumb Double Down always is
    id_automouse_timeout_ms = 49, // u16: auto mouse layer timeout, ms, 100-2000 in 10 ms steps
    id_automouse_no_timeout = 50, // toggle: the auto mouse layer has no timeout (the old "Infinite")
    // The touchpad tap setting (pad_gestures.h), with sval_flag3_pad_gestures:
    id_pad_tap        = 51, // toggle: a tap clicks (1, the default)
    id_pad_two_finger = 52, // toggle: a two-finger tap right clicks (1, the default)
    id_pad_hold       = 53, // toggle: press and hold presses the left button (1, the default)
    id_pad_hold_ms    = 54, // u16: the hold time, ms, nearest of sval_pad_hold_ms (300, the default)
    // The touchpad tuning (pad_gestures.h), with sval_flag3_pad_tuning:
    id_pad_dead_zone    = 55, // u16: the dead zone, 0.01 mm, nearest of sval_pad_dead_zone_mm100 (120, the default)
    id_pad_tap_ms       = 56, // u16: the tap time, ms, nearest of sval_pad_tap_ms (150, the default)
    id_pad_scroll_start = 57, // u16: the scroll distance, 0.01 mm; 0 (or the build's own) is the build's own
    // The touchpad palm rejection (pad_gestures.h), with sval_flag4_pad_palm:
    id_pad_palm = 58, // u16: a contact with more area than this, in channels, is a palm; 0 (the default) is off
    // The touchpad mode (pad_gestures.h), with sval_flag4_pad_mode:
    id_pad_touchpad_mode = 59, // 0 Automatic (the default): a touchpad when the OS asks; 1 built-in gestures always
    // Scroll speed (scroll_speed.h), with sval_flag4_scroll_speed:
    id_pad_scroll_speed_alias = 60, // u16: the touchpad hand's Scroll speed (an alias of 61 or 62, for the test build's Keybard)
    id_scroll_speed_left      = 61, // u16: the left hand's Scroll speed, percent, 20-1000 (100 the default)
    id_scroll_speed_right     = 62, // u16: the right hand's Scroll speed
    // Auto Mouse layers (automouse_layers.h), with sval_flag4_automouse_layers:
    id_automouse_layers_only = 63, // toggle: 0 Everywhere (the default), 1 Only on Selected Layers
    id_automouse_layer_mask  = 64, // u16: bit n set, Auto Mouse is off on layer n (counts only with value 63 on)
};

void via_custom_value_command_kb(uint8_t *data, uint8_t length) {
    if (length >= 3 && data[1] == KEYTEST_CHANNEL) {
#    ifdef SVAL_KEYTEST
        keytest_command(data, length);
#    else
        data[0] = id_unhandled;
#    endif
        return;
    }
    // New VIA API: data[0]=command, data[1]=channel, data[2]=value_id, data[3+]=value_data
    if (data[1] == SCANLAB_CHANNEL) {
        scanlab_via_command(data, length);
        return;
    }
    if (data[1] == IDENTITY_CHANNEL) {
        identity_via_command(data, length);
        return;
    }
#    ifdef SVAL_UPDATER
    if (data[1] == UPDATE_CHANNEL) {
        updater_via_command(data, length);
        return;
    }
#    endif
    uint8_t  command    = data[0];
    uint8_t *value_id   = &data[2];
    uint8_t *value_data = &data[3];

    switch (command) {
        case id_custom_set_value:
#    ifdef SVAL_TEST_HOOKS
            if (*value_id == 0xF2) { // test: pretend the keymap was written by an older keycode version
                nvm_via_update_keycodes_version(value_data[0]);
                break;
            }
#    endif
            switch (*value_id) {
                case id_left_dpi:
                    if (value_data[0] < DPI_CHOICES_LENGTH) {
                        // Held to the module's maximum: a write above it stores the maximum.
                        global_saved_values.left_dpi_index = sval_hand_dpi_clamp(0, value_data[0]);
                        set_left_dpi(global_saved_values.left_dpi_index);
                    }
                    break;
                case id_left_scroll:
                    global_saved_values.left_scroll = value_data[0];
                    break;
                case id_right_dpi:
                    if (value_data[0] < DPI_CHOICES_LENGTH) {
                        // Held to the module's maximum: a write above it stores the maximum.
                        global_saved_values.right_dpi_index = sval_hand_dpi_clamp(1, value_data[0]);
                        set_right_dpi(global_saved_values.right_dpi_index);
                    }
                    break;
                case id_right_scroll:
                    global_saved_values.right_scroll = value_data[0];
                    break;
                case id_automouse_enable:
                    global_saved_values.auto_mouse = value_data[0];
                    break;
                case id_automouse_timeout:
                    sval_automouse_set_choice(value_data[0], &global_saved_values.mh_timer_index, &global_saved_values.automouse_10ms);
                    break;
                case id_automouse_timeout_ms:
                    sval_automouse_set_ms(value_data[0] | (value_data[1] << 8), &global_saved_values.mh_timer_index, &global_saved_values.automouse_10ms);
                    break;
                case id_automouse_no_timeout:
                    sval_automouse_set_never(value_data[0] != 0, &global_saved_values.mh_timer_index, &global_saved_values.automouse_10ms);
                    break;
                case id_natural_scroll:
                    global_saved_values.natural_scroll = value_data[0];
                    break;
                case id_axis_lock:
                    global_saved_values.axis_scroll_lock = value_data[0];
                    break;
                case id_turbo_scan: {
                    uint16_t pre, post;
                    if (sval_timing_set_preset(value_data[0], &pre, &post)) {
                        global_saved_values.scan_prewait_us  = pre;
                        global_saved_values.scan_postwait_us = post;
                    }
                    break;
                }
                case id_automouse_threshold:
                    global_saved_values.automouse_threshold = value_data[0] | (value_data[1] << 8);
                    break;
                case id_automouse_decay:
                    global_saved_values.automouse_decay = sval_automouse_decay_setting(value_data[0]);
                    break;
                case id_left_automouse:
                    global_saved_values.left_automouse = value_data[0];
                    break;
                case id_right_automouse:
                    global_saved_values.right_automouse = value_data[0];
                    break;
                case id_scan_prewait_us:
                    global_saved_values.scan_prewait_us = sval_timing_written_us(value_data[0] | (value_data[1] << 8));
                    break;
                case id_scan_postwait_us:
                    global_saved_values.scan_postwait_us = sval_timing_written_us(value_data[0] | (value_data[1] << 8));
                    break;
                case id_scan_period_us:
                    global_saved_values.scan_period_us = value_data[0] | (value_data[1] << 8);
                    break;
                case id_scan_idle_period_ms:
                    global_saved_values.scan_idle_period_ms = value_data[0] | (value_data[1] << 8);
                    break;
                case id_scan_idle_after_ms:
                    global_saved_values.scan_idle_after_ms = value_data[0] | (value_data[1] << 8);
                    break;
                case id_scan_deep_after_s:
                    global_saved_values.scan_deep_after_s = value_data[0] | (value_data[1] << 8);
                    break;
                case id_scan_deep_period_ms:
                    global_saved_values.scan_deep_period_ms = value_data[0] | (value_data[1] << 8);
                    break;
                case id_scan_deep_clock_idx:
                    global_saved_values.scan_deep_clock_idx = value_data[0] > 2 ? 2 : value_data[0];
                    break;
                case id_optical_debounce:
                    global_saved_values.optical_debounce_off = value_data[0] == 0;
                    break;
                case id_pad_tap:
                    pad_gestures_set(sval_pad_with(pad_gestures, SVAL_PAD_TAP_OFF, value_data[0] != 0));
                    break;
                case id_pad_two_finger:
                    pad_gestures_set(sval_pad_with(pad_gestures, SVAL_PAD_TWO_FINGER_OFF, value_data[0] != 0));
                    break;
                case id_pad_hold:
                    pad_gestures_set(sval_pad_with(pad_gestures, SVAL_PAD_HOLD_OFF, value_data[0] != 0));
                    break;
                case id_pad_hold_ms:
                    pad_gestures_set(sval_pad_with_hold_ms(pad_gestures, value_data[0] | (value_data[1] << 8)));
                    break;
                case id_pad_dead_zone:
                    pad_tuning_set(sval_pad_tune_with_dead_zone(pad_tuning, value_data[0] | (value_data[1] << 8)));
                    break;
                case id_pad_tap_ms:
                    pad_tuning_set(sval_pad_tune_with_tap_ms(pad_tuning, value_data[0] | (value_data[1] << 8)));
                    break;
                case id_pad_palm:
                    pad_palm_set(sval_pad_palm_from_value(value_data));
                    break;
                case id_pad_touchpad_mode:
                    pad_mode_set(value_data[0]);
                    break;
                case id_automouse_layers_only:
                    sval_automouse_layers_mode = value_data[0] ? SVAL_AUTOMOUSE_LAYERS_SELECTED : SVAL_AUTOMOUSE_LAYERS_EVERYWHERE;
                    break;
                case id_automouse_layer_mask:
                    sval_automouse_layer_mask = value_data[0] | (value_data[1] << 8);
                    break;
                case id_scroll_speed_left:
                case id_scroll_speed_right:
                    scroll_speed_set(*value_id == id_scroll_speed_right, value_data[0] | (value_data[1] << 8));
                    break;
                case id_pad_scroll_speed_alias: {
                    // Every touchpad hand, or the right one when no pad is known.
                    uint8_t pads = sval_pad_hands();
                    if (!pads) pads = 2;
                    for (uint8_t hand = 0; hand < 2; hand++) {
                        if (pads & (1u << hand)) scroll_speed_set(hand, value_data[0] | (value_data[1] << 8));
                    }
                    break;
                }
                case id_pad_scroll_start: {
                    // The build's own distance, as it reads back, is the build's own.
                    uint16_t mm = value_data[0] | (value_data[1] << 8);
                    if (mm == sval_pad_scroll_build_mm100()) mm = 0;
                    pad_tuning_set(sval_pad_tune_with_scroll(pad_tuning, mm));
                    break;
                }
                // Before this, the four idle toggles above id_idle_long_nap fell
                // into id_optical_debounce: they changed the debounce mode, not their bit.
                case id_idle_pointer_rest:
                case id_idle_rgb_dim:
                case id_idle_cpu_sleep:
                case id_idle_low_clock:
                case id_idle_long_nap: {
                    uint8_t bit = 1u << (*value_id - id_idle_pointer_rest);
                    if (value_data[0])
                        global_saved_values.idle_flags |= bit;
                    else
                        global_saved_values.idle_flags &= ~bit;
                    if (bit == SVAL_IDLE_POINTER_REST) sval_pointer_rest_apply();
                    break;
                }
                default:
                    // Layer colors: id 32-47
                    if (*value_id >= id_layer0_color && *value_id < id_layer0_color + 16) {
                        uint8_t layer = *value_id - id_layer0_color;
                        // VIA color is H, S (2 bytes)
                        global_saved_values.layer_colors[layer].hue = value_data[0];
                        global_saved_values.layer_colors[layer].sat = value_data[1];
                        // Update display if this is the active layer
                        if (layer == sval_active_layer) {
                            sval_set_active_layer(layer, false);
                        }
                    }
                    break;
            }
            break;

        case id_custom_get_value:
#    ifdef SVAL_TEST_HOOKS
            if (*value_id == 0xF2) { // test: stored keycode version
                value_data[0] = nvm_via_read_keycodes_version();
                break;
            }
#    endif
            switch (*value_id) {
                case id_left_dpi:
                    value_data[0] = global_saved_values.left_dpi_index;
                    break;
                case id_left_scroll:
                    value_data[0] = global_saved_values.left_scroll;
                    break;
                case id_right_dpi:
                    value_data[0] = global_saved_values.right_dpi_index;
                    break;
                case id_right_scroll:
                    value_data[0] = global_saved_values.right_scroll;
                    break;
                case id_automouse_enable:
                    value_data[0] = global_saved_values.auto_mouse;
                    break;
                case id_automouse_timeout:
                    value_data[0] = global_saved_values.mh_timer_index;
                    break;
                case id_natural_scroll:
                    value_data[0] = global_saved_values.natural_scroll;
                    break;
                case id_axis_lock:
                    value_data[0] = global_saved_values.axis_scroll_lock;
                    break;
                case id_turbo_scan:
                    value_data[0] = sval_timing_preset(global_saved_values.scan_prewait_us, global_saved_values.scan_postwait_us);
                    break;
                case id_automouse_timeout_ms: {
                    uint16_t ms   = sval_automouse_ms(global_saved_values.mh_timer_index, global_saved_values.automouse_10ms);
                    value_data[0] = ms & 0xFF;
                    value_data[1] = ms >> 8;
                    break;
                }
                case id_automouse_no_timeout:
                    value_data[0] = global_saved_values.mh_timer_index == SVAL_AUTOMOUSE_NEVER_INDEX ? 1 : 0;
                    break;
                case id_automouse_threshold:
                    value_data[0] = global_saved_values.automouse_threshold & 0xFF;
                    value_data[1] = (global_saved_values.automouse_threshold >> 8) & 0xFF;
                    break;
                case id_automouse_decay:
                    value_data[0] = global_saved_values.automouse_decay;
                    break;
                case id_left_automouse:
                    value_data[0] = global_saved_values.left_automouse;
                    break;
                case id_right_automouse:
                    value_data[0] = global_saved_values.right_automouse;
                    break;
                case id_scan_prewait_us:
                    value_data[0] = global_saved_values.scan_prewait_us & 0xFF;
                    value_data[1] = (global_saved_values.scan_prewait_us >> 8) & 0xFF;
                    break;
                case id_scan_postwait_us:
                    value_data[0] = global_saved_values.scan_postwait_us & 0xFF;
                    value_data[1] = (global_saved_values.scan_postwait_us >> 8) & 0xFF;
                    break;
                case id_hw_revision:
                    value_data[0] = sval_hw_rev();
                    break;
                case id_thumb_hand:
                    value_data[0] = sval_thumb_hand();
                    value_data[1] = sval_thumb_hand_raw();
                    break;
                case id_scan_period_us:
                    value_data[0] = global_saved_values.scan_period_us & 0xFF;
                    value_data[1] = (global_saved_values.scan_period_us >> 8) & 0xFF;
                    break;
                case id_scan_idle_period_ms:
                    value_data[0] = global_saved_values.scan_idle_period_ms & 0xFF;
                    value_data[1] = (global_saved_values.scan_idle_period_ms >> 8) & 0xFF;
                    break;
                case id_scan_idle_after_ms:
                    value_data[0] = global_saved_values.scan_idle_after_ms & 0xFF;
                    value_data[1] = (global_saved_values.scan_idle_after_ms >> 8) & 0xFF;
                    break;
                case id_scan_deep_after_s:
                    value_data[0] = global_saved_values.scan_deep_after_s & 0xFF;
                    value_data[1] = (global_saved_values.scan_deep_after_s >> 8) & 0xFF;
                    break;
                case id_scan_deep_period_ms:
                    value_data[0] = global_saved_values.scan_deep_period_ms & 0xFF;
                    value_data[1] = (global_saved_values.scan_deep_period_ms >> 8) & 0xFF;
                    break;
                case id_scan_deep_clock_idx:
                    value_data[0] = global_saved_values.scan_deep_clock_idx;
                    break;
                case id_idle_pointer_rest:
                case id_idle_rgb_dim:
                case id_idle_cpu_sleep:
                case id_idle_low_clock:
                case id_idle_long_nap:
                    value_data[0] = (global_saved_values.idle_flags >> (*value_id - id_idle_pointer_rest)) & 1;
                    break;
                case id_optical_debounce:
                    value_data[0] = sval_optical_debounce_on() ? 1 : 0;
                    break;
                case id_pad_tap:
                    value_data[0] = sval_pad_tap_on(pad_gestures) ? 1 : 0;
                    break;
                case id_pad_two_finger:
                    value_data[0] = sval_pad_two_finger_on(pad_gestures) ? 1 : 0;
                    break;
                case id_pad_hold:
                    value_data[0] = sval_pad_hold_on(pad_gestures) ? 1 : 0;
                    break;
                case id_pad_hold_ms: {
                    uint16_t ms   = sval_pad_hold_time_ms(pad_gestures);
                    value_data[0] = ms & 0xFF;
                    value_data[1] = ms >> 8;
                    break;
                }
                case id_pad_palm:
                    value_data[0] = pad_palm;
                    value_data[1] = 0;
                    break;
                case id_pad_touchpad_mode:
                    value_data[0] = pad_mode;
                    break;
                case id_automouse_layers_only:
                    value_data[0] = sval_automouse_layers_mode;
                    break;
                case id_automouse_layer_mask:
                    value_data[0] = sval_automouse_layer_mask & 0xFF;
                    value_data[1] = sval_automouse_layer_mask >> 8;
                    break;
                case id_scroll_speed_left:
                case id_scroll_speed_right:
                case id_pad_scroll_speed_alias: {
                    uint8_t hand = *value_id == id_scroll_speed_right;
                    if (*value_id == id_pad_scroll_speed_alias) hand = (sval_pad_hands() & 1) ? 0 : 1; // the first touchpad hand, or the right one
                    uint16_t v    = scroll_speed[hand];
                    value_data[0] = v & 0xFF;
                    value_data[1] = v >> 8;
                    break;
                }
                case id_pad_dead_zone:
                case id_pad_tap_ms:
                case id_pad_scroll_start: {
                    uint16_t v = *value_id == id_pad_dead_zone ? sval_pad_dead_zone(pad_tuning) : *value_id == id_pad_tap_ms ? sval_pad_tap_time_ms(pad_tuning) : sval_pad_scroll_start(pad_tuning);
                    if (*value_id == id_pad_scroll_start && v == 0) v = sval_pad_scroll_build_mm100();
                    value_data[0] = v & 0xFF;
                    value_data[1] = v >> 8;
                    break;
                }
                default:
                    // Layer colors: id 32-47
                    if (*value_id >= id_layer0_color && *value_id < id_layer0_color + 16) {
                        uint8_t layer = *value_id - id_layer0_color;
                        value_data[0] = global_saved_values.layer_colors[layer].hue;
                        value_data[1] = global_saved_values.layer_colors[layer].sat;
                    }
                    break;
            }
            break;

        case id_custom_save:
            write_eeprom_kb();
            break;
    }
}
#endif // VIA_ENABLE
