// Host test for the TrackPoint start and stream reader: the PS/2 module
// (modules/svalboard/pointing_device_ps2/pointing_device_ps2.c) with
// trackpoint.c's setup on top, against a simulated Sprintek stick that behaves
// as the one on the board did (captured byte by byte over 20 boots):
// - after Reset (0xFF) it ACKs at once, ACKs every command during its
//   self-test, and sends the result, 0xAA 0x00, 334-344 ms after the Reset;
// - streaming, it sends a 3-byte packet every 10 ms, bytes 1 ms apart.
// Before the fix, the start gave the self-test 2 x 100 ms, set the stick up and
// turned the stream on ~300 ms after the Reset; the 0xAA 0x00 then came in
// ~45 ms later and was read as a packet: right button, y -256 (a click and a
// jump at every boot). Checks:
// - no report with a button or a jump at boot, whether or not the late
//   self-test result resets the stick's settings, and the settings and stream
//   are on afterwards;
// - a real first movement is reported, no packet lost;
// - a stick that resets itself mid-stream (0xAA 0x00 alone) makes no click
//   and gets its setup back, press to select (RAM 0x2C bit 0) as set included;
// - a stray byte (packets out of step) or a lost byte makes no click and the
//   stream recovers at the next packet; an overflow packet is dropped.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The module's driver functions under other names, as pointing_auto/ps2_module.c
// has them, so trackpoint.c's own come through.
#define pointing_device_driver_init sval_ps2_drv_init
#define pointing_device_driver_get_report sval_ps2_drv_get_report
#define pointing_device_driver_get_cpi sval_ps2_drv_get_cpi
#define pointing_device_driver_set_cpi sval_ps2_drv_set_cpi
#include "../../modules/svalboard/pointing_device_ps2/pointing_device_ps2.c"
#undef pointing_device_driver_init
#undef pointing_device_driver_get_report
#undef pointing_device_driver_get_cpi
#undef pointing_device_driver_set_cpi
#include "../../keyboards/svalboard/trackpoint/trackpoint.c"

