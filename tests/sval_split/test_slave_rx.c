// The half without USB's receive (platforms/chibios/drivers/serial_protocol.c,
// react_to_transaction, with SERIAL_PIO_RX_DMA), against a model of the PIO
// receive FIFO (8 bytes; a byte that finds it full is lost), the DMA channel
// (serial_vendor.c: exactly the buffer's length, then stops) and a master that
// sends a buffer as soon as it has the handshake, and the next transaction's
// ID straight after a buffer that has no reply. Time is in byte times on the
// wire (10 us at 1 Mbaud); a slave that wakes late drains the FIFO that many
// byte times after a byte arrives. A silence longer than the receive deadline
// is a mark on the wire (GAP): the deadline runs from the last byte, so a
// 248-byte updater frame that keeps coming is never cut off.
//
// Checked: a slave that wakes up to 40 byte times late gets every buffer
// longer than the FIFO intact (up to 248 bytes), and every ID after one;
// without a channel it loses bytes,
// as before the fix. The channel is armed only for a transaction with a buffer,
// before the handshake; never busy in a callback, a reply or a FIFO clear;
// stopped after a failed handshake and after a buffer cut short.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define SERIAL_PIO_RX_DMA
#include "../../platforms/chibios/drivers/serial_protocol.c"

uint8_t                  split_shmem[4096];
split_transaction_desc_t split_transaction_table[NUM_TOTAL_TRANSACTIONS];

#define GAP 0x100 // on the wire: a silence longer than the receive deadline

static uint16_t wire[1024];
static unsigned wire_head, wire_tail;
static uint8_t  fifo[8];
static unsigned fifo_n;
static unsigned late; // the slave's wake latency, byte times
static unsigned lost; // bytes that found the FIFO full
static bool     chan; // the slave has a DMA channel
static bool     busy; // the channel is armed and has bytes still to take
static uint8_t *dma_dst;
static size_t   dma_left;
static unsigned arms, disarms;
static bool     fail_next_send;

typedef struct {
    uint8_t id;
    uint8_t sent; // buffer bytes the master gets onto the wire (fewer: cut short)
    uint8_t junk; // a stray byte follows the ID (the link out of step)
} step_t;
static const step_t *script;
static unsigned      script_n, cur;
static enum { M_IDLE, M_HANDSHAKE, M_REPLY } master;
static unsigned got[NUM_TOTAL_TRANSACTIONS], replies;

static void put(uint16_t b) {
    assert(wire_tail < sizeof(wire) / sizeof(wire[0]));
    wire[wire_tail++] = b;
}
static uint8_t pattern(uint8_t id, unsigned i) {
    return (uint8_t)(id * 16U + i + 1U);
}
static unsigned junk_at, out_of_step;
static void     put_id(void) {
    put(script[cur].id);
    junk_at = UINT32_MAX;
    if (script[cur].junk) junk_at = wire_tail, put(0xEE);
}
static void master_next(void) {
    if (++cur < script_n) {
        put_id();
        master = M_HANDSHAKE;
    } else {
        master = M_IDLE;
    }
}

// n byte times on the wire, stopping at a silence.
static void advance(unsigned n) {
    while (n-- && wire_head < wire_tail && wire[wire_head] != GAP) {
        uint8_t b = (uint8_t)wire[wire_head++];
        if (busy) {
            *dma_dst++ = b;
            busy       = --dma_left != 0;
        } else if (fifo_n < sizeof(fifo)) {
            fifo[fifo_n++] = b;
        } else {
            lost++;
        }
    }
}
// The next thing on the wire is a silence (consumed) or nothing at all.
static bool silent(void) {
    if (wire_head < wire_tail && wire[wire_head] == GAP) {
        wire_head++;
        return true;
    }
    return wire_head == wire_tail;
}

