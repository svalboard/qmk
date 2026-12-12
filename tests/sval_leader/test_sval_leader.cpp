// SPDX-License-Identifier: GPL-2.0-or-later
// The module's Leader (sval_leader.c, Sval Leader): an enabled entry with an
// empty sequence is Leader's fallback, typed when nothing matches.
#include "keyboard_report_util.hpp"
#include "test_common.hpp"
// sval.h is C; C++ spells _Static_assert as static_assert.
#define _Static_assert static_assert
extern "C" {
#include "../../modules/svalboard/core/sval.h"
}
using testing::_;
using testing::InSequence;

static sval_leader_entry_t entries[SVAL_LEADER_ENTRIES];

extern "C" int sval_get_leader(uint16_t index, sval_leader_entry_t *entry) {
    if (index >= SVAL_LEADER_ENTRIES) return -1;
    *entry = entries[index];
    return 0;
}

// The runtime settings (sval_qmk_settings.c): Pascal's 1000 ms, reset per key.
extern "C" uint16_t sval_get_leader_timeout(void) {
    return 1000;
}
extern "C" bool sval_get_leader_per_key_timing(void) {
    return true;
}

// As sval.c, for the basic keycodes these tests send.
extern "C" void sval_keycode_tap(uint16_t keycode) {
    tap_code16(keycode);
}

// As the module's core hooks (sval.c process_record_core, housekeeping_task_core).
extern "C" bool process_record_user(uint16_t keycode, keyrecord_t *record) {
    return process_record_sval_leader(keycode, record);
}
extern "C" void housekeeping_task_user(void) {
    housekeeping_task_sval_leader();
}

extern "C" uint16_t   sval_leader_timeout;
static const uint16_t EN = sval_leader_enabled;

class SvalLeader : public TestFixture {
   public:
    void SetUp() override {
        memset(entries, 0, sizeof(entries));
        sval_reload_leader();
    }
    void set(size_t i, std::initializer_list<uint16_t> seq, uint16_t output, uint16_t options = EN) {
        sval_leader_entry_t e = {};
        size_t              n = 0;
        for (uint16_t kc : seq)
            e.sequence[n++] = kc;
        e.output   = output;
        e.options  = options;
        entries[i] = e;
        sval_reload_leader();
    }
    void fallback(uint16_t kc, uint16_t options = EN, size_t i = 7) {
        set(i, {}, kc, options);
    }
    void expect_taps(TestDriver &driver, std::initializer_list<uint16_t> keys) {
        InSequence order;
        for (uint16_t kc : keys) {
            EXPECT_REPORT(driver, (kc));
            EXPECT_EMPTY_REPORT(driver);
        }
    }
};

// With no sequences at all, Leader types the fallback at once.
TEST_F(SvalLeader, NoSequencesTypesFallbackAtOnce) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    set_keymap({lead});
    fallback(KC_COMM);
    expect_taps(driver, {KC_COMM});
    lead.press();
    run_one_scan_loop();
    VERIFY_AND_CLEAR(driver);
    EXPECT_NO_REPORT(driver);
    lead.release();
    run_one_scan_loop();
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);
}

// A sequence still matches when there is a fallback.
TEST_F(SvalLeader, SequenceMatches) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       a    = KeymapKey(0, 1, 0, KC_A);
    auto       b    = KeymapKey(0, 2, 0, KC_B);
    set_keymap({lead, a, b});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    tap_key(a);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_X});
    tap_key(b);
    VERIFY_AND_CLEAR(driver);
}

// A key that starts no sequence: the fallback, then that key.
TEST_F(SvalLeader, NoMatchTypesFallbackThenKey) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       z    = KeymapKey(0, 3, 0, KC_Z);
    set_keymap({lead, z});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_COMM, KC_Z});
    tap_key(z);
    VERIFY_AND_CLEAR(driver);
}

// A prefix that times out: the fallback, then the keys typed after Leader.
TEST_F(SvalLeader, TimeoutTypesFallbackThenKeys) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       a    = KeymapKey(0, 1, 0, KC_A);
    set_keymap({lead, a});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    tap_key(a);
    idle_for(900);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_COMM, KC_A});
    idle_for(200);
    VERIFY_AND_CLEAR(driver);
}

// A sequence of Leader alone matches Leader tapped twice.
TEST_F(SvalLeader, DoubleTapMatchesLeaderSequence) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    set_keymap({lead});
    set(0, {QK_LEAD}, KC_Y);
    set(1, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_Y});
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    EXPECT_NO_REPORT(driver);
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);
}

// With no {Leader} sequence, a second tap ends the first with the fallback.
TEST_F(SvalLeader, DoubleTapWithoutLeaderSequenceTypesFallback) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    set_keymap({lead});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_COMM});
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
}