static int failures = 0;
#define CHECK(cond)                                               \
    do {                                                          \
        if (!(cond)) {                                            \
            printf("FAIL %s:%d %s\n", __func__, __LINE__, #cond); \
            failures++;                                           \
        }                                                         \
    } while (0)

/* ---- the simulated stick ---- */
#define SELF_TEST_MS 343
// No buttons (0x08 is the always-one bit), y negative: x +3, y -5.
static const uint8_t PKT[3] = {0x28, 0x03, 0xFB};

typedef struct {
    uint32_t at;
    uint8_t  b;
} byte_t;
static byte_t   q[4096];
static int      q_head, q_len;
static uint32_t now_ms;
uint8_t         ps2_error;

static bool     streaming, moving, bat_resets_state;
static uint32_t self_test_done; // 0: none pending
static uint32_t next_packet;
static int      packets_sent;
static uint8_t  ram[256];
static uint8_t  args_left, cmd, sub, addr;

static void push_at(uint32_t at, uint8_t b) {
    if (q_len < (int)(sizeof q / sizeof q[0])) q[(q_head + q_len++) % (sizeof q / sizeof q[0])] = (byte_t){at, b};
}
static void ram_defaults(void) {
    memset(ram, 0, sizeof ram);
    ram[0x92] = 0x08; // deadzone
    ram[0x5E] = 0x01; // double Z tap
    ram[0xFA] = 0x00;
    ram[0x2C] = 0x50; // press to select off, as the board's stick read
}

static void tick(void) {
    now_ms++;
    if (self_test_done && now_ms >= self_test_done) {
        self_test_done = 0;
        push_at(now_ms, 0xAA);
        push_at(now_ms + 1, 0x00);
        if (bat_resets_state) {
            streaming = false;
            ram_defaults();
        }
    }
    if (streaming && moving && now_ms >= next_packet) {
        for (int i = 0; i < 3; i++)
            push_at(now_ms + i, PKT[i]);
        packets_sent++;
        next_packet = now_ms + 10;
    }
}
static void advance(uint32_t ms) {
    while (ms--)
        tick();
}
static bool arrived(void) {
    return q_len > 0 && q[q_head].at <= now_ms;
}
static uint8_t pop(void) {
    uint8_t b = q[q_head].b;
    q_head    = (q_head + 1) % (sizeof q / sizeof q[0]);
    q_len--;
    return b;
}

void wait_ms(uint32_t ms) {
    advance(ms);
}
uint32_t timer_read32(void) {
    return now_ms;
}
uint32_t timer_elapsed32(uint32_t last) {
    return now_ms - last;
}
void ps2_host_init(void) {}

// A byte the stick acts on, as the board's stick did (it ACKs during its self-test).
static void stick_gets(uint8_t d) {
    push_at(now_ms, PS2_ACK);
    if (args_left) {
        args_left--;
        if (cmd == 0xE2 && sub == 0) {
            sub       = d;
            args_left = (d == 0x80) ? 1 : (d == 0x81 || d == 0x47) ? 2 : 0;
        } else if (cmd == 0xE2) {
            if (sub == 0x80) push_at(now_ms + 1, ram[d]);
            if (args_left == 1) addr = d;
            if (args_left == 0 && sub == 0x81) ram[addr] = d;
            if (args_left == 0 && sub == 0x47) ram[addr] ^= d;
        }
        return;
    }
    cmd = d, sub = 0;
    switch (d) {
        case 0xFF:
            streaming      = false;
            self_test_done = now_ms + SELF_TEST_MS;
            break;
        case 0xF4:
            streaming   = true;
            next_packet = now_ms + 10;
            break;
        case 0xF5:
            streaming = false;
            break;
        case 0xF2:
            push_at(now_ms + 1, 0x00);
            break;
        case 0xE2:
            args_left = 1;
            break;
    }
}

uint8_t ps2_host_send(uint8_t data) {
    advance(2);
    stick_gets(data);
    return ps2_host_recv_response();
}
// As the RP2040 driver: up to 100 ms for a byte; a timeout reads as 0 with a
// parity error (ibqReadTimeout returns a byte count, not a negative msg_t).
uint8_t ps2_host_recv_response(void) {
    for (int waited = 0; waited <= 100; waited++) {
        if (arrived()) return pop();
        advance(1);
    }
    ps2_error = PS2_ERR_PARITY;
    return 0;
}
bool pbuf_has_data(void) {
    return arrived();
}
uint8_t ps2_host_recv(void) {
    if (arrived()) return pop();
    ps2_error = PS2_ERR_NODATA;
    return 0;
}
void sval_tp_scale(sval_tp_scale_t *s, uint16_t cpi, int32_t x, int32_t y, int32_t *ox, int32_t *oy) {
    (void)s, (void)cpi;
    *ox = x, *oy = y;
}
void pointing_device_init_user(void) {}

/* ---- the firmware side ---- */
static int reports_motion, reports_button, reports_jump;

static void reset_all(bool resets_state, bool move) {
    q_head = q_len = 0;
    now_ms         = 2000;
    streaming = moving = false;
    self_test_done     = 0;
    packets_sent       = 0;
    args_left          = 0;
    bat_resets_state   = resets_state;
    moving             = move;
    ram_defaults();
    reports_motion = reports_button = reports_jump = 0;
}

// The main loop: one report per ms, as pointing_device_task polls.
static void run(uint32_t ms) {
    for (uint32_t i = 0; i < ms; i++) {
        report_mouse_t r = pointing_device_driver_get_report((report_mouse_t){0});
        if (r.buttons) reports_button++;
        if (r.x || r.y) reports_motion++;
        if (abs(r.x) > 10 || abs(r.y) > 10) reports_jump++;
        advance(1);
    }
}

static void boot(void) {
    ps2_mouse_init();
    pointing_device_init_kb();
}

static void check_set_up(void) {
    CHECK(tp_found);
    CHECK(streaming);
    CHECK(ram[0x92] == 0x15);
    CHECK(ram[0x5E] == 0x00);
    CHECK((ram[0x2C] & 0x01) == sval_tp_press_to_select());
    CHECK(sval_tp_press_to_select_confirmed(NULL));
}

// Hands off at boot: nothing reaches the PC, and the stick ends up set up and
// streaming, whether its late self-test result resets its settings or not.
static void test_boot_hands_off(void) {
    for (int resets = 0; resets <= 1; resets++) {
        reset_all(resets, false);
        boot();
        run(1500);
        CHECK(reports_button == 0);
        CHECK(reports_jump == 0);
        CHECK(reports_motion == 0);
        check_set_up();
    }
}

// Moving the stick from the moment the stream is on: every packet is reported
// (the first movement isn't lost) and none is a click or a jump.
static void test_boot_moving(void) {
    for (int resets = 0; resets <= 1; resets++) {
        reset_all(resets, true);
        boot();
        run(1000);
        CHECK(reports_button == 0);
        CHECK(reports_jump == 0);
        CHECK(packets_sent > 50);
        CHECK(reports_motion == packets_sent || reports_motion == packets_sent - 1); // the last may still be on the wire
        check_set_up();
    }
}

// The stick resets itself mid-stream (a power dip): its 0xAA 0x00 makes no
// click, and it gets its setup and stream back.
static void test_hot_reset(void) {
    for (int move = 0; move <= 1; move++) {
        reset_all(true, move);
        boot();
        run(200);
        int before = reports_motion;
        // between packets, as a reset ends one
        while (arrived())
            run(1);
        push_at(now_ms + 4, 0xAA);
        push_at(now_ms + 5, 0x00);
        streaming = false;
        ram_defaults();
        next_packet = now_ms + 400;
        run(1000);
        CHECK(reports_button == 0);
        CHECK(reports_jump == 0);
        check_set_up();
        if (move) CHECK(reports_motion > before + 50);
    }
}

// Press to select on: set at boot, and set again after the stick resets itself
// mid-stream and comes back with it off.
static void test_hot_reset_press_to_select(void) {
    reset_all(true, true);
    sval_tp_set_press_to_select(true);
    boot();
    run(200);
    CHECK(ram[0x2C] == 0x51);
    while (arrived())
        run(1);
    push_at(now_ms + 4, 0xAA);
    push_at(now_ms + 5, 0x00);
    streaming = false;
    ram_defaults();
    next_packet = now_ms + 400;
    run(1000);
    printf("reset mid-stream, press to select on: 0x2C = 0x%02X\n", ram[0x2C]);
    CHECK(ram[0x2C] == 0x51);
    CHECK(reports_button == 0);
    CHECK(reports_jump == 0);
    check_set_up();
    sval_tp_set_press_to_select(false);
    run(50);
    CHECK(ram[0x2C] == 0x50);
    check_set_up();
}

// A stray byte puts the reader out of step; a lost byte leaves a packet short;
// an overflow packet carries counts the stick couldn't send. No click, no
// jump, and the stream is back in step at once.
static void test_bad_bytes(void) {
    static const uint8_t stray[]    = {0x00, 0xFA, 0x03};
    static const uint8_t overflow[] = {0xE8, 0xFF, 0xFF};
    for (int s = 0; s < 3; s++) {
        reset_all(false, true);
        boot();
        run(100);
        while (arrived())
            run(1);
        push_at(now_ms, stray[s]);
        int sent = packets_sent, before = reports_motion;
        run(500);
        CHECK(reports_button == 0);
        CHECK(reports_jump == 0);
        CHECK(reports_motion >= before + (packets_sent - sent) - 3);
    }
    // overflow
    reset_all(false, true);
    boot();
    run(100);
    while (arrived())
        run(1);
    for (int i = 0; i < 3; i++)
        push_at(now_ms + i, overflow[i]);
    run(500);
    CHECK(reports_button == 0);
    CHECK(reports_jump == 0);
    // a packet whose last byte never comes
    reset_all(false, false);
    boot();
    run(100);
    push_at(now_ms, 0x29);
    push_at(now_ms + 1, 0x03);
    run(500);
    CHECK(reports_button == 0);
    CHECK(reports_jump == 0);
}

int main(void) {
    test_boot_hands_off();
    test_boot_moving();
    test_hot_reset();
    test_hot_reset_press_to_select();
    test_bad_bytes();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("OK\n");
    return 0;
}
