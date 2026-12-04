#!/usr/bin/env bash
# Host tests for the Svalboard in-firmware updater (keyboards/svalboard/updater).
# Standalone: needs gcc (or cc) and python3, no QMK build.
#
#   util/updater_test/run.sh [REAL.uf2 ...]
#
# REAL.uf2: optional QMK builds (with a .bin beside each) to run make_update.py on.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
kb="$root/keyboards/svalboard"
tests="$root/tests/sval_updater"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT

python3 -I "$tests/test_make_update.py" "$out/cross" "$@"
python3 -I "$tests/test_release_version.py" "$out/release_version"
python3 -I "$tests/test_release_artifacts.py" "$out/release_artifacts"
python3 -I "$tests/test_either_hand.py"
python3 -I "$tests/test_check_ram_funcs.py"

# Debounce (kb/debounce_sval.c): optical keys off (same scan) and on
# (sym_defer_g), the thumb Double Down debounced in both, mode changes, split sync.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all     -DSVAL_DEBOUNCE_HOST_TEST -I"$root/tests/sval_debounce" -I"$kb"     "$root/tests/sval_debounce/test_debounce.c" "$kb/debounce_sval.c" -o "$out/test_debounce"

# Scan timing in us only (kb/sval_timing.c): the boot migration from each turbo
# index, id_turbo_scan read and write, SV_TURBO_SCAN, split sync with older
# halves; the auto mouse layer timeout, 100-2000 ms.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$kb" "$root/tests/sval_timing/test_timing.c" "$kb/sval_timing.c" -o "$out/test_timing"

# Status report (kb/status_report.c): STATUS_REPORT (Sval 0x3F) packing, and
# SV_OUTPUT_STATUS typing every unit from a list of standard units.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all     -I"$kb" "$root/tests/sval_status/test_status.c" "$kb/status_report.c" -o "$out/test_status"
"$out/test_status"
"$out/test_timing"
"$out/test_debounce"

# Idle power (kb/power_policy.h): the scan period while a key is held, the PIO
# dividers across a deep-idle clock switch, LED writes at a clock too low for
# the WS2812 timing.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all     -I"$kb" "$root/tests/sval_power_idle/test_power_policy.c" -o "$out/test_power_policy"
"$out/test_power_policy"
# The deep-idle clock switch (kb/power.c) with mock pico-sdk headers: the split
# serial's state machine keeps its rate at every step anything else could run in.
# Built from a copy in its own directory, so its "svalboard.h" is the mock.
mkdir -p "$out/power" && cp "$kb/power.c" "$out/power/power.c"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$root/tests/sval_power_idle/stub" -I"$kb" \
    "$root/tests/sval_power_idle/test_clock_switch.c" "$out/power/power.c" -o "$out/test_clock_switch"
"$out/test_clock_switch"

# RGB at rest (kb/rgb_idle.c): the idle dimming kept out of the saved lighting
# (keys, VIA), and RGBLIGHT_SLEEP while the host sleeps.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all     -I"$root/tests/sval_rgb_idle/stub" -I"$kb" "$root/tests/sval_rgb_idle/test_rgb_idle.c" -o "$out/test_rgb_idle"
"$out/test_rgb_idle"

# Touchpad tap setting (kb/pad_gestures.c): defaults are today's behavior, each
# switch, the hold time table, the stored record, the chip's gesture register
# bytes, split sync with older halves.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$kb" "$root/tests/sval_pad_gestures/test_pad_gestures.c" "$kb/pad_gestures.c" -o "$out/test_pad_gestures"

# Touchpad touch page (kb/pad_touch.c): touch down and up, the chip's gesture
# events, drift out of the dead zone while a tap or a hold could fire, the
# 16-byte block in 0.01 mm, events cleared by a read and kept by a merge.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$kb" "$root/tests/sval_pad_touch/test_pad_touch.c" "$kb/pad_touch.c" "$kb/pad_gestures.c" -o "$out/test_pad_touch"
"$out/test_pad_touch"
"$out/test_pad_gestures"

