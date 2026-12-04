// Copyright 2025 Ira Cooper <ira@wakeful.net>
// SPDX-License-Identifier: GPL-2.0-or-later

#include "sval.h"
#include "client_wrapper.h"
#include "quantum.h"
#include "via.h"
#include "dynamic_keymap.h"
#include "raw_hid.h"
#include "eeprom.h"
#include <string.h>
#include "print.h"
#include "layout_stamp.h"
#include "send_string.h"
#include "wait.h"
#ifdef EEPROM_WEAR_LEVELING
#    include "wear_leveling.h"
#endif

ASSERT_COMMUNITY_MODULES_MIN_API_VERSION(1, 0, 0);

// Magic position for keycode execution
#define SVAL_MATRIX_MAGIC 240

// Global for keycode override during tap dance execution
uint16_t g_sval_magic_keycode_override;

// Label System v2: Fixed SVAL_LABEL_SIZE-byte UTF-8 storage arrays
char sval_td_labels[SVAL_TAP_DANCE_ENTRIES][SVAL_LABEL_SIZE];
char sval_macro_labels[DYNAMIC_KEYMAP_MACRO_COUNT][SVAL_LABEL_SIZE];
char sval_layer_labels[DYNAMIC_KEYMAP_LAYER_COUNT][SVAL_LABEL_SIZE];
#ifdef SVAL_COMBO_LABELS
static void sval_combo_labels_init(void);
static void sval_combo_labels_reset(void);
#endif

// Internal EEPROM access functions - uses eeconfig_kb_datablock
static void sval_read_eeprom(uint16_t offset, void *buf, uint16_t size) {
    eeconfig_read_kb_datablock(buf, offset, size);
}

static void sval_write_eeprom(uint16_t offset, const void *buf, uint16_t size) {
    eeconfig_update_kb_datablock(buf, offset, size);
}

// Vial macro extension codes for 16-bit keycodes
#define VIAL_MACRO_EXT_TAP 5
#define VIAL_MACRO_EXT_DOWN 6
#define VIAL_MACRO_EXT_UP 7

static uint16_t decode_keycode(uint16_t kc) {
    // Map 0xFF01 => 0x0100; 0xFF02 => 0x0200, etc.
    if (kc > 0xFF00) return (kc & 0xFF) << 8;
    return kc;
}

// Bump only when the meaning of stored bytes changes without any offset, count
// or entry size changing, e.g. a field inside an entry is reinterpreted.
#ifndef SVAL_DATA_SCHEMA
#    define SVAL_DATA_SCHEMA 0
#endif

// Magic header for EEPROM validation: a layout stamp over every offset and entry
// size in the Sval data block, so the block resets exactly when it would
// otherwise be misread. It used to be the build timestamp to the second, which
// reset every combo, tap dance, override, leader, label and QMK setting on every
// firmware update, even a rebuild of identical source.
//
// The first two bytes are fixed and are not valid BCD, so an old timestamp magic
// can never be mistaken for a stamp.
static void sval_get_magic(uint8_t *magic) {
    const uint32_t values[] = {
        SVAL_TAP_DANCE_ENTRIES, sizeof(sval_tap_dance_entry_t), SVAL_COMBO_ENTRIES, sizeof(sval_combo_entry_t), SVAL_KEY_OVERRIDE_ENTRIES, sizeof(sval_key_override_entry_t), SVAL_ALT_REPEAT_KEY_ENTRIES, sizeof(sval_alt_repeat_key_entry_t), SVAL_LEADER_ENTRIES, sizeof(sval_leader_entry_t), SVAL_MAGIC_OFFSET, SVAL_QMK_SETTINGS_SIZE, SVAL_FRAGMENT_SIZE, SVAL_LABEL_SIZE, DYNAMIC_KEYMAP_MACRO_COUNT, DYNAMIC_KEYMAP_LAYER_COUNT, SVAL_EEPROM_SIZE, SVAL_DATA_SCHEMA,
    };
    uint32_t stamp = layout_stamp(values, sizeof(values) / sizeof(values[0]));
    magic[0]       = 0xA5;
    magic[1]       = 0x5A;
    magic[2]       = (stamp >> 24) & 0xFF;
    magic[3]       = (stamp >> 16) & 0xFF;
    magic[4]       = (stamp >> 8) & 0xFF;
    magic[5]       = stamp & 0xFF;
}

static bool sval_eeprom_is_valid(void) {
    uint8_t stored[SVAL_MAGIC_SIZE];
    uint8_t expected[SVAL_MAGIC_SIZE];
    sval_read_eeprom(SVAL_MAGIC_OFFSET, stored, SVAL_MAGIC_SIZE);
    sval_get_magic(expected);
    return memcmp(stored, expected, SVAL_MAGIC_SIZE) == 0;
}

static void sval_eeprom_set_valid(void) {
    uint8_t magic[SVAL_MAGIC_SIZE];
    sval_get_magic(magic);
    sval_write_eeprom(SVAL_MAGIC_OFFSET, magic, SVAL_MAGIC_SIZE);
}

// Mark the stored Sval data block invalid, so sval_init() resets it to defaults.
// Called from the keyboard's via_keycodes_reset_kb() during via_init(), before
// sval_init() loads the tables, when the stored keycodes were written under a
// different keycode numbering.
void sval_eeprom_invalidate(void) {
    uint8_t zero[SVAL_MAGIC_SIZE] = {0};
    sval_write_eeprom(SVAL_MAGIC_OFFSET, zero, SVAL_MAGIC_SIZE);
}

// Keyboard-level storage flags for GET_INFO byte 18, and their acknowledgement.
__attribute__((weak)) uint8_t sval_storage_flags_kb(void) {
    return 0;
}
__attribute__((weak)) void sval_storage_reset_clear_kb(void) {}

bool sval_storage_was_reset(void) {
    uint8_t reset = 0;
    sval_read_eeprom(SVAL_STORAGE_RESET_OFFSET, &reset, SVAL_STORAGE_RESET_SIZE);
    return reset != 0;
}

bool sval_storage_write_failed(void) {
#ifdef EEPROM_WEAR_LEVELING
    return wear_leveling_write_failed();
#else
    return false;
#endif
}

// Reset all Sval data and the QMK settings to defaults, then mark the block
// valid. sval_reset() zeroes the magic with the rest of the block, so without
// the last step the next boot would reset everything written after this.
static void sval_reset_storage(void) {
    sval_reset();
    sval_qmk_settings_reset();
    sval_eeprom_set_valid();
}

void sval_init(void) {
    // Initialize client wrapper for multi-client support
    client_wrapper_init();

    // Check if EEPROM data is valid (matches current firmware version)
    if (!sval_eeprom_is_valid()) {
        sval_reset_storage();
    }
#ifdef SVAL_COMBO_LABELS
    // First boot with combo names: start the region empty (keeps everything else).
    sval_combo_labels_init();
#endif

#ifdef EEPROM_WEAR_LEVELING
    // Remember an unreadable store until the host has told the user to reload their layout.
    if (wear_leveling_data_lost()) {
        uint8_t reset = 1;
        sval_write_eeprom(SVAL_STORAGE_RESET_OFFSET, &reset, SVAL_STORAGE_RESET_SIZE);
    }
#endif

    sval_reload_tap_dance();
    sval_reload_combo();
    sval_reload_key_override();
    sval_reload_alt_repeat_key();
    sval_reload_leader();
    sval_reload_labels();
    sval_qmk_settings_init();
}

// Weak keyboard post-init hook
__attribute__((weak)) void keyboard_post_init_core_kb(void) {}

// Module hook for post-init (named after directory: svalboard/core)
void keyboard_post_init_core(void) {
    keyboard_post_init_core_kb();
    sval_init();
}

