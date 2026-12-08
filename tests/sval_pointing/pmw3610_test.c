// pmw3610.c against a simulated PMW3610: the three-wire framing (mode 3, MSB first, SDIO
// turned around for reads), the datasheet gaps between transactions, the start sequence,
// CPI steps and the RES_STEP write, and burst parsing.
#include <stdio.h>
#include <string.h>
#include "pmw3610_test_hal.h"
#include "pmw3610.h"
#include "pointing_squal.h"
#include <stdlib.h>

enum { H_RELEASED, H_LOW, H_HIGH };
static uint8_t host[32];
static int     dev_drive = -1; // the sensor driving SDIO
static long    now_us;
static int     contention, timing_faults, clockless_writes;

static struct {
    bool    sel, sck;
    int     bits;
    uint8_t addr, out, wdata;
    bool    reading, writing, bursting;
    int     burst_i;
    uint8_t burst[PMW3610_BURST_MAX_LEN];
    uint8_t page0[0x80], page1[0x80];
    bool    page1_sel, clk_on;
    long    obs_clear_at; // OBSERVATION written 0 at this time (-1: not)
    long    last_end;     // when the last transaction ended
    bool    last_was_write;
    long    sel_at, first_edge_at;
    long    addr_done_at;
    int     resets;
    bool    dead; // answers nothing (SDIO floats)
} s;

static bool line(pin_t p) {
    if (p == GP27 && dev_drive >= 0) {
        if (host[GP27] != H_RELEASED) contention++;
        return dev_drive;
    }
    return host[p] != H_LOW; // high or pull-up
}

static void sensor_reset_regs(void) {
    memset(s.page0, 0, sizeof(s.page0));
    memset(s.page1, 0, sizeof(s.page1));
    s.page0[0x00] = 0x3E;
    s.page0[0x01] = 0x01;
    s.page0[0x3F] = 0xC1;
    s.page0[0x11] = 0x0D; // datasheet default
    s.page0[0x2D] = 0x0F;
    s.page1[0x05] = 0x04; // 800 CPI
    s.page1_sel   = false;
    s.clk_on      = false;
}

static uint8_t reg_read(uint8_t a) {
    if (a == 0x2D) {
        // OBSERVATION: bits come back 10 ms after being cleared.
        if (s.obs_clear_at >= 0 && now_us - s.obs_clear_at < 10000) return 0x00;
        return 0x0F;
    }
    return s.page1_sel && a != 0x7F ? s.page1[a] : s.page0[a];
}

static void reg_write(uint8_t a, uint8_t v) {
    if (a == 0x3A && v == 0x5A) {
        s.resets++;
        sensor_reset_regs();
        s.obs_clear_at = -1;
        return;
    }
    if (a == 0x41) {
        s.clk_on = v == 0xBA;
        return;
    }
    if (!s.clk_on) clockless_writes++; // other writes need the SPI clock request first
    if (a == 0x7F) {
        s.page1_sel = v == 0xFF;
        return;
    }
    if (a == 0x2D && !s.page1_sel) {
        s.obs_clear_at = now_us;
        return;
    }
    if (s.page1_sel)
        s.page1[a] = v;
    else if (a != 0x00 && a != 0x3F && a != 0x01)
        s.page0[a] = v;
}

static void sensor_update(void) {
    if (s.dead) return;
    bool sel = !line(GP25), sck = line(GP26);
    if (sel && !s.sel) {
        // tSWW/tSWR after a write, tSRR/tSRW after a read.
        if (s.last_end && now_us - s.last_end < (s.last_was_write ? 30 : 1)) timing_faults++;
        s.bits = 0, s.addr = 0, s.reading = s.writing = s.bursting = false;
        s.sel_at = now_us, s.first_edge_at = -1;
    }
    if (!sel && s.sel) {
        if (s.writing && s.bits == 9 && now_us - s.addr_done_at < 10) timing_faults++; // tSCLK-NCS after a write
        s.last_end       = now_us;
        s.last_was_write = s.writing;
        dev_drive        = -1;
    }
    if (sel && !sck && s.sck && s.first_edge_at < 0) {
        s.first_edge_at = now_us;
        if (now_us - s.sel_at < 1) timing_faults++; // tNCS-SCLK
    }
    if (sel && sck && !s.sck && s.writing && s.bits < 8) {
        s.wdata = (s.wdata << 1) | line(GP27);
        if (++s.bits == 8) {
            reg_write(s.addr & 0x7F, s.wdata);
            s.bits         = 9;
            s.addr_done_at = now_us;
        }
    } else if (sel && sck && !s.sck && !s.reading && !s.writing && s.bits < 8) {
        s.addr = (s.addr << 1) | line(GP27);
        if (++s.bits == 8) {
            s.bits         = 0;
            s.addr_done_at = now_us;
            if (s.addr & 0x80) {
                s.writing = true;
                s.wdata   = 0;
            } else if (s.addr == 0x12) {
                s.reading  = true;
                s.bursting = true;
                s.burst_i  = 0;
                s.out      = s.burst[0];
            } else {
                s.reading = true;
                s.out     = reg_read(s.addr);
            }
        }
    } else if (sel && !sck && s.sck && s.reading) {
        if (s.bits == 0 && s.burst_i == 0 && now_us - s.addr_done_at < 4) timing_faults++; // tSRAD
        if (s.bits == 8) {
            if (!s.bursting) {
                s.reading = false;
                dev_drive = -1;
                s.sel = sel, s.sck = sck;
                return;
            }
            s.bits = 0;
            s.out  = ++s.burst_i < PMW3610_BURST_MAX_LEN ? s.burst[s.burst_i] : 0;
        }
        dev_drive = (s.out >> (7 - s.bits++)) & 1;
    }
    s.sel = sel;
    s.sck = sck;
}