# The touchpad tap setting write (kb/azoteq/azoteq.c, mouse path): a write
# that fails twice stays pending and is tried again after a growing wait, up
# to about 25 s; a new change goes out at once.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$root/tests/sval_azoteq_gestures/stub" -I"$kb" -I"$kb/azoteq" \
    "$root/tests/sval_azoteq_gestures/test_azoteq_gestures.c" "$kb/pad_gestures.c" -o "$out/test_azoteq_gestures"
"$out/test_azoteq_gestures"

# The touch page (kb/azoteq/touch_stream.c): the first finger is the first
# slot with a touch strength, so the page follows the finger left in slot 1
# when the finger in slot 0 lifts.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$root/tests/sval_touch_stream/stub" -I"$kb" -I"$kb/azoteq" \
    "$root/tests/sval_touch_stream/test_touch_stream.c" "$kb/pad_touch.c" "$kb/pad_gestures.c" -o "$out/test_touch_stream"
"$out/test_touch_stream"

# The key-event line on the debug console (kb/key_log.c): nothing while debug
# is off, the KL: line while it is on; DEBUG_CONSOLE (Sval 0x3E,
# kb/debug_console.c) with and without the console in the build.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all     -I"$root/tests/sval_key_log/stub" -I"$kb" "$root/tests/sval_key_log/test_key_log.c" -o "$out/test_key_log"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -DCONSOLE_ENABLE     -I"$root/tests/sval_key_log/stub" -I"$kb" "$root/tests/sval_key_log/test_key_log.c" -o "$out/test_key_log_console"
"$out/test_key_log_console"
"$out/test_key_log"

# Double-tap RESET (kb/double_tap_reset.h): only RUN-pin resets count, a
# software reboot never enters the bootloader, two quick taps do.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all     -I"$kb" "$root/tests/sval_double_tap/test_double_tap.c" -o "$out/test_double_tap"
"$out/test_double_tap"

# Settings reset on the first boot of a different firmware build (kb/build_reset.c).
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -DBUILD_RESET_HOST_TEST -I"$kb" "$tests/test_build_reset.c" "$kb/build_reset.c" -o "$out/test_build_reset"

# The side record of the either-hand builds (kb/side.c): priority, migration
# from per-hand boards, the record across build resets, the pairing report.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all     -DSVAL_SIDE_HOST_TEST -DBUILD_RESET_HOST_TEST -I"$kb" "$tests/test_side.c" "$kb/side.c" "$kb/build_reset.c" -o "$out/test_side"
"$out/test_side"
"$out/test_build_reset"
# The build reset log (kb/build_reset.c): a power cut at each write of the
# host's acknowledgement, of a blank reset and of a reset to defaults.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -DBUILD_RESET_HOST_TEST -I"$kb" "$tests/test_build_reset_log.c" "$kb/build_reset.c" -o "$out/test_build_reset_log"
"$out/test_build_reset_log"
# Side writes during a firmware update (kb/side.c, its firmware part, against
# the mocks in tests/sval_side/stub): refused for both halves, and a write or
# restart the other half took waits for the end of its session. side.c is
# copied out first, so that its includes find the stubs, not kb/'s headers.
mkdir -p "$out/side_rt"
cp "$kb/side.c" "$out/side_rt/side.c"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -DSVAL_EITHER_HAND -DSERIAL_USART_PINS_RUNTIME -DSERIAL_USART_FULL_DUPLEX -DSVAL_UPDATER \
    -I"$root/tests/sval_side/stub" -I"$kb" \
    "$root/tests/sval_side/test_side_update.c" "$out/side_rt/side.c" -o "$out/test_side_update"
"$out/test_side_update"

# Raw HID framing (tmk_core/protocol/chibios/usb_packet.h) against ChibiOS's
# real input buffers queue: a short packet never misframes the next report.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g     -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer     -I"$root/tests/sval_rawhid" -I"$root/lib/chibios/os/hal/include" -I"$root/tmk_core/protocol/chibios"     "$root/tests/sval_rawhid/test_packet.c" "$root/lib/chibios/os/hal/src/hal_buffers.c"     -o "$out/test_packet"