// Get feature flags based on what's enabled
uint8_t sval_get_feature_flags(void) {
    uint8_t flags = sval_flag_default_layer_state;
#ifdef CAPS_WORD_ENABLE
    flags |= sval_flag_caps_word;
#endif
#ifdef LAYER_LOCK_ENABLE
    flags |= sval_flag_layer_lock;
#endif
#ifdef ONESHOT_ENABLE
    flags |= sval_flag_oneshot;
#endif
#ifdef SVAL_LEADER_ENABLE
    flags |= sval_flag_leader;
#endif
    flags |= sval_flag_context_layer;
    return flags;
}

uint8_t sval_get_feature_flags2(void) {
    uint8_t flags = sval_flag2_default_layer_set | sval_flag2_pointing_hardware | sval_flag2_modifier_state;
#ifdef POINTING_DEVICE_ENABLE
    flags |= sval_flag2_pointing_motion;
#endif
#ifdef SVAL_NATIVE_PTP
    flags |= sval_flag2_pointing_contacts;
#endif
#ifdef SVAL_EITHER_HAND
    flags |= sval_flag2_side;
#endif
#ifdef SVAL_COMBO_LABELS
    flags |= sval_flag2_combo_labels;
#endif
    return flags;
}

// Storage functions - Tap Dance
int sval_get_tap_dance(uint16_t index, sval_tap_dance_entry_t *entry) {
    if (index >= SVAL_TAP_DANCE_ENTRIES) return -1;
    sval_read_eeprom(SVAL_TAP_DANCE_OFFSET + index * sizeof(sval_tap_dance_entry_t), entry, sizeof(sval_tap_dance_entry_t));
    return 0;
}

int sval_set_tap_dance(uint16_t index, const sval_tap_dance_entry_t *entry) {
    if (index >= SVAL_TAP_DANCE_ENTRIES) return -1;
    sval_write_eeprom(SVAL_TAP_DANCE_OFFSET + index * sizeof(sval_tap_dance_entry_t), entry, sizeof(sval_tap_dance_entry_t));
    return 0;
}

// Storage functions - Combo
int sval_get_combo(uint16_t index, sval_combo_entry_t *entry) {
    if (index >= SVAL_COMBO_ENTRIES) return -1;
    sval_read_eeprom(SVAL_COMBO_OFFSET + index * sizeof(sval_combo_entry_t), entry, sizeof(sval_combo_entry_t));
    return 0;
}

int sval_set_combo(uint16_t index, const sval_combo_entry_t *entry) {
    if (index >= SVAL_COMBO_ENTRIES) return -1;
    sval_write_eeprom(SVAL_COMBO_OFFSET + index * sizeof(sval_combo_entry_t), entry, sizeof(sval_combo_entry_t));
    return 0;
}

// Storage functions - Key Override
int sval_get_key_override(uint16_t index, sval_key_override_entry_t *entry) {
    if (index >= SVAL_KEY_OVERRIDE_ENTRIES) return -1;
    sval_read_eeprom(SVAL_KEY_OVERRIDE_OFFSET + index * sizeof(sval_key_override_entry_t), entry, sizeof(sval_key_override_entry_t));
    return 0;
}

int sval_set_key_override(uint16_t index, const sval_key_override_entry_t *entry) {
    if (index >= SVAL_KEY_OVERRIDE_ENTRIES) return -1;
    sval_write_eeprom(SVAL_KEY_OVERRIDE_OFFSET + index * sizeof(sval_key_override_entry_t), entry, sizeof(sval_key_override_entry_t));
    return 0;
}

// Storage functions - Alt Repeat Key
int sval_get_alt_repeat_key(uint16_t index, sval_alt_repeat_key_entry_t *entry) {
    if (index >= SVAL_ALT_REPEAT_KEY_ENTRIES) return -1;
    sval_read_eeprom(SVAL_ALT_REPEAT_KEY_OFFSET + index * sizeof(sval_alt_repeat_key_entry_t), entry, sizeof(sval_alt_repeat_key_entry_t));
    return 0;
}

int sval_set_alt_repeat_key(uint16_t index, const sval_alt_repeat_key_entry_t *entry) {
    if (index >= SVAL_ALT_REPEAT_KEY_ENTRIES) return -1;
    sval_write_eeprom(SVAL_ALT_REPEAT_KEY_OFFSET + index * sizeof(sval_alt_repeat_key_entry_t), entry, sizeof(sval_alt_repeat_key_entry_t));
    return 0;
}

// Storage functions - Leader
int sval_get_leader(uint16_t index, sval_leader_entry_t *entry) {
    if (index >= SVAL_LEADER_ENTRIES) return -1;
    sval_read_eeprom(SVAL_LEADER_OFFSET + index * sizeof(sval_leader_entry_t), entry, sizeof(sval_leader_entry_t));
    return 0;
}

int sval_set_leader(uint16_t index, const sval_leader_entry_t *entry) {
    if (index >= SVAL_LEADER_ENTRIES) return -1;
    sval_write_eeprom(SVAL_LEADER_OFFSET + index * sizeof(sval_leader_entry_t), entry, sizeof(sval_leader_entry_t));
    return 0;
}

// Storage functions - Labels (v2: fixed SVAL_LABEL_SIZE-byte arrays)

// Helper: Get pointer to label array and count for a given type
static char *sval_get_label_array(uint8_t label_type, uint16_t *count, uint16_t *eeprom_offset) {
    switch (label_type) {
        case sval_label_type_layer:
            *count         = DYNAMIC_KEYMAP_LAYER_COUNT;
            *eeprom_offset = SVAL_LAYER_LABEL_OFFSET;
            return (char *)sval_layer_labels;
        case sval_label_type_tap_dance:
            *count         = SVAL_TAP_DANCE_ENTRIES;
            *eeprom_offset = SVAL_TD_LABEL_OFFSET;
            return (char *)sval_td_labels;
        case sval_label_type_macro:
            *count         = DYNAMIC_KEYMAP_MACRO_COUNT;
            *eeprom_offset = SVAL_MACRO_LABEL_OFFSET;
            return (char *)sval_macro_labels;
        default:
            *count         = 0;
            *eeprom_offset = 0;
            return NULL;
    }
}

#ifdef SVAL_COMBO_LABELS
// Combo names region (post_config.h): an 8-byte header, then one label per combo.
// The header names the region and its combo count; any other header (a board
// that never had the region, whose bytes were the unused end of the macro
// buffer) means "no names yet", and the region is cleared once.
#    define SVAL_COMBO_LABEL_MAGIC "SVCL"
#    define SVAL_COMBO_LABEL_VERSION 1
#    define SVAL_COMBO_LABEL_DATA_ADDR (SVAL_COMBO_LABEL_REGION_ADDR + SVAL_COMBO_LABEL_HEADER_SIZE)
_Static_assert(SVAL_COMBO_LABEL_REGION_ADDR > SVAL_EEPROM_SIZE, "combo names must not overlap the Sval data block");

static void sval_combo_label_header(uint8_t header[SVAL_COMBO_LABEL_HEADER_SIZE]) {
    memcpy(header, SVAL_COMBO_LABEL_MAGIC, 4);
    header[4] = SVAL_COMBO_LABEL_VERSION;
    header[5] = SVAL_COMBO_ENTRIES & 0xFF;
    header[6] = (SVAL_COMBO_ENTRIES >> 8) & 0xFF;
    header[7] = 0;
}

// Clear every combo name and write the header.
static void sval_combo_labels_reset(void) {
    uint8_t zero[16] = {0};
    for (uint32_t i = 0; i < SVAL_COMBO_ENTRIES * SVAL_LABEL_SIZE; i += sizeof(zero)) {
        eeprom_update_block(zero, (void *)(uintptr_t)(SVAL_COMBO_LABEL_DATA_ADDR + i), sizeof(zero));
    }
    uint8_t header[SVAL_COMBO_LABEL_HEADER_SIZE];
    sval_combo_label_header(header);
    eeprom_update_block(header, (void *)(uintptr_t)SVAL_COMBO_LABEL_REGION_ADDR, sizeof(header));
}

