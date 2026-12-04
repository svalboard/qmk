// SPDX-License-Identifier: GPL-2.0-or-later
// The module's Leader (sval_leader.c): SV_LEAD_FALLBACK starts Leader and,
// when no sequence matches, types the board's one fallback (the entry with an
// empty sequence). Plain Leader never types the fallback.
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

static const uint16_t EN = sval_leader_enabled;
static const uint16_t LF = SVAL_KC_LEAD_FALLBACK;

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
    void fallback(uint16_t kc, size_t i = 7) {
        set(i, {}, kc);
    }
};

// The keycode is Svalboard's custom keycode 32.
TEST_F(SvalLeader, KeycodeIsQkUser32) {
    EXPECT_EQ(LF, 0x7E60);
}

// The fallback is the first enabled entry with an empty sequence.
TEST_F(SvalLeader, FallbackIsFirstEnabledEmptyEntry) {
    EXPECT_EQ(sval_leader_fallback(), KC_NO);
    set(2, {}, KC_DOT, 0); // not enabled
    EXPECT_EQ(sval_leader_fallback(), KC_NO);
    set(5, {}, KC_COMM);
    EXPECT_EQ(sval_leader_fallback(), KC_COMM);
    set(3, {}, KC_SCLN);
    EXPECT_EQ(sval_leader_fallback(), KC_SCLN);
}

// With no sequences at all, the fallback key types the fallback at once.
TEST_F(SvalLeader, NoSequencesTypesFallbackAtOnce) {
    TestDriver driver;
    auto       lf = KeymapKey(0, 0, 0, LF);
    set_keymap({lf});
    fallback(KC_COMM);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_COMM));
        EXPECT_EMPTY_REPORT(driver);
    }
    lf.press();
    run_one_scan_loop();
    VERIFY_AND_CLEAR(driver);
    EXPECT_NO_REPORT(driver);
    lf.release();
    run_one_scan_loop();
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);
}

// A sequence still matches from the fallback key.
TEST_F(SvalLeader, SequenceMatches) {
    TestDriver driver;
    auto       lf = KeymapKey(0, 0, 0, LF);
    auto       a  = KeymapKey(0, 1, 0, KC_A);
    auto       b  = KeymapKey(0, 2, 0, KC_B);
    set_keymap({lf, a, b});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lf);
    tap_key(a);
    VERIFY_AND_CLEAR(driver);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_X));
        EXPECT_EMPTY_REPORT(driver);
    }
    tap_key(b);
    VERIFY_AND_CLEAR(driver);
}

// A key that starts no sequence: the fallback, then that key.
TEST_F(SvalLeader, NoMatchTypesFallbackThenKey) {
    TestDriver driver;
    auto       lf = KeymapKey(0, 0, 0, LF);
    auto       z  = KeymapKey(0, 3, 0, KC_Z);
    set_keymap({lf, z});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lf);
    VERIFY_AND_CLEAR(driver);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_COMM));
        EXPECT_EMPTY_REPORT(driver);
        EXPECT_REPORT(driver, (KC_Z));
        EXPECT_EMPTY_REPORT(driver);
    }
    tap_key(z);
    VERIFY_AND_CLEAR(driver);
}

// A prefix that times out: the fallback, then the keys typed after Leader.
TEST_F(SvalLeader, TimeoutTypesFallbackThenKeys) {
    TestDriver driver;
    auto       lf = KeymapKey(0, 0, 0, LF);
    auto       a  = KeymapKey(0, 1, 0, KC_A);
    set_keymap({lf, a});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lf);
    tap_key(a);
    idle_for(900);
    VERIFY_AND_CLEAR(driver);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_COMM));
        EXPECT_EMPTY_REPORT(driver);
        EXPECT_REPORT(driver, (KC_A));
        EXPECT_EMPTY_REPORT(driver);
    }
    idle_for(200);
    VERIFY_AND_CLEAR(driver);
}

// Two taps type the fallback twice: the second ends the first and starts anew.
TEST_F(SvalLeader, TwoTapsTypeFallbackTwice) {
    TestDriver driver;
    auto       lf = KeymapKey(0, 0, 0, LF);
    set_keymap({lf});
    set(0, {KC_A, KC_B}, KC_X);
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lf);
    VERIFY_AND_CLEAR(driver);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_COMM));
        EXPECT_EMPTY_REPORT(driver);
    }
    tap_key(lf);
    VERIFY_AND_CLEAR(driver);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_COMM));
        EXPECT_EMPTY_REPORT(driver);
    }
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);
}

// A sequence that starts with Leader matches from the fallback key too.
TEST_F(SvalLeader, LeaderLeaderSequence) {
    TestDriver driver;
    auto       lf = KeymapKey(0, 0, 0, LF);
    set_keymap({lf});
    set(0, {QK_LEAD}, KC_Y);
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lf);
    VERIFY_AND_CLEAR(driver);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_Y));
        EXPECT_EMPTY_REPORT(driver);
    }
    tap_key(lf);
    VERIFY_AND_CLEAR(driver);
    EXPECT_NO_REPORT(driver);
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);
}

// Plain Leader never types the fallback: not with no sequences, not on a
// timeout, not on a key that starts no sequence.
TEST_F(SvalLeader, PlainLeaderNeverFallsBack) {
    TestDriver driver;
    auto       lead = KeymapKey(0, 0, 0, QK_LEAD);
    auto       a    = KeymapKey(0, 1, 0, KC_A);
    auto       z    = KeymapKey(0, 3, 0, KC_Z);
    set_keymap({lead, a, z});
    fallback(KC_COMM);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);

    set(0, {KC_A, KC_B}, KC_X);
    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    tap_key(a);
    VERIFY_AND_CLEAR(driver);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_A));
        EXPECT_EMPTY_REPORT(driver);
    }
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);

    EXPECT_NO_REPORT(driver);
    tap_key(lead);
    VERIFY_AND_CLEAR(driver);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_Z));
        EXPECT_EMPTY_REPORT(driver);
    }
    tap_key(z);
    VERIFY_AND_CLEAR(driver);
}

// With no fallback set, the fallback key is plain Leader.
TEST_F(SvalLeader, UnsetFallbackIsPlainLeader) {
    TestDriver driver;
    auto       lf = KeymapKey(0, 0, 0, LF);
    auto       z  = KeymapKey(0, 3, 0, KC_Z);
    set_keymap({lf, z});
    set(0, {KC_A, KC_B}, KC_X);
    set(1, {}, KC_COMM, 0); // a disabled empty entry is not a fallback
    EXPECT_NO_REPORT(driver);
    tap_key(lf);
    idle_for(1100);
    VERIFY_AND_CLEAR(driver);
    EXPECT_NO_REPORT(driver);
    tap_key(lf);
    VERIFY_AND_CLEAR(driver);
    {
        InSequence order;
        EXPECT_REPORT(driver, (KC_Z));
        EXPECT_EMPTY_REPORT(driver);
    }
    tap_key(z);
    VERIFY_AND_CLEAR(driver);
}

// Shift held on the fallback key types the shifted fallback, as the plain
// key would (Shift and comma give "<").
TEST_F(SvalLeader, ShiftedFallback) {
    TestDriver driver;
    auto       lf    = KeymapKey(0, 0, 0, LF);
    auto       shift = KeymapKey(0, 4, 0, KC_LSFT);
    set_keymap({lf, shift});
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
    tap_key(lf);
    VERIFY_AND_CLEAR(driver);
    EXPECT_EMPTY_REPORT(driver);
    shift.release();
    run_one_scan_loop();
    VERIFY_AND_CLEAR(driver);
}