void pin_release(pin_t p) {
    host[p] = H_RELEASED;
    sensor_update();
}
void pin_drive(pin_t p, bool high) {
    host[p] = high ? H_HIGH : H_LOW;
    sensor_update();
}
void pin_set(pin_t p, bool high) {
    if (host[p] == H_RELEASED) contention += 1000; // pin_set needs an output
    pin_drive(p, high);
}
bool pin_read(pin_t p) {
    return line(p);
}
void p3610_wait_us(uint32_t us) {
    while (us--) {
        now_us++;
        sensor_update();
    }
}

static int failures;
#define CHECK(c)                                               \
    do {                                                       \
        if (!(c)) {                                            \
            printf("FAIL %s:%d %s\n", __func__, __LINE__, #c); \
            failures++;                                        \
        }                                                      \
    } while (0)

static void fresh(void) {
    memset(host, H_RELEASED, sizeof(host));
    memset(&s, 0, sizeof(s));
    dev_drive  = -1;
    now_us     = 0;
    contention = timing_faults = clockless_writes = 0;
    s.obs_clear_at                                = -1;
    sensor_reset_regs();
}

static void cpi_steps(void) {
    CHECK(pmw3610_cpi_to_step(0) == 1);
    CHECK(pmw3610_cpi_to_step(200) == 1);
    CHECK(pmw3610_cpi_to_step(299) == 1);
    CHECK(pmw3610_cpi_to_step(300) == 2);
    CHECK(pmw3610_cpi_to_step(800) == 4);
    CHECK(pmw3610_cpi_to_step(1200) == 6);
    CHECK(pmw3610_cpi_to_step(3200) == 16);
    CHECK(pmw3610_cpi_to_step(4800) == 16);
    CHECK(pmw3610_cpi_to_step(16000) == 16);
    CHECK(pmw3610_step_to_cpi(16) == 3200);
    CHECK(pmw3610_step_to_cpi(0x60 | 4) == 800); // the invert bits are not CPI
    // Every DPI choice up to the sensor's top is a whole step (svalboard.c dpi_choices).
    const uint16_t choices[] = {200, 400, 600, 800, 1200, 1600, 2400, 3200};
    for (unsigned i = 0; i < sizeof(choices) / sizeof(choices[0]); i++)
        CHECK(pmw3610_step_to_cpi(pmw3610_cpi_to_step(choices[i])) == choices[i]);
}

// The mount's turn: the PMW33xx trackball gives x = -dY, y = -dX (trackball/trackball.c); the
// PMW3610's X runs the other way on the same mount (checked with a ball), so only x differs.
static void orientation(void) {
    pmw3610_burst_t b = {.motion = 0x80, .dx = 5, .dy = -3};
    int16_t         x, y;
    pmw3610_orient(&b, &x, &y);
    CHECK(x == -3 && y == -5);
    int16_t pmw33xx_x = (int16_t)-b.dy, pmw33xx_y = (int16_t)-b.dx;
    CHECK(x == -pmw33xx_x && y == pmw33xx_y);
    b.dx = -2048;
    b.dy = 2047;
    pmw3610_orient(&b, &x, &y);
    CHECK(x == 2047 && y == 2048); // the 12-bit extremes fit
}

static void burst_parsing(void) {
    pmw3610_burst_t b;
    const uint8_t   still[4] = {0x00, 0, 0, 0};
    CHECK(!pmw3610_parse_burst(still, &b));
    const uint8_t small[4] = {0x80, 0x05, 0xFB, 0x0F}; // dx +5, dy 0xFFB = -5
    CHECK(pmw3610_parse_burst(small, &b) && b.dx == 5 && b.dy == -5);
    const uint8_t big[4] = {0x80, 0xFF, 0x00, 0x78}; // dx 0x7FF = 2047, dy 0x800 = -2048
    CHECK(pmw3610_parse_burst(big, &b) && b.dx == 2047 && b.dy == -2048);
    const uint8_t neg1[4] = {0x80, 0xFF, 0xFF, 0xFF};
    CHECK(pmw3610_parse_burst(neg1, &b) && b.dx == -1 && b.dy == -1);
}

static void reads_and_ids(void) {
    fresh();
    CHECK(pmw3610_read(0x00) == 0x3E);
    CHECK(pmw3610_read(0x3F) == 0xC1);
    CHECK(pmw3610_read(0x01) == 0x01);
    CHECK(contention == 0 && timing_faults == 0);
    CHECK(host[GP27] == H_RELEASED && host[GP25] == H_HIGH);
}

static void start_sequence(void) {
    fresh();
    s.page0[0x11] = 0x42; // something left over: the reset puts it back
    CHECK(pmw3610_start(1600, false) == PMW3610_START_OK);
    CHECK(s.resets == 1);
    CHECK(s.page0[0x11] == PMW3610_PERFORMANCE_AWAKE); // rest modes off by default
    CHECK(s.page0[0x1B] == 0x04 && s.page0[0x1C] == 0x04 && s.page0[0x1D] == 0x0F);
    CHECK(s.page1[0x05] == 8); // 1600 / 200
    CHECK(!s.page1_sel);       // page 0 again
    CHECK(!s.clk_on);          // clock request off again
    CHECK(clockless_writes == 0 && contention == 0 && timing_faults == 0);
    CHECK(pmw3610_read_res_step() == 8);
    CHECK(clockless_writes == 0 && contention == 0 && timing_faults == 0);
    fresh();
    CHECK(pmw3610_start(800, true) == PMW3610_START_OK);
    CHECK(s.page0[0x11] == PMW3610_PERFORMANCE_REST);
    pmw3610_set_rest(false);
    CHECK(s.page0[0x11] == PMW3610_PERFORMANCE_AWAKE);
    CHECK(clockless_writes == 0 && contention == 0 && timing_faults == 0);
}

static void start_failures(void) {
    fresh();
    s.dead = true; // nothing answers: SDIO floats up, 0xFF
    CHECK(pmw3610_start(800, false) == PMW3610_START_NO_ID);
    CHECK(host[GP27] == H_RELEASED);
}

static void cpi_keeps_invert_bits(void) {
    fresh();
    CHECK(pmw3610_start(800, false) == PMW3610_START_OK);
    s.page1[0x05] |= 0x60;
    uint8_t back = 0;
    CHECK(pmw3610_set_cpi(3200, &back));
    CHECK(back == (0x60 | 16) && s.page1[0x05] == (0x60 | 16));
    CHECK(pmw3610_set_cpi(16000, &back) && (back & 0x1F) == 16);
    CHECK(pmw3610_set_cpi(200, &back) && (back & 0x1F) == 1);
    CHECK(clockless_writes == 0 && contention == 0 && timing_faults == 0);
}

static void burst_read(void) {
    fresh();
    const uint8_t frame[7] = {0x80, 0x10, 0xF0, 0x0F, 0x40, 0x01, 0x23}; // dx +16, dy 0xFF0 = -16
    memcpy(s.burst, frame, sizeof(frame));
    uint8_t buf[4];
    pmw3610_burst(buf, sizeof(buf));
    CHECK(memcmp(buf, frame, 4) == 0);
    pmw3610_burst_t b;
    CHECK(pmw3610_parse_burst(buf, &b) && b.dx == 16 && b.dy == -16);
    CHECK(contention == 0 && timing_faults == 0);
    long t0 = now_us;
    pmw3610_burst(buf, sizeof(buf));
    printf("burst of 4: %ld us\n", now_us - t0);
    CHECK(now_us - t0 < 120);
}

// The burst run on into SQUAL and the shutter (Sval 0x39), and what the 0x39 read keeps: the
// Motion byte's MOT bit only (a PMW3610 at rest reads 0x09; bit 3 is not a lift bit here).
static void quality_burst(void) {
    fresh();
    const uint8_t frame[7] = {0x89, 0x02, 0x00, 0x00, 0x8A, 0x00, 0x14}; // as the Mule reads it, ball resting
    memcpy(s.burst, frame, sizeof(frame));
    uint8_t buf[PMW3610_BURST_QUALITY_LEN];
    pmw3610_burst(buf, sizeof(buf));
    CHECK(memcmp(buf, frame, sizeof(frame)) == 0);
    sval_squal_read_t q;
    pmw3610_quality_read(buf, &q);
    CHECK(q.motion == 0x80 && q.squal == 0x8A && q.shutter == 0x14);
    CHECK(q.rawsum == 0 && q.rawmax == 0 && q.rawmin == 0);
    const uint8_t rest[7] = {0x09, 0, 0, 0, 0x60, 0x01, 0x02};
    pmw3610_quality_read(rest, &q);
    CHECK(q.motion == 0 && q.squal == 0x60 && q.shutter == 0x102); // no motion, never "lifted"
    CHECK(contention == 0 && timing_faults == 0);
}

// The Mule's capture (a fast spin): reports every 4 ms, each with 4 ms of motion, read on a
// 2425 us loop, so they leave 2.4 or 4.8 ms apart. Unpaced, the loop's output swings between
// a whole report and nothing; paced, every loop gets its share and nothing is lost or added.
static void pacing(void) {
    const uint32_t loop = 2425, period = 4000;
    const int16_t  per_report = 75; // counts in one report, the capture's steady spin
    for (int paced = 0; paced < 2; paced++) {
        pmw3610_pace_t p;
        pmw3610_pace_init(&p, 0);
        uint32_t next_report = 1000, t = 0;
        long     sent = 0, made = 0;
        int      lo = 1 << 30, hi = 0;
        bool     pending = false;
        for (int i = 0; i < 400; i++, t += loop) {
            while (next_report <= t) { // the MOTION line is low from the report on
                pending = true;
                next_report += period;
            }
            int16_t x = 0, y = 0;
            if (pending && i < 300) { // a read: one report (the sensor holds the newest)
                pending = false;
                made += per_report;
                if (paced) {
                    pmw3610_pace_report(&p, t, 0, per_report);
                } else {
                    y = per_report;
                }
            }
            if (paced) pmw3610_pace_take(&p, t, &x, &y);
            sent += y;
            if (i >= 20 && i < 280) { // steady spin
                if (y < lo) lo = y;
                if (y > hi) hi = y;
            }
        }
        printf("pacing %s: per loop %d to %d counts, %ld sent of %ld\n", paced ? "on" : "off", lo, hi, sent, made);
        CHECK(sent == made);
        if (paced) {
            CHECK(lo >= 40 && hi <= 52); // about 75 * 2425 / 4000 = 45 every loop
        } else {
            CHECK(lo == 0 && hi == per_report);
        }
    }
    // The first report after a pause goes out at once, whole.
    pmw3610_pace_t p;
    pmw3610_pace_init(&p, 0);
    int16_t x, y;
    pmw3610_pace_report(&p, 500000, -30, 12);
    CHECK(pmw3610_pace_take(&p, 500000, &x, &y) && x == -30 && y == 12);
    CHECK(!pmw3610_pace_take(&p, 502425, &x, &y) && x == 0 && y == 0);
    // A report 4 ms later is spread up to the one after: never late by more than a period.
    pmw3610_pace_report(&p, 504000, 0, 80);
    long     sum = 0;
    uint32_t t   = 504000;
    for (int i = 0; i < 4; i++, t += 2425) {
        pmw3610_pace_take(&p, t, &x, &y);
        sum += y;
        if (t >= 504000 + p.period_us) CHECK(sum == 80);
    }
    CHECK(sum == 80);
    // Big reports don't overflow (12-bit deltas at most, a few queued).
    pmw3610_pace_init(&p, 0);
    pmw3610_pace_report(&p, 1000, 2047, -2048);
    pmw3610_pace_report(&p, 5000, 2047, -2048);
    pmw3610_pace_take(&p, 20000, &x, &y);
    CHECK(x == 4094 && y == -4096);
}

int main(void) {
    cpi_steps();
    orientation();
    burst_parsing();
    reads_and_ids();
    start_sequence();
    start_failures();
    cpi_keeps_invert_bits();
    burst_read();
    quality_burst();
    pacing();
    printf(failures ? "%d FAILED\n" : "pmw3610 OK\n", failures);
    return failures != 0;
}