static void sval_combo_labels_init(void) {
    uint8_t stored[SVAL_COMBO_LABEL_HEADER_SIZE], expected[SVAL_COMBO_LABEL_HEADER_SIZE];
    eeprom_read_block(stored, (const void *)(uintptr_t)SVAL_COMBO_LABEL_REGION_ADDR, sizeof(stored));
    sval_combo_label_header(expected);
    if (memcmp(stored, expected, sizeof(stored)) != 0) sval_combo_labels_reset();
}
#endif

// Combo names are not cached in RAM: the wear-leveling store already keeps the
// whole logical EEPROM in RAM, so reading one is a copy from that cache.
// How many labels a type has; false for an unknown type.
static bool sval_label_count(uint8_t label_type, uint16_t *count) {
#ifdef SVAL_COMBO_LABELS
    if (label_type == sval_label_type_combo) {
        *count = SVAL_COMBO_ENTRIES;
        return true;
    }
#endif
    uint16_t eeprom_offset;
    return sval_get_label_array(label_type, count, &eeprom_offset) != NULL;
}

// Copy one label slot (SVAL_LABEL_SIZE bytes) into out. The caller checks the index.
static void sval_read_label(uint8_t label_type, uint16_t index, char *out) {
#ifdef SVAL_COMBO_LABELS
    if (label_type == sval_label_type_combo) {
        eeprom_read_block(out, (const void *)(uintptr_t)(SVAL_COMBO_LABEL_DATA_ADDR + (uint32_t)index * SVAL_LABEL_SIZE), SVAL_LABEL_SIZE);
        return;
    }
#endif
    uint16_t count, eeprom_offset;
    char    *labels = sval_get_label_array(label_type, &count, &eeprom_offset);
    memcpy(out, labels + (index * SVAL_LABEL_SIZE), SVAL_LABEL_SIZE);
}

// Helper: Check if label is empty (all bytes are 0x00)
static bool sval_label_is_empty(const char *label) {
    for (uint8_t i = 0; i < SVAL_LABEL_SIZE; i++) {
        if (label[i] != 0x00) return false;
    }
    return true;
}

uint8_t sval_get_label(uint8_t label_type, uint16_t index, char *buffer, uint8_t buffer_size) {
    if (!buffer || buffer_size == 0) return 0;

    uint16_t count;
    if (!sval_label_count(label_type, &count) || index >= count) {
        buffer[0] = '\0';
        return 0;
    }

    // Copy the label slot (exactly SVAL_LABEL_SIZE bytes)
    char label[SVAL_LABEL_SIZE];
    sval_read_label(label_type, index, label);

    // Find actual length (excluding trailing nulls)
    uint8_t len = 0;
    for (uint8_t i = 0; i < SVAL_LABEL_SIZE; i++) {
        if (label[i] != 0x00) {
            len = i + 1;
        }
    }

    // Copy to buffer (truncate if needed)
    if (len > buffer_size) len = buffer_size;
    if (len > 0) {
        memcpy(buffer, label, len);
    }
    if (len < buffer_size) {
        buffer[len] = '\0';
    }

    return len;
}

int sval_set_label(uint8_t label_type, uint16_t index, const char *string, uint8_t length) {
    if (!string) return -1;

    // Truncate to SVAL_LABEL_SIZE bytes max
    if (length > SVAL_LABEL_SIZE) length = SVAL_LABEL_SIZE;

#ifdef SVAL_COMBO_LABELS
    if (label_type == sval_label_type_combo) {
        if (index >= SVAL_COMBO_ENTRIES) return -1;
        char label[SVAL_LABEL_SIZE] = {0};
        memcpy(label, string, length);
        eeprom_update_block(label, (void *)(uintptr_t)(SVAL_COMBO_LABEL_DATA_ADDR + (uint32_t)index * SVAL_LABEL_SIZE), SVAL_LABEL_SIZE);
        return 0;
    }
#endif

    uint16_t count;
    uint16_t eeprom_offset;
    char    *labels = sval_get_label_array(label_type, &count, &eeprom_offset);

    if (!labels || index >= count) return -1;

    // Get pointer to label slot
    char *label = labels + (index * SVAL_LABEL_SIZE);

    // Copy label data and null-pad remainder
    memcpy(label, string, length);
    if (length < SVAL_LABEL_SIZE) {
        memset(label + length, 0x00, SVAL_LABEL_SIZE - length);
    }

    // Write to EEPROM
    sval_write_eeprom(eeprom_offset + (index * SVAL_LABEL_SIZE), label, SVAL_LABEL_SIZE);

    return 0;
}

int sval_clear_label(uint8_t label_type, uint16_t index) {
#ifdef SVAL_COMBO_LABELS
    if (label_type == sval_label_type_combo) return sval_set_label(label_type, index, "", 0);
#endif

    uint16_t count;
    uint16_t eeprom_offset;
    char    *labels = sval_get_label_array(label_type, &count, &eeprom_offset);

    if (!labels || index >= count) return -1;

    // Get pointer to label slot and clear it
    char *label = labels + (index * SVAL_LABEL_SIZE);
    memset(label, 0x00, SVAL_LABEL_SIZE);

    // Write to EEPROM
    sval_write_eeprom(eeprom_offset + (index * SVAL_LABEL_SIZE), label, SVAL_LABEL_SIZE);

    return 0;
}

// Reload all label arrays from EEPROM into RAM
void sval_reload_labels(void) {
    // Load layer labels
    sval_read_eeprom(SVAL_LAYER_LABEL_OFFSET, sval_layer_labels, DYNAMIC_KEYMAP_LAYER_COUNT * SVAL_LABEL_SIZE);

    // Load tap dance labels
    sval_read_eeprom(SVAL_TD_LABEL_OFFSET, sval_td_labels, SVAL_TAP_DANCE_ENTRIES * SVAL_LABEL_SIZE);

    // Load macro labels
    sval_read_eeprom(SVAL_MACRO_LABEL_OFFSET, sval_macro_labels, DYNAMIC_KEYMAP_MACRO_COUNT * SVAL_LABEL_SIZE);
}

void sval_save(void) {
    // Data is written directly to EEPROM, nothing additional to flush
}

void sval_reset(void) {
    // Zero out all EEPROM storage
    uint8_t zero[16] = {0};
    for (uint16_t i = 0; i < SVAL_EEPROM_SIZE; i += sizeof(zero)) {
        uint16_t chunk = sizeof(zero);
        if (i + chunk > SVAL_EEPROM_SIZE) {
            chunk = SVAL_EEPROM_SIZE - i;
        }
        sval_write_eeprom(i, zero, chunk);
    }
    // Every tap dance slot starts with a usable term instead of 0.
    for (uint16_t i = 0; i < SVAL_TAP_DANCE_ENTRIES; i++) {
        sval_tap_dance_entry_t td = {.custom_tapping_term = SVAL_TAP_DANCE_DEFAULT_TERM};
        sval_set_tap_dance(i, &td);
    }
#ifdef SVAL_COMBO_LABELS
    // Combo names are stored outside the block above; a reset clears them too.
    sval_combo_labels_reset();
#endif
    // Reset VIA dynamic keymap and macros
    dynamic_keymap_reset();
    dynamic_keymap_macro_reset();
    sval_reload_tap_dance();
    sval_reload_combo();
    sval_reload_key_override();
    sval_reload_alt_repeat_key();
    sval_reload_leader();
}

// Keycode execution helpers
void sval_keycode_down(uint16_t keycode) {
    g_sval_magic_keycode_override = keycode;

    if (keycode <= QK_MODS_MAX) {
        register_code16(keycode);
    } else {
        action_exec((keyevent_t){.type = KEY_EVENT, .key = (keypos_t){.row = SVAL_MATRIX_MAGIC, .col = SVAL_MATRIX_MAGIC}, .pressed = 1, .time = (timer_read() | 1)});
    }
}