// ---- serial_vendor.c, as the slave uses it ----
void serial_transport_set_timeout_ms(uint32_t ms) {
    (void)ms;
}
void serial_transport_rx_idle(void) {}
void serial_transport_driver_clear(void) {
    assert(!busy);
    fifo_n = 0;
    // The slave refused the transaction with the stray byte: the master hears
    // no handshake, gives up and goes on.
    if (master == M_HANDSHAKE && junk_at != UINT32_MAX && wire_head > junk_at) {
        put(GAP);
        master_next();
    }
}
bool serial_transport_rx_waiting(void) {
    if (fifo_n) out_of_step++;
    return fifo_n != 0;
}
static bool receive(uint8_t *dst, size_t size, bool forever) {
    size_t read = 0;
    while (read < size) {
        if (fifo_n == 0) {
            if (wire_head == wire_tail) return false; // the script is over
            if (silent() && !forever) return false;   // the deadline
            advance(1 + late);                        // a byte, then the late wake
            continue;
        }
        *dst++ = fifo[0];
        memmove(fifo, fifo + 1, --fifo_n);
        read++;
    }
    return true;
}
bool serial_transport_receive(uint8_t *dst, const size_t size) {
    return receive(dst, size, false);
}
bool serial_transport_receive_blocking(uint8_t *dst, const size_t size) {
    return receive(dst, size, true);
}
bool serial_transport_rx_dma_arm(uint8_t *dst, size_t size) {
    assert(!busy);
    if (!chan || size == 0) return false;
    arms++;
    dma_dst  = dst;
    dma_left = size;
    busy     = true;
    // The DREQ is already up for any byte waiting in the FIFO.
    while (busy && fifo_n) {
        *dma_dst++ = fifo[0];
        memmove(fifo, fifo + 1, --fifo_n);
        busy = --dma_left != 0;
    }
    return true;
}
void serial_transport_rx_dma_disarm(void) {
    disarms++;
    busy = false;
}
bool serial_transport_rx_dma_wait(void) {
    while (busy) {
        if (silent()) {
            busy = false;
            return false;
        }
        advance(1);
    }
    return true;
}
bool serial_transport_send(const uint8_t *src, const size_t size) {
    if (fail_next_send) { // lost: the master hears nothing, gives up, goes on
        fail_next_send = false;
        put(GAP);
        master_next();
        return false;
    }
    const step_t                   *s = &script[cur];
    const split_transaction_desc_t *t = &split_transaction_table[s->id];
    if (master == M_HANDSHAKE) {
        assert(size == 1 && src[0] == (s->id ^ NUM_TOTAL_TRANSACTIONS));
        for (unsigned i = 0; i < s->sent; i++)
            put(pattern(s->id, i));
        if (s->sent < t->initiator2target_buffer_size) {
            put(GAP); // cut short: the master gives up
            master_next();
        } else if (t->target2initiator_buffer_size) {
            master = M_REPLY;
        } else {
            master_next(); // the next ID follows the buffer at once
        }
    } else {
        assert(master == M_REPLY && !busy);
        assert(size == t->target2initiator_buffer_size);
        replies++;
        master_next();
    }
    return true;
}
void serial_transport_driver_slave_init(void) {}
void serial_transport_driver_master_init(void) {}

// ---- the transactions ----
static void check_buffer(uint8_t n, const void *buf, uint8_t id) {
    assert(!busy); // the updater programs flash in callbacks: no DMA running
    const uint8_t *b = buf;
    for (unsigned i = 0; i < n; i++)
        if (b[i] != pattern(id, i)) return; // misframed: not counted
    got[id]++;
}
static void cb_ping(uint8_t n, const void *b, uint8_t m, void *r) {
    (void)m, (void)r, check_buffer(n, b, PUT_PING);
}
static void cb_rgb(uint8_t n, const void *b, uint8_t m, void *r) {
    (void)m, (void)r, check_buffer(n, b, PUT_RGB);
}
static void cb_state(uint8_t n, const void *b, uint8_t m, void *r) {
    (void)n, (void)b, (void)m, (void)r, assert(!busy), got[GET_STATE]++;
}
static void cb_short(uint8_t n, const void *b, uint8_t m, void *r) {
    (void)m, (void)r, check_buffer(n, b, PUT_SHORT);
}
static void cb_page(uint8_t n, const void *b, uint8_t m, void *r) {
    (void)m, (void)r, check_buffer(n, b, PUT_PAGE);
}

static void setup(void) {
    static const struct {
        uint8_t          i2t, t2i;
        slave_callback_t cb;
    } shape[NUM_TOTAL_TRANSACTIONS] = {
        [PUT_PING] = {25, 0, cb_ping}, [PUT_RGB] = {16, 0, cb_rgb}, [GET_STATE] = {0, 4, cb_state}, [PUT_SHORT] = {4, 2, cb_short}, [PUT_PAGE] = {248, 2, cb_page},
    };
    uint16_t off = 0;
    for (unsigned i = 0; i < NUM_TOTAL_TRANSACTIONS; i++) {
        split_transaction_table[i] = (split_transaction_desc_t){shape[i].i2t, off, shape[i].t2i, (uint16_t)(off + 256), shape[i].cb};
        off                        = (uint16_t)(off + 512);
    }
}