# Typing pause (Sval 0x3C, keyboards/svalboard/typing_pause.c): the filter at
# the host driver, the lease only the owning client extends, held keys at the end.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g     -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer     -I"$root/tests/sval_typing_pause/stub" -I"$kb"     "$root/tests/sval_typing_pause/test_typing_pause.c" -o "$out/test_typing_pause"

# Flicker latch (Sval 0x3D, keyboards/svalboard/flicker_latch.c): one-scan
# bounces latch and count on the raw rows, reads clear them, both halves answer.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g     -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer     -I"$root/tests/sval_flicker_latch/stub" -I"$kb"     "$root/tests/sval_flicker_latch/test_flicker_latch.c" -o "$out/test_flicker_latch"
# Scan Lab's settle probe (keyboards/svalboard/scanlab.c) across the split link:
# the half without USB runs it from housekeeping, never in the link's thread.
# Built from a copy in its own directory, so its "svalboard.h" is the mock.
mkdir -p "$out/scanlab" && cp "$kb/scanlab.c" "$out/scanlab/scanlab.c"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g     -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer     -DVIA_ENABLE=1 -I"$out/scanlab" -I"$root/tests/sval_scanlab/stub" -I"$kb"     "$root/tests/sval_scanlab/test_scanlab.c" -o "$out/test_scanlab"
# The client ID lease (modules/svalboard/core/client_wrapper.c) across the
# 32-bit timer wrap: the typing pause is tied to one ID.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g     -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer     -I"$root/tests/sval_client_id/stub" -I"$root/modules/svalboard/core"     "$root/tests/sval_client_id/test_client_id.c" -o "$out/test_client_id"
# The split link's disconnection check (quantum/split_common/split_connection.h):
# a time on top of the error count, so short receive deadlines never disconnect early.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g     -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer     -I"$root/quantum/split_common"     "$root/tests/sval_split/test_connection.c" -o "$out/test_split_connection"
"$out/test_split_connection"
# The other half's EXECUTE_RPC (quantum/split_common/split_rpc_id.h): every
# transaction id byte from the wire, only the RPC ids index the table.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -DSPLIT_TRANSACTION_IDS_KB="KEYBOARD_SYNC_A, KEYBOARD_SYNC_B, KEYBOARD_UPDATE" \
    -I"$root/quantum" -I"$root/quantum/split_common" \
    "$root/tests/sval_split/test_rpc_id.c" -o "$out/test_rpc_id"
"$out/test_rpc_id"
# The half without USB's receive (platforms/chibios/drivers/serial_protocol.c,
# SERIAL_PIO_RX_DMA): the master's buffers by DMA, intact when it wakes late,
# the channel never busy in a callback and stopped on every failure.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$root/tests/sval_split/slave_rx_stub" \
    "$root/tests/sval_split/test_slave_rx.c" -o "$out/test_slave_rx"
"$out/test_slave_rx"
# When that half gives up on a buffer (serial_rx_wait.h): 3 ms after the last
# byte, and at most twice the buffer's time on the wire plus 3 ms in all.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$root/platforms/chibios/drivers/vendor/RP/RP2040" \
    "$root/tests/sval_split/test_rx_wait.c" -o "$out/test_rx_wait"
"$out/test_rx_wait"
# The link light's rules (keyboards/svalboard/link_light.c): armed by a pairing,
# shown on a loss, cleared when it comes back, dark in USB suspend.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -O1 -g     -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer     -DSVAL_LINK_HOST_TEST -I"$root/tests/sval_link" -I"$root/keyboards/svalboard"     "$root/tests/sval_link/test_link_light.c" -o "$out/test_link_light"
"$out/test_link_light"
"$out/test_flicker_latch"
"$out/test_scanlab"
"$out/test_typing_pause"
"$out/test_client_id"
"$out/test_packet"

${CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -DSVAL_UPDATER_HOST_TEST -include "$kb/config.h" \
    -I"$tests" -I"$kb" -I"$kb/updater" -I"$kb/updater/vendor" \
    "$tests/test_updater.c" \
    "$kb/updater/updater.c" "$kb/updater/update_gesture.c" \
    "$kb/updater/update_image.c" "$kb/updater/update_build_info.c" \
    "$kb/updater/update_split.c" "$kb/updater/update_split_wire.c" "$kb/updater/update_pair.c" \
    "$kb/updater/vendor/sha512.c" \
    -o "$out/test_updater"
"$out/test_updater" "$out/cross"

# kb/tools/sval_update.py against the same state machine, through ctypes
# (no sanitizers: they need to be preloaded into python).
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O1 -shared -fPIC \
    -DSVAL_UPDATER_HOST_TEST -DSVAL_UPDATER_HOST_LIB -include "$kb/config.h" \
    -I"$tests" -I"$kb" -I"$kb/updater" -I"$kb/updater/vendor" \
    "$tests/test_updater.c" \
    "$kb/updater/updater.c" "$kb/updater/update_gesture.c" \
    "$kb/updater/update_image.c" "$kb/updater/update_build_info.c" \
    "$kb/updater/update_split.c" "$kb/updater/update_split_wire.c" "$kb/updater/update_pair.c" \
    "$kb/updater/vendor/sha512.c" \
    -o "$out/libupdater_host.so"
python3 -I "$tests/test_sval_update_tool.py" "$out/libupdater_host.so" "$out/tool"

# Dev builds with no chord (SVAL_UPDATE_NO_CHORD, D43): the protocol 4 cases
# for them (test_pair.c), then the tool with no chord and no question for this
# half, the other half and pair.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -DSVAL_UPDATER_HOST_TEST -DSVAL_UPDATE_NO_CHORD -include "$kb/config.h" \
    -I"$tests" -I"$kb" -I"$kb/updater" -I"$kb/updater/vendor" \
    "$tests/test_updater.c" \
    "$kb/updater/updater.c" "$kb/updater/update_gesture.c" \
    "$kb/updater/update_image.c" "$kb/updater/update_build_info.c" \
    "$kb/updater/update_split.c" "$kb/updater/update_split_wire.c" "$kb/updater/update_pair.c" \
    "$kb/updater/vendor/sha512.c" \
    -o "$out/test_nochord"
"$out/test_nochord"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O1 -shared -fPIC \
    -DSVAL_UPDATER_HOST_TEST -DSVAL_UPDATER_HOST_LIB -DSVAL_UPDATE_NO_CHORD -include "$kb/config.h" \
    -I"$tests" -I"$kb" -I"$kb/updater" -I"$kb/updater/vendor" \
    "$tests/test_updater.c" \
    "$kb/updater/updater.c" "$kb/updater/update_gesture.c" \
    "$kb/updater/update_image.c" "$kb/updater/update_build_info.c" \
    "$kb/updater/update_split.c" "$kb/updater/update_split_wire.c" "$kb/updater/update_pair.c" \
    "$kb/updater/vendor/sha512.c" \
    -o "$out/libupdater_nochord.so"
python3 -I "$tests/test_no_chord_tool.py" "$out/libupdater_nochord.so" "$out/nochord"

# The commit routine (update_commit.c, included by test_commit.c) against the
# same mock die, with mock registers, the test hooks and power cuts.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -DSVAL_UPDATER_HOST_TEST -DSVAL_TEST_REAL_COMMIT -DSVAL_UPDATE_TEST_HOOKS -include "$kb/config.h" \
    -I"$tests" -I"$kb" -I"$kb/updater" -I"$kb/updater/vendor" \
    "$tests/test_updater.c" \
    "$kb/updater/updater.c" "$kb/updater/update_gesture.c" \
    "$kb/updater/update_image.c" "$kb/updater/update_build_info.c" \
    "$kb/updater/update_split.c" "$kb/updater/update_split_wire.c" "$kb/updater/update_pair.c" \
    "$kb/updater/vendor/sha512.c" \
    -o "$out/test_commit"
"$out/test_commit"

# M2: the split pause (kb/split_pause.c), the KEYBOARD_UPDATE wire format and
# page assembly. The other half's session and the relay (update_split.c) are
# tested in the builds above, by test_relay.c, against the mock die.
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -DSVAL_UPDATER_HOST_TEST -include "$kb/config.h" \
    -I"$tests" -I"$kb" -I"$kb/updater" \
    "$tests/test_split.c" "$kb/split_pause.c" "$kb/updater/update_split_wire.c" \
    -o "$out/test_split"
"$out/test_split"

# Release builds: test hooks, keytest, the host bootloader, the bench settings
# wipe and the dev builds' no-chord updates and kept settings (D43) cannot be
# compiled into one (update_build_info.c refuses; update_gesture.c too, for
# no-chord).
for flags in "-DSVAL_UPDATE_TEST_HOOKS" "-DSVAL_KEYTEST" "-DSVAL_HOST_BOOTLOADER=1" "-DSVAL_TEST_WIPE" \
    "-DSVAL_UPDATE_NO_CHORD" "-DSVAL_DEV_KEEP_SETTINGS"; do
    if ${CC:-cc} -std=c11 -O1 -DINIT_EE_HANDS_LEFT -DSVAL_UPDATE_RELEASE $flags -include "$kb/config.h" \
        -I"$kb/updater" -I"$kb/updater/vendor" \
        -c "$kb/updater/update_build_info.c" -o "$out/bi.o" 2>/dev/null; then
        echo "FAIL: a release build compiled with $flags"; exit 1
    fi
done
if ${CC:-cc} -std=c11 -O1 -DSVAL_UPDATER_HOST_TEST -DSVAL_UPDATE_RELEASE -DSVAL_UPDATE_NO_CHORD -include "$kb/config.h" \
    -I"$kb/updater" -c "$kb/updater/update_gesture.c" -o "$out/gesture.o" 2>/dev/null; then
    echo "FAIL: a release build compiled update_gesture.c with SVAL_UPDATE_NO_CHORD"; exit 1
fi
echo "release builds: refuse test hooks, keytest, the host bootloader, SVAL_TEST_WIPE, SVAL_UPDATE_NO_CHORD and SVAL_DEV_KEEP_SETTINGS"

# M3: a release build, against the real update_build_info.c and
# update_image.c. SVAL_RELEASE_SVUPS, if set, adds .svup files to check as a
# release build would before erasing: "a.svup:ok b.svup:refused ...".
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-unused-function -O1 -g \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -DSVAL_UPDATER_HOST_TEST -DSVAL_UPDATE_RELEASE -include "$kb/config.h" \
    -I"$tests" -I"$kb" -I"$kb/updater" -I"$kb/updater/vendor" \
    "$tests/test_release.c" "$kb/updater/update_build_info.c" "$kb/updater/update_image.c" \
    "$kb/updater/vendor/sha512.c" \
    -o "$out/test_release"
# shellcheck disable=SC2086 # SVAL_RELEASE_SVUPS is a list of FILE:expect words
"$out/test_release" ${SVAL_RELEASE_SVUPS:-}

# Pair UF2 (docs/pair-uf2.md): the relay with no chord, update_relay_start_self,
# is called from the boot relay (update_pair.c) and nowhere else, and only
# update_flash.c's fixed-address routine writes the pair record sector.
callers="$(grep -rl 'update_relay_start_self' "$kb" --include='*.c' | sort | tr '\n' ' ')"
if [ "$callers" != "$kb/updater/update_pair.c $kb/updater/update_split.c " ]; then
    echo "FAIL: update_relay_start_self is used outside update_pair.c: $callers"; exit 1
fi
if grep -rn 'UPDATE_PAIR_RECORD_OFFSET' "$kb" --include='*.c' | grep -v "$kb/updater/update_flash.c" | grep -v "$kb/updater/update_pair.c" | grep -q .; then
    echo "FAIL: UPDATE_PAIR_RECORD_OFFSET is used outside update_flash.c and update_pair.c"; exit 1
fi
echo "pair UF2: the no-chord relay and the record sector have one caller each"