void sval_keycode_up(uint16_t keycode) {
    g_sval_magic_keycode_override = keycode;

    if (keycode <= QK_MODS_MAX) {
        unregister_code16(keycode);
    } else {
        action_exec((keyevent_t){.type = KEY_EVENT, .key = (keypos_t){.row = SVAL_MATRIX_MAGIC, .col = SVAL_MATRIX_MAGIC}, .pressed = 0, .time = (timer_read() | 1)});
    }
}

void sval_keycode_tap(uint16_t keycode) {
    sval_keycode_down(keycode);
    wait_ms(get_tap_code_delay());
    sval_keycode_up(keycode);
}

// 0xDF Protocol handler
// This function should be called from via_command_kb() in the keyboard code
bool sval_handle_command(uint8_t *data, uint8_t length) {
    // data[0] = 0xDF (SVAL_PREFIX) - already verified by caller
    // data[1] = command_id
    // data[2...] = payload

    uint8_t command_id = data[1];

    if (command_id >= sval_cmd_context_layer_set && command_id <= sval_cmd_context_layer_clear) {
        return sval_context_layer_command(data, length);
    }
    switch (command_id) {
        case sval_cmd_get_info: {
            // Response: [0xDF] [0x00] [ver0-3] [uid0-7] [flags] [kc major] [kc minor] [kc patch] [storage reset]
            // Entry counts are now in sval.json (parsed from keyboard definition)
            uint8_t uid[] = SVAL_KEYBOARD_UID;
            data[2]       = SVAL_PROTOCOL_VERSION & 0xFF;
            data[3]       = (SVAL_PROTOCOL_VERSION >> 8) & 0xFF;
            data[4]       = (SVAL_PROTOCOL_VERSION >> 16) & 0xFF;
            data[5]       = (SVAL_PROTOCOL_VERSION >> 24) & 0xFF;
            memcpy(&data[6], uid, 8);
            data[14] = sval_get_feature_flags();
            // The QMK keycode numbering this firmware uses, so a host can number
            // keycodes the way the board does. Older firmware leaves these zero.
            data[15] = QMK_KEYCODES_VERSION_MAJOR;
            data[16] = QMK_KEYCODES_VERSION_MINOR;
            data[17] = QMK_KEYCODES_VERSION_PATCH;
            // Bit 0: settings were reset because storage could not be read; the
            // host should ask the user to reload their layout, then send 0x2A.
            // Bit 1: since this boot, a change could not be saved to flash; the
            // board shows it but will lose it on restart. Clears on restart only.
            // Bit 2: settings were reset to this build's defaults because a
            // different firmware build was installed; cleared by 0x2A.
            data[18] = (sval_storage_was_reset() ? 1 : 0) | (sval_storage_write_failed() ? 2 : 0) | sval_storage_flags_kb();
            data[19] = sval_get_feature_flags2();
            if (length > 20) data[20] = sval_get_feature_flags3_kb();
            if (length > 21) data[21] = sval_get_feature_flags4_kb();
            if (length > 22) data[22] = sval_get_feature_flags5_kb();
            break;
        }

        case sval_cmd_storage_reset_clear: {
            // Request: [0xDF] [0x2A]
            // Response: [0xDF] [0x2A]
            uint8_t reset = 0;
            sval_write_eeprom(SVAL_STORAGE_RESET_OFFSET, &reset, SVAL_STORAGE_RESET_SIZE);
            sval_storage_reset_clear_kb();
            break;
        }

        case sval_cmd_tap_dance_get: {
            // Request:  [0xDF] [0x01] [index lo] [index hi]
            // Response: [0xDF] [0x01] [index lo] [index hi] [10 bytes entry]
            uint16_t               idx   = data[2] | (data[3] << 8);
            sval_tap_dance_entry_t entry = {0};
            sval_get_tap_dance(idx, &entry);
            memcpy(&data[4], &entry, sizeof(entry));
            break;
        }

        case sval_cmd_tap_dance_set: {
            // Request: [0xDF] [0x02] [index lo] [index hi] [10 bytes entry]
            // Response: [0xDF] [0x02] [status]
            if (length < 14) {
                data[1] = sval_cmd_error;
                return false;
            }
            uint16_t               idx = data[2] | (data[3] << 8);
            sval_tap_dance_entry_t entry;
            memcpy(&entry, &data[4], sizeof(entry));
            data[2] = sval_set_tap_dance(idx, &entry) == 0 ? 0 : 1;
            sval_reload_tap_dance();
            break;
        }

        case sval_cmd_combo_get: {
            // Request:  [0xDF] [0x03] [index lo] [index hi]
            // Response: [0xDF] [0x03] [index lo] [index hi] [12 bytes entry]
            uint16_t           idx   = data[2] | (data[3] << 8);
            sval_combo_entry_t entry = {0};
            sval_get_combo(idx, &entry);
            memcpy(&data[4], &entry, sizeof(entry));
            break;
        }

        case sval_cmd_combo_set: {
            // Request: [0xDF] [0x04] [index lo] [index hi] [12 bytes entry]
            // Response: [0xDF] [0x04] [status]
            if (length < 16) {
                data[1] = sval_cmd_error;
                return false;
            }
            uint16_t           idx = data[2] | (data[3] << 8);
            sval_combo_entry_t entry;
            memcpy(&entry, &data[4], sizeof(entry));
            data[2] = sval_set_combo(idx, &entry) == 0 ? 0 : 1;
            sval_reload_combo();
            break;
        }

        case sval_cmd_key_override_get: {
            // Request:  [0xDF] [0x05] [index lo] [index hi]
            // Response: [0xDF] [0x05] [index lo] [index hi] [12 bytes entry]
            uint16_t                  idx   = data[2] | (data[3] << 8);
            sval_key_override_entry_t entry = {0};
            sval_get_key_override(idx, &entry);
            memcpy(&data[4], &entry, sizeof(entry));
            break;
        }

        case sval_cmd_key_override_set: {
            // Request: [0xDF] [0x06] [index lo] [index hi] [12 bytes entry]
            // Response: [0xDF] [0x06] [status]
            if (length < 16) {
                data[1] = sval_cmd_error;
                return false;
            }
            uint16_t                  idx = data[2] | (data[3] << 8);
            sval_key_override_entry_t entry;
            memcpy(&entry, &data[4], sizeof(entry));
            data[2] = sval_set_key_override(idx, &entry) == 0 ? 0 : 1;
            sval_reload_key_override();
            break;
        }

        case sval_cmd_alt_repeat_key_get: {
            // Request:  [0xDF] [0x07] [index lo] [index hi]
            // Response: [0xDF] [0x07] [index lo] [index hi] [6 bytes entry]
            uint16_t                    idx   = data[2] | (data[3] << 8);
            sval_alt_repeat_key_entry_t entry = {0};
            sval_get_alt_repeat_key(idx, &entry);
            memcpy(&data[4], &entry, sizeof(entry));
            break;
        }

        case sval_cmd_alt_repeat_key_set: {
            // Request: [0xDF] [0x08] [index lo] [index hi] [6 bytes entry]
            // Response: [0xDF] [0x08] [status]
            if (length < 10) {
                data[1] = sval_cmd_error;
                return false;
            }
            uint16_t                    idx = data[2] | (data[3] << 8);
            sval_alt_repeat_key_entry_t entry;
            memcpy(&entry, &data[4], sizeof(entry));
            data[2] = sval_set_alt_repeat_key(idx, &entry) == 0 ? 0 : 1;
            sval_reload_alt_repeat_key();
            break;
        }

        case sval_cmd_one_shot_get: {
            // Request: [0xDF] [0x09]
            // Response: [0xDF] [0x09] [timeout_lo] [timeout_hi] [tap_toggle]
            // The same values as QMK settings 6 (timeout) and 5 (tap toggle).
            uint16_t timeout = get_oneshot_timeout();
            data[2]          = timeout & 0xFF;
            data[3]          = (timeout >> 8) & 0xFF;
            data[4]          = get_oneshot_tap_toggle();
            break;
        }

        case sval_cmd_one_shot_set: {
            // Request: [0xDF] [0x0A] [timeout_lo] [timeout_hi] [tap_toggle]
            // Response: [0xDF] [0x0A]
            sval_qmk_settings_set_one_shot(data[2] | (data[3] << 8), data[4]);
            break;
        }

        case sval_cmd_save: {
            // Request: [0xDF] [0x0B]
            // Response: [0xDF] [0x0B]
            sval_save();
            break;
        }

        case sval_cmd_reset: {
            // Request: [0xDF] [0x0C]
            // Response: [0xDF] [0x0C]
            // The same reset as a first boot, so it lasts past the next one, and
            // the labels in RAM match the cleared storage.
            sval_reset_storage();
            sval_reload_labels();
            break;
        }

        case sval_cmd_definition_size: {
            // Request: [0xDF] [0x0D]
            // Response: [0xDF] [0x0D] [size0] [size1] [size2] [size3]
            uint32_t size = sval_get_definition_size();
            data[2]       = size & 0xFF;
            data[3]       = (size >> 8) & 0xFF;
            data[4]       = (size >> 16) & 0xFF;
            data[5]       = (size >> 24) & 0xFF;
            break;
        }

        case sval_cmd_definition_chunk: {
            // Request: [0xDF] [0x0E] [offset_lo] [offset_hi] [size]
            // Response: [0xDF] [0x0E] [offset_lo] [offset_hi] [actual_size] [data...]
            uint16_t offset         = data[2] | (data[3] << 8);
            uint8_t  requested_size = data[4];

            // Clamp to maximum chunk size
            if (requested_size == 0 || requested_size > SVAL_DEFINITION_CHUNK_SIZE) {
                requested_size = SVAL_DEFINITION_CHUNK_SIZE;
            }

            // Validate offset to prevent overflow
            uint32_t definition_size = sval_get_definition_size();
            if (offset >= definition_size) {
                data[4] = 0;
                break;
            }

            uint8_t actual_size = sval_get_definition_chunk(offset, &data[5], requested_size);
            data[4]             = actual_size;
            break;
        }

        case sval_cmd_qmk_settings_query: {
            // Request: [0xDF] [0x10] [qsid_lo] [qsid_hi]
            // Response: [0xDF] [0x10] [qsid1_lo] [qsid1_hi] [qsid2_lo] ... [0xFF] [0xFF]
            uint16_t qsid_gt = data[2] | (data[3] << 8);
            sval_qmk_settings_query(qsid_gt, &data[2], length - 2);
            break;
        }

        case sval_cmd_qmk_settings_get: {
            // Request: [0xDF] [0x11] [qsid_lo] [qsid_hi]
            // Response: [0xDF] [0x11] [status] [value bytes...]
            uint16_t qsid = data[2] | (data[3] << 8);
            data[2]       = sval_qmk_settings_get(qsid, &data[3], length - 3);
            break;
        }

        case sval_cmd_qmk_settings_set: {
            // Request: [0xDF] [0x12] [qsid_lo] [qsid_hi] [value bytes...]
            // Response: [0xDF] [0x12] [status]
            uint16_t qsid = data[2] | (data[3] << 8);
            data[2]       = sval_qmk_settings_set(qsid, &data[4], length - 4);
            break;
        }

        case sval_cmd_qmk_settings_reset: {
            // Request: [0xDF] [0x13]
            // Response: [0xDF] [0x13]
            sval_qmk_settings_reset();
            break;
        }

        case sval_cmd_leader_get: {
            // Request:  [0xDF] [0x14] [index lo] [index hi]
            // Response: [0xDF] [0x14] [index lo] [index hi] [14 bytes entry]
            uint16_t            idx   = data[2] | (data[3] << 8);
            sval_leader_entry_t entry = {0};
            sval_get_leader(idx, &entry);
            memcpy(&data[4], &entry, sizeof(entry));
            break;
        }

        case sval_cmd_leader_set: {
            // Request: [0xDF] [0x15] [index lo] [index hi] [14 bytes entry]
            // Response: [0xDF] [0x15] [status]
            if (length < 18) {
                data[1] = sval_cmd_error;
                return false;
            }
            uint16_t            idx = data[2] | (data[3] << 8);
            sval_leader_entry_t entry;
            memcpy(&entry, &data[4], sizeof(entry));
            data[2] = sval_set_leader(idx, &entry) == 0 ? 0 : 1;
            sval_reload_leader();
            break;
        }

        case sval_cmd_layer_state_get: {
            // Request: [0xDF] [0x16]
            // Response: [0xDF] [0x16] [active u32 LE] [default u32 LE] [mods] [status]
            // GET_INFO flag bit 6 advertises the appended default mask. Keep the
            // active mask at its legacy offset for existing Keybard clients.
            // GET_INFO byte 19 bit 2 advertises the modifier bytes: this board's
            // own state, so a host can show shifted legends for it alone.
            if (length < 10) {
                data[1] = sval_cmd_error;
                return false;
            }
            const uint32_t state    = layer_state;
            const uint32_t defaults = default_layer_state;
            data[2]                 = state & 0xFF;
            data[3]                 = (state >> 8) & 0xFF;
            data[4]                 = (state >> 16) & 0xFF;
            data[5]                 = (state >> 24) & 0xFF;
            data[6]                 = defaults & 0xFF;
            data[7]                 = (defaults >> 8) & 0xFF;
            data[8]                 = (defaults >> 16) & 0xFF;
            data[9]                 = (defaults >> 24) & 0xFF;
            if (length >= 12) {
                // HID modifier byte: held mods plus a pending or locked one-shot.
                uint8_t mods = get_mods();
#ifndef NO_ACTION_ONESHOT
                mods |= get_oneshot_mods() | get_oneshot_locked_mods();
#endif
                uint8_t status = host_keyboard_led_state().caps_lock ? sval_status_caps_lock : 0;
#ifdef CAPS_WORD_ENABLE
                if (is_caps_word_on()) status |= sval_status_caps_word;
#endif
                data[10] = mods;
                data[11] = status;
            }
            break;
        }

        case sval_cmd_default_layer_set: {
            // Request:  [0xDF] [0x2B] [layer]
            // Response: [0xDF] [0x2B] [status] 0 = ok, 1 = no such layer
            // Same as pressing PDF(layer): the default layer now and after a restart.
            // Hosts use it when they renumber layers.
            if (length < 3) {
                data[1] = sval_cmd_error;
                return false;
            }
            const uint8_t layer = data[2];
            if (layer >= dynamic_keymap_get_layer_count()) {
                data[2] = 1;
                break;
            }
            set_single_persistent_default_layer(layer);
            data[2] = 0;
            break;
        }

        case sval_cmd_pointing_hardware: {
            // Request:  [0xDF] [0x2C]
            // Response: [0xDF] [0x2C] [format] [report...]
            // format 0: the board has nothing to report. The keyboard defines the
            // report (Svalboard: keyboards/svalboard/docs/protocol.md).
            if (length > 2) {
                memset(&data[2], 0, length - 2);
                sval_pointing_hardware_kb(&data[2], length - 2);
            }
            break;
        }

        case sval_cmd_main_board: {
            // Request:  [0xDF] [0x38]
            // Response: [0xDF] [0x38] [format] [report...]
            // format 0: nothing to report (keyboards/svalboard/docs/protocol.md).
            if (length > 2) {
                memset(&data[2], 0, length - 2);
                sval_main_board_kb(&data[2], length - 2);
            }
            break;
        }

        case sval_cmd_pointing_motion: {
            // Request:  [0xDF] [0x2D]
            // Response: [0xDF] [0x2D] [format] [report...]
            // Read-and-clear. format 0: no data. The keyboard defines the report
            // (Svalboard: keyboards/svalboard/docs/protocol.md).
            // Request [0xDF] [0x2D] [reader] [1]: the touch page instead, which
            // clears no motion counts (sval_flag3_pad_touch). Page 2: every
            // finger on each pad (sval_flag3_pad_fingers), the same way.
            if (length > 2) {
                const uint8_t page = length > 3 ? data[3] : 0;
                memset(&data[2], 0, length - 2);
                if (page == 1)
                    sval_pointing_touch_kb(&data[2], length - 2);
                else if (page == 2)
                    sval_pointing_fingers_kb(&data[2], length - 2);
                else
                    sval_pointing_motion_kb(&data[2], length - 2);
            }
            break;
        }

        case sval_cmd_pointing_sensor: {
            // Request:  [0xDF] [0x39] [op] [hand] [arg lo] [arg hi]
            // Response: [0xDF] [0x39] [reply...] (keyboards/svalboard/docs/protocol.md, "Pointing sensor")
            if (length > 5) sval_pointing_sensor_kb(&data[2], length - 2);
            break;
        }

        case sval_cmd_status_report: {
            // Request:  [0xDF] [0x3F] [page] [arg]
            // Response: [0xDF] [0x3F] [page] [format] [...] (keyboards/svalboard/docs/protocol.md, "Device Status")
            if (length > 3) sval_status_report_kb(&data[2], length - 2);
            break;
        }

        case sval_cmd_app_foreground: {
            // Request:  [0xDF] [0x40] [op] ...
            // Response: [0xDF] [0x40] [op] [status] ... (keyboards/svalboard/docs/protocol.md, "App rules")
            if (length > 3) sval_app_foreground_kb(&data[2], length - 2);
            break;
        }

        case sval_cmd_app_rules: {
            // Request:  [0xDF] [0x41] [op] ...
            // Response: [0xDF] [0x41] [op] [status] ... (keyboards/svalboard/docs/protocol.md, "App rules")
            if (length > 3) sval_app_rules_kb(&data[2], length - 2);
            break;
        }

        case sval_cmd_debug_console: {
            // Request:  [0xDF] [0x3E] [op]
            // Response: [0xDF] [0x3E] [op] [status] [state] (keyboards/svalboard/docs/protocol.md)
            if (length > 4) sval_debug_console_kb(&data[2], length - 2);
            break;
        }

#ifdef SVAL_EITHER_HAND
        case sval_cmd_typing_pause: {
            // Request:  [0xDF] [0x3C] [op]
            // Response: [0xDF] [0x3C] [op] [status] [...] (keyboards/svalboard/docs/protocol.md)
            if (length > 3) sval_typing_pause_kb(&data[2], length - 2);
            break;
        }

        case sval_cmd_flicker_latch: {
            // Request:  [0xDF] [0x3D] [op] [arg]
            // Response: [0xDF] [0x3D] [op] [status] [...] (keyboards/svalboard/docs/protocol.md)
            if (length > 3) sval_flicker_latch_kb(&data[2], length - 2);
            break;
        }

        case sval_cmd_side: {
            // Request:  [0xDF] [0x33] [op] ...
            // Response: [0xDF] [0x33] [op] [status] ... (keyboards/svalboard/docs/protocol.md, "Side")
            if (length > 2) sval_side_command(&data[2], length - 2);
            break;
        }
#endif

        case sval_cmd_pointing_contacts: {
            // Request:  [0xDF] [0x2F]
            // Response: [0xDF] [0x2F] [format] [report...]
            // A snapshot, not read-and-clear: any number of apps can poll it.
            // format 0: no data (keyboards/svalboard/docs/protocol.md).
            if (length > 2) {
                memset(&data[2], 0, length - 2);
                sval_pointing_contacts_kb(&data[2], length - 2);
            }
            break;
        }

        case sval_cmd_layer_state_set: {
            // Request: [0xDF] [0x17] [state0] [state1] [state2] [state3]
            // Response: [0xDF] [0x17]
            uint32_t new_state = data[2] | (data[3] << 8) | (data[4] << 16) | (data[5] << 24);
            layer_state_set(new_state);
            break;
        }

        case sval_cmd_fragment_get_hardware:
            return sval_handle_fragment_get_hardware(data, length);

        case sval_cmd_fragment_get_selections:
            return sval_handle_fragment_get_selections(data, length);

        case sval_cmd_fragment_set_selections:
            return sval_handle_fragment_set_selections(data, length);

        case sval_cmd_table_scan: {
            // TABLE_SCAN (v3): the next entry in use at or after a start index.
            // Request:  [0xDF] [0x21] [table] [start lo] [start hi]
            //   table: 0 tap dance, 1 combo, 2 key override, 3 alt-repeat key, 4 leader
            // Response: [0xDF] [0x21] [table] [found] [index lo] [index hi] [entry...]
            //   found = 0: none in use at or after start. Entries not returned are
            //   unused (all zero). A host reads a table by scanning from index + 1.
            uint8_t  table                              = data[2];
            uint16_t i                                  = data[3] | (data[4] << 8);
            bool     found                              = false;
            uint8_t  entry[sizeof(sval_leader_entry_t)] = {0}; // the largest entry
            for (; !found; i++) {
                memset(entry, 0, sizeof(entry));
                if (table == 0 && i < SVAL_TAP_DANCE_ENTRIES) {
                    sval_tap_dance_entry_t *e = (void *)entry;
                    sval_get_tap_dance(i, e);
                    found = e->on_tap || e->on_hold || e->on_double_tap || e->on_tap_hold;
                } else if (table == 1 && i < SVAL_COMBO_ENTRIES) {
                    sval_combo_entry_t *e = (void *)entry;
                    sval_get_combo(i, e);
                    found = e->input[0] || e->output;
                } else if (table == 2 && i < SVAL_KEY_OVERRIDE_ENTRIES) {
                    sval_key_override_entry_t *e = (void *)entry;
                    sval_get_key_override(i, e);
                    found = e->trigger || e->replacement;
                } else if (table == 3 && i < SVAL_ALT_REPEAT_KEY_ENTRIES) {
                    sval_alt_repeat_key_entry_t *e = (void *)entry;
                    sval_get_alt_repeat_key(i, e);
                    found = e->keycode || e->alt_keycode;
                } else if (table == 4 && i < SVAL_LEADER_ENTRIES) {
                    sval_leader_entry_t *e = (void *)entry;
                    sval_get_leader(i, e);
                    found = e->sequence[0] || e->output;
                } else {
                    break; // past the end of the table (or no such table)
                }
                if (found) break;
            }
            data[3] = found;
            data[4] = i & 0xFF;
            data[5] = i >> 8;
            memcpy(&data[6], entry, found ? sizeof(entry) : 0);
            break;
        }

        case sval_cmd_macro_buffer_size: {
            // Request:  [0xDF] [0x1E]
            // Response: [0xDF] [0x1E] [size u32 LE]
            uint32_t size = dynamic_keymap_macro_get_buffer_size();
            data[2]       = size & 0xFF;
            data[3]       = (size >> 8) & 0xFF;
            data[4]       = (size >> 16) & 0xFF;
            data[5]       = (size >> 24) & 0xFF;
            break;
        }

        case sval_cmd_macro_buffer_get:
        case sval_cmd_macro_buffer_set: {
            // Request:  [0xDF] [0x1F|0x20] [offset u32 LE] [count] [data... (set)]
            // Response: get [0xDF] [0x1F] [offset u32 LE] [count] [data...]
            //               a refused get echoes the offset with count 0
            //           set [0xDF] [0x20] [status] (0 = ok, 1 = out of range)
            if (length < 7) {
                data[1] = sval_cmd_error;
                return false;
            }
            uint32_t offset = data[2] | (data[3] << 8) | ((uint32_t)data[4] << 16) | ((uint32_t)data[5] << 24);
            uint8_t  count  = data[6];
            uint32_t size   = dynamic_keymap_macro_get_buffer_size();
            if (count > length - 7 || offset > size || count > size - offset) {
                if (data[1] == sval_cmd_macro_buffer_get) {
                    data[6] = 0;
                } else {
                    data[2] = 1;
                }
                break;
            }
            if (data[1] == sval_cmd_macro_buffer_get) {
                dynamic_keymap_macro_get_buffer(offset, count, &data[7]);
            } else {
                dynamic_keymap_macro_set_buffer(offset, count, &data[7]);
                data[2] = 0;
            }
            break;
        }

        case sval_cmd_label_get: {
            // LABEL_GET (v2): the next non-empty label at or after a start index.
            // Request:  [0xDF] [0x1B] [type] [start lo] [start hi]
            // Response: [0xDF] [0x1B] [type] [found] [index lo] [index hi] [SVAL_LABEL_SIZE-byte label]
            //   found = 0: no non-empty label at or after start (index = count).
            //   A host scans by asking again from index + 1.
            if (length < 6 + SVAL_LABEL_SIZE) {
                data[1] = sval_cmd_error;
                return false;
            }
            uint8_t  label_type = data[2];
            uint16_t start      = data[3] | (data[4] << 8);
            uint16_t count;
            if (!sval_label_count(label_type, &count)) {
                data[1] = sval_cmd_error;
                return false;
            }
            char     label[SVAL_LABEL_SIZE];
            uint16_t i = start;
            for (; i < count; i++) {
                sval_read_label(label_type, i, label);
                if (!sval_label_is_empty(label)) break;
            }
            data[3] = i < count;
            data[4] = i & 0xFF;
            data[5] = i >> 8;
            memset(&data[6], 0, SVAL_LABEL_SIZE);
            if (i < count) memcpy(&data[6], label, SVAL_LABEL_SIZE);
            break;
        }

        case sval_cmd_label_set: {
            // LABEL_SET (v2)
            // Request: [0xDF] [0x1C] [type] [index lo] [index hi] [SVAL_LABEL_SIZE-byte label]
            // Response: [0xDF] [0x1C] [status]
            if (length < 5 + SVAL_LABEL_SIZE) { // 2 header + 3 params + label bytes
                data[1] = sval_cmd_error;
                return false;
            }

            uint8_t        label_type = data[2];
            uint16_t       index      = data[3] | (data[4] << 8);
            const uint8_t *label      = &data[5];

            // Validate UTF-8 sequences
            // Accept: valid UTF-8 (including multi-byte), 0x00 as null terminator
            // Reject: C0/C1 overlong encodings, F5+ invalid lead bytes,
            //         invalid continuation bytes, control chars 0x01-0x1F (except tab)
            {
                bool    in_null_tail = false;
                uint8_t i            = 0;
                while (i < SVAL_LABEL_SIZE) {
                    uint8_t c = label[i];
                    if (c == 0x00) {
                        // Null byte: everything after must also be null
                        in_null_tail = true;
                        i++;
                        continue;
                    }
                    if (in_null_tail) {
                        // Non-null byte after null — invalid
                        data[2] = 0x03;
                        return true;
                    }
                    if (c >= 0x01 && c <= 0x1F && c != 0x09) {
                        // Control characters (except tab) — reject
                        data[2] = 0x03;
                        return true;
                    }
                    if (c == 0x7F) {
                        // DEL — reject
                        data[2] = 0x03;
                        return true;
                    }
                    if (c <= 0x7F) {
                        // Valid single-byte ASCII (0x20-0x7E, 0x09)
                        i++;
                        continue;
                    }
                    // Multi-byte UTF-8 sequence
                    uint8_t expected_cont = 0;
                    if (c >= 0xC2 && c <= 0xDF) {
                        expected_cont = 1; // 2-byte sequence
                    } else if (c >= 0xE0 && c <= 0xEF) {
                        expected_cont = 2; // 3-byte sequence
                    } else if (c >= 0xF0 && c <= 0xF4) {
                        expected_cont = 3; // 4-byte sequence
                    } else {
                        // Invalid lead byte (0x80-0xC1, 0xF5+)
                        data[2] = 0x03;
                        return true;
                    }
                    // Check continuation bytes exist and are valid (0x80-0xBF)
                    if (i + expected_cont >= SVAL_LABEL_SIZE) {
                        // Truncated sequence — reject
                        data[2] = 0x03;
                        return true;
                    }
                    for (uint8_t j = 1; j <= expected_cont; j++) {
                        uint8_t cb = label[i + j];
                        if (cb < 0x80 || cb > 0xBF) {
                            data[2] = 0x03;
                            return true;
                        }
                    }
                    // Reject overlong 3-byte sequences (E0 80-9F xx)
                    if (c == 0xE0 && label[i + 1] < 0xA0) {
                        data[2] = 0x03;
                        return true;
                    }
                    // Reject surrogates (ED A0-BF xx)
                    if (c == 0xED && label[i + 1] > 0x9F) {
                        data[2] = 0x03;
                        return true;
                    }
                    // Reject overlong 4-byte sequences (F0 80-8F xx xx)
                    if (c == 0xF0 && label[i + 1] < 0x90) {
                        data[2] = 0x03;
                        return true;
                    }
                    // Reject codepoints above U+10FFFF (F4 90+ xx xx)
                    if (c == 0xF4 && label[i + 1] > 0x8F) {
                        data[2] = 0x03;
                        return true;
                    }
                    i += 1 + expected_cont;
                }
            }

            // Attempt to set label
            int result = sval_set_label(label_type, index, (const char *)label, SVAL_LABEL_SIZE);

            // Map result to status code
            if (result == 0) {
                data[2] = 0x00; // Success
            } else {
                // Determine error type by checking parameters
                uint16_t count;
                if (!sval_label_count(label_type, &count)) {
                    data[2] = 0x01; // Invalid type
                } else if (index >= count) {
                    data[2] = 0x02; // Index out of range
                } else {
                    data[2] = 0x01; // Generic error
                }
            }
            break;
        }

        case sval_cmd_label_clear: {
            // LABEL_CLEAR (v2)
            // Request: [0xDF] [0x1D] [type] [index lo] [index hi]
            // Response: [0xDF] [0x1D] [status]
            if (length < 5) {
                data[1] = sval_cmd_error;
                return false;
            }

            uint8_t  label_type = data[2];
            uint16_t index      = data[3] | (data[4] << 8);

            // Attempt to clear label
            int result = sval_clear_label(label_type, index);

            // Map result to status code
            if (result == 0) {
                data[2] = 0x00; // Success
            } else {
                // Determine error type by checking parameters
                uint16_t count;
                if (!sval_label_count(label_type, &count)) {
                    data[2] = 0x01; // Invalid type
                } else if (index >= count) {
                    data[2] = 0x02; // Index out of range
                } else {
                    data[2] = 0x01; // Generic error
                }
            }
            break;
        }

        default:
            // Unknown command - set error response
            data[1] = sval_cmd_error;
            return false;
    }

    return true;
}