// Runs the script through the slave's loop (SlaveThread).
static void run(const step_t *s, unsigned n, unsigned late_, bool chan_) {
    memset(got, 0, sizeof(got));
    wire_head = wire_tail = fifo_n = lost = arms = disarms = replies = 0;
    busy = fail_next_send = false;
    late = late_, chan = chan_;
    script = s, script_n = n, cur = 0;
    out_of_step = 0;
    put_id();
    master = M_HANDSHAKE;
    for (int guard = 0; guard < 1000 && !(wire_head == wire_tail && fifo_n == 0); guard++) {
        if (!react_to_transaction()) serial_transport_driver_clear();
    }
    assert(!busy);
}

static const step_t mix[] = {
    {PUT_PING, 25, 0}, {PUT_RGB, 16, 0}, {GET_STATE, 0, 0}, {PUT_PING, 25, 0}, {PUT_SHORT, 4, 0}, {PUT_RGB, 16, 0}, {PUT_RGB, 16, 0}, {PUT_PING, 25, 0}, {PUT_PAGE, 248, 0}, {PUT_PAGE, 248, 0},
};
#define N(a) (sizeof(a) / sizeof((a)[0]))

int main(void) {
    setup();

    // On time, either way: everything arrives.
    run(mix, N(mix), 0, false);
    assert(lost == 0 && got[PUT_PING] == 3 && got[PUT_RGB] == 3 && got[GET_STATE] == 1 && got[PUT_SHORT] == 1 && got[PUT_PAGE] == 2 && replies == 4);

    // 12 byte times late (120 us; deep idle's low clock). By interrupt, the
    // buffers longer than the FIFO lose bytes (the failure this fixes)...
    run(mix, N(mix), 12, false);
    assert(lost > 0 && got[PUT_PING] < 3);
    // ...by DMA, every buffer and every ID after one arrives, and the
    // channel is armed once per transaction with a buffer (not GET_STATE).
    for (unsigned l = 0; l <= 40; l++) {
        run(mix, N(mix), l, true);
        assert(lost == 0 && got[PUT_PING] == 3 && got[PUT_RGB] == 3 && got[GET_STATE] == 1 && got[PUT_SHORT] == 1 && got[PUT_PAGE] == 2 && replies == 4);
        assert(arms == N(mix) - 1 && disarms == 0);
    }

    // The handshake is lost: the channel armed for it is stopped, and the
    // next transactions go through.
    static const step_t hs[] = {{PUT_PING, 25, 0}, {PUT_RGB, 16, 0}, {PUT_PING, 25, 0}};
    for (unsigned l = 0; l <= 12; l += 12) {
        memset(got, 0, sizeof(got));
        wire_head = wire_tail = fifo_n = lost = arms = disarms = replies = 0;
        late = l, chan = true, busy = false;
        script = hs, script_n = N(hs), cur = 0;
        put_id();
        master         = M_HANDSHAKE;
        fail_next_send = true;
        for (int guard = 0; guard < 100 && !(wire_head == wire_tail && fifo_n == 0); guard++)
            if (!react_to_transaction()) serial_transport_driver_clear();
        assert(!busy && disarms == 1 && arms == 3);
        assert(got[PUT_PING] == 1 && got[PUT_RGB] == 1 && lost == 0);
    }

    // A buffer cut short (the master gave up): the receive fails at the
    // deadline with the channel stopped, nothing of it reaches a callback,
    // and the next transaction is received whole.
    static const step_t cut[] = {{PUT_PING, 10, 0}, {PUT_RGB, 16, 0}, {PUT_PING, 0, 0}, {PUT_SHORT, 4, 0}, {PUT_PING, 25, 0}};
    run(cut, N(cut), 12, true);
    assert(got[PUT_PING] == 1 && got[PUT_RGB] == 1 && got[PUT_SHORT] == 1 && replies == 1 && lost == 0);

    // A stray byte after an ID (the link out of step), already in the FIFO
    // when the buffer would be armed: no handshake, no channel armed, nothing
    // of it reaches a callback, and the next transactions go through.
    static const step_t stray[] = {{PUT_RGB, 16, 0}, {PUT_PING, 25, 1}, {PUT_RGB, 16, 0}, {PUT_PAGE, 248, 0}};
    run(stray, N(stray), 12, true);
    assert(out_of_step == 1 && arms == 3 && got[PUT_RGB] == 2 && got[PUT_PING] == 0 && got[PUT_PAGE] == 1 && lost == 0);

    printf("test_slave_rx: ok\n");
    return 0;
}