// The table as a storage reset leaves it (every word zero, so every entry off):
// no fallback. A bare Leader types nothing, and the next key types itself.
TEST_F(SvalLeader, ResetTableHasNoFallback) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       z    = KeymapKey(0, 3, 0, KC_Z);
    set_keymap({lead, z});
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_Z});
    tap_key(z);
    VERIFY_AND_CLEAR(driver);
}

// No fallback: nothing is typed when nothing matches.
TEST_F(SvalLeader, NoFallbackTypesNothing) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       a    = KeymapKey(0, 1, 0, KC_A);
    auto       z    = KeymapKey(0, 3, 0, KC_Z);
    set_keymap({lead, a, z});
    set(0, {KC_A, KC_B}, KC_X);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_Z});
    tap_key(z);
    VERIFY_AND_CLEAR(driver);
}

// A half-made entry (an output, no sequence, not enabled) is not a fallback
// and never fires.
TEST_F(SvalLeader, DisabledEmptyEntryNeverFires) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       z    = KeymapKey(0, 3, 0, KC_Z);
    set_keymap({lead, z});
    fallback(KC_COMM, 0);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);
    set(0, {KC_A, KC_B}, KC_X);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_Z});
    tap_key(z);
    VERIFY_AND_CLEAR(driver);
}

// Shift held on Leader types the shifted fallback, as the plain key would
// (Shift and comma give "<").
TEST_F(SvalLeader, ShiftedFallback) {
    TestDriver driver;
    auto       lead  = KeymapKey(0, 0, 0, QK_LEAD);
    auto       shift = KeymapKey(0, 4, 0, KC_LSFT);
    set_keymap({lead, shift});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM);
    EXPECT_REPORT(driver, (KC_LSFT));
    shift.press();
    run_one_scan_loop();
    VERIFY_AND_CLEAR(driver);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_LSFT, KC_COMM));
        EXPECT_REPORT(driver, (KC_LSFT));
    }
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    EXPECT_EMPTY_REPORT(driver);
    shift.release();
    run_one_scan_loop();
    VERIFY_AND_CLEAR(driver);
}

// An entry is empty only when all five sequence words are 0. A gap entry
// ({0, B}, as a blank first key leaves it) is not the fallback.
TEST_F(SvalLeader, GapEntryIsNotFallback) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       z    = KeymapKey(0, 3, 0, KC_Z);
    set_keymap({lead, z});
    set(0, {KC_A, KC_B}, KC_X);
    set(1, {KC_NO, KC_B}, KC_Q);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_Z});
    tap_key(z);
    VERIFY_AND_CLEAR(driver);
}

// A sequence ends at its first 0 word: {A, 0, C} is the sequence A.
TEST_F(SvalLeader, SequenceEndsAtFirstZero) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       a    = KeymapKey(0, 1, 0, KC_A);
    set_keymap({lead, a});
    set(0, {KC_A, KC_NO, KC_C}, KC_X);
    set(1, {KC_B, KC_C}, KC_Y);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_X});
    tap_key(a);
    VERIFY_AND_CLEAR(driver);
}

// A timeout past the max is held at it: timer_expired() can't time 32768 ms
// or more, so every sequence used to end at once.
TEST_F(SvalLeader, TimeoutPastMaxIsHeld) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       a    = KeymapKey(0, 1, 0, KC_A);
    auto       b    = KeymapKey(0, 2, 0, KC_B);
    set_keymap({lead, a, b});
    set(0, {KC_A, KC_B}, KC_X);
    sval_leader_timeout = 40000;
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    tap_key(a);
    idle_for(50);
    VERIFY_AND_CLEAR(driver); // still waiting for B
    expect_taps(driver, {KC_X});
    tap_key(b);
    VERIFY_AND_CLEAR(driver);
    sval_leader_timeout = 1000;
}

// An enabled empty entry with no output is skipped: it does not cancel the
// fallback.
TEST_F(SvalLeader, EmptyEntryWithNoOutputIsSkipped) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       z    = KeymapKey(0, 3, 0, KC_Z);
    set_keymap({lead, z});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM, EN, 2);
    set(5, {}, KC_NO);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_COMM, KC_Z});
    tap_key(z);
    VERIFY_AND_CLEAR(driver);
}

// An entry with no output is skipped: it does not hide a later entry with
// the same sequence.
TEST_F(SvalLeader, EntryWithNoOutputIsSkipped) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       a    = KeymapKey(0, 1, 0, KC_A);
    set_keymap({lead, a});
    set(0, {KC_A}, KC_NO);
    set(1, {KC_A}, KC_X);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_X});
    tap_key(a);
    VERIFY_AND_CLEAR(driver);
}

// With two fallbacks the first counts, as Keybard shows it.
TEST_F(SvalLeader, TwoFallbacksFirstWins) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       z    = KeymapKey(0, 3, 0, KC_Z);
    set_keymap({lead, z});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM, EN, 2);
    fallback(KC_DOT, EN, 5);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    expect_taps(driver, {KC_COMM, KC_Z});
    tap_key(z);
    VERIFY_AND_CLEAR(driver);
}