__attribute__((weak)) void sval_host_packet_kb(void) {}

__attribute__((weak)) void sval_client_packet_kb(uint32_t client_id) {}

__attribute__((weak)) uint8_t sval_get_feature_flags3_kb(void) {
    return 0;
}

__attribute__((weak)) uint8_t sval_get_feature_flags4_kb(void) {
    return 0;
}

__attribute__((weak)) uint8_t sval_get_feature_flags5_kb(void) {
    return 0;
}

// Without the keyboard's handler: format 0 after the echoed page.
__attribute__((weak)) void sval_status_report_kb(uint8_t *data, uint8_t length) {
    data[1] = 0;
}

// Without the keyboard's handler: status 0xFF after the echoed op.
__attribute__((weak)) void sval_app_foreground_kb(uint8_t *data, uint8_t length) {
    data[1] = 0xFF;
}

__attribute__((weak)) void sval_app_rules_kb(uint8_t *data, uint8_t length) {
    data[1] = 0xFF;
}

__attribute__((weak)) void sval_debug_console_kb(uint8_t *data, uint8_t length) {
    data[1] = 0xFF;
}

// Without the keyboard's handler: status 0xFF after the echoed op.
__attribute__((weak)) void sval_typing_pause_kb(uint8_t *data, uint8_t length) {
    data[1] = 0xFF;
}

__attribute__((weak)) void sval_flicker_latch_kb(uint8_t *data, uint8_t length) {
    data[1] = 0xFF;
}

__attribute__((weak)) void sval_pointing_hardware_kb(uint8_t *out, uint8_t length) {}

__attribute__((weak)) void sval_pointing_motion_kb(uint8_t *out, uint8_t length) {}

__attribute__((weak)) void sval_pointing_sensor_kb(uint8_t *data, uint8_t length) {
    memset(data, 0, length);
}

__attribute__((weak)) void sval_main_board_kb(uint8_t *out, uint8_t length) {}

__attribute__((weak)) void sval_pointing_contacts_kb(uint8_t *out, uint8_t length) {}
__attribute__((weak)) void sval_pointing_touch_kb(uint8_t *out, uint8_t length) {}
__attribute__((weak)) void sval_pointing_fingers_kb(uint8_t *out, uint8_t length) {}

// Override via_command_kb to intercept wrapper and Sval protocol
bool via_command_kb(uint8_t *data, uint8_t length) {
    // Every host packet reaches this hook, including the ones VIA handles below. The live
    // pointer polls (wrapped 0x2D and 0x2F) don't count: a host app showing the pointer polls for as
    // long as it's open, which would keep the board out of deep idle the whole time.
    bool live_poll = length > 6 && data[0] == WRAPPER_PREFIX && data[5] == SVAL_PREFIX && (data[6] == sval_cmd_pointing_motion || data[6] == sval_cmd_pointing_contacts);
    if (!live_poll) sval_host_packet_kb();
    if (length > 4 && data[0] == WRAPPER_PREFIX) sval_client_packet_kb(data[1] | ((uint32_t)data[2] << 8) | ((uint32_t)data[3] << 16) | ((uint32_t)data[4] << 24));
    switch (data[0]) {
        case WRAPPER_PREFIX: // 0xDD - Client ID wrapper
            return client_wrapper_receive(data, length);

        case SVAL_PREFIX: // 0xDF - Legacy Sval - REJECTED (wrapper required)
            return true;  // "Handled" by ignoring

        default:
            return false; // Let VIA handle
    }
}

// Process record hook for Sval features. Community-module hooks are named
// after the module's directory (svalboard/core), not its module_name.
bool process_record_core(uint16_t keycode, keyrecord_t *record) {
    if (
#ifdef SVAL_LEADER_ENABLE
        !process_record_sval_leader(keycode, record) ||
#endif // SVAL_LEADER_ENABLE
        !process_record_sval_tap_dance(keycode, record)) {
        return false;
    }
    if (keycode >= SVAL_MACRO_HIGH_BASE && keycode <= SVAL_MACRO_HIGH_MAX) {
        if (record->event.pressed) dynamic_keymap_macro_send(128 + (keycode - SVAL_MACRO_HIGH_BASE));
        return false;
    }
    return true;
}

void housekeeping_task_core(void) {
#ifdef SVAL_LEADER_ENABLE
    housekeeping_task_sval_leader();
#endif // SVAL_LEADER_ENABLE
}

// Override keymap_key_to_keycode to handle magic position for tap dance/combo execution
uint16_t keymap_key_to_keycode(uint8_t layer, keypos_t key) {
    if (key.row == SVAL_MATRIX_MAGIC && key.col == SVAL_MATRIX_MAGIC) {
        return g_sval_magic_keycode_override;
    }
    // Use dynamic keymap for normal keys
    return dynamic_keymap_get_keycode(layer, key.row, key.col);
}

// Override dynamic_keymap_macro_send to support extended keycodes and binary delay
static void sval_macro_play(uint8_t id) {
    if (id >= dynamic_keymap_macro_get_count()) {
        return;
    }

    // Check the last byte of the buffer for validity
    uint32_t macro_size = dynamic_keymap_macro_get_buffer_size();
    uint8_t  last_byte;
    dynamic_keymap_macro_get_buffer(macro_size - 1, 1, &last_byte);
    if (last_byte != 0) {
        return;
    }

    // Find the start of macro N by counting null terminators
    uint32_t offset = 0;
    while (id > 0) {
        if (offset >= macro_size) {
            return;
        }
        uint8_t byte;
        dynamic_keymap_macro_get_buffer(offset, 1, &byte);
        if (byte == 0) {
            --id;
        }
        ++offset;
    }

    // Process macro bytes
    char data[4] = {0, 0, 0, 0};
    while (1) {
        if (offset >= macro_size) {
            break;
        }
        memset(data, 0, sizeof(data));
        dynamic_keymap_macro_get_buffer(offset++, 1, (uint8_t *)&data[0]);
        if (data[0] == 0) {
            break;
        }
        if (data[0] == SS_QMK_PREFIX) {
            if (offset >= macro_size) break;
            dynamic_keymap_macro_get_buffer(offset++, 1, (uint8_t *)&data[1]);
            if (data[1] == 0) break;
            if (data[1] == SS_TAP_CODE || data[1] == SS_DOWN_CODE || data[1] == SS_UP_CODE) {
                if (offset >= macro_size) break;
                dynamic_keymap_macro_get_buffer(offset++, 1, (uint8_t *)&data[2]);
                // A zero byte ends the macro (the start-of-macro search counts it),
                // even inside an action.
                if (data[2] == 0) break;
                send_string(data);
            } else if (data[1] == VIAL_MACRO_EXT_TAP || data[1] == VIAL_MACRO_EXT_DOWN || data[1] == VIAL_MACRO_EXT_UP) {
                if (offset >= macro_size) break;
                dynamic_keymap_macro_get_buffer(offset++, 1, (uint8_t *)&data[2]);
                if (data[2] == 0) break;
                if (offset >= macro_size) break;
                dynamic_keymap_macro_get_buffer(offset++, 1, (uint8_t *)&data[3]);
                if (data[3] == 0) break;
                uint16_t kc;
                memcpy(&kc, &data[2], sizeof(kc));
                kc = decode_keycode(kc);
                switch (data[1]) {
                    case VIAL_MACRO_EXT_TAP:
                        sval_keycode_tap(kc);
                        break;
                    case VIAL_MACRO_EXT_DOWN:
                        sval_keycode_down(kc);
                        break;
                    case VIAL_MACRO_EXT_UP:
                        sval_keycode_up(kc);
                        break;
                }
            } else if (data[1] == SS_DELAY_CODE) {
                uint8_t d0, d1;
                if (offset >= macro_size) break;
                dynamic_keymap_macro_get_buffer(offset++, 1, &d0);
                if (offset >= macro_size) break;
                dynamic_keymap_macro_get_buffer(offset++, 1, &d1);
                if (d0 == 0 || d1 == 0) break;
                int ms = (d0 - 1) + (d1 - 1) * 255;
                wait_ms(ms);
            }
        } else {
            send_string_with_delay(data, get_tap_code_delay());
        }
    }
}

// A macro can tap a macro key: its own, or one whose macro leads back to it. Each
// nested playback runs on the stack, so a macro may play one other macro inside
// it and no deeper; a deeper macro key is ignored.
#define SVAL_MACRO_MAX_DEPTH 2

void dynamic_keymap_macro_send(uint8_t id) {
    static uint8_t depth = 0;
    if (depth >= SVAL_MACRO_MAX_DEPTH) return;
    depth++;
    sval_macro_play(id);
    depth--;
}
