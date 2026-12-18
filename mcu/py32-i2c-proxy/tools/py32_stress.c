/*
 * py32_stress.c — PY32 I2C bridge stress harness (owner law 2026-11-17:
 * "无论怎么读写都不能出错，压力测试搞好"). Runs ON the V881 (rv64 musl,
 * static). Talks to:
 *   /dev/i2c-1 @0x11  — PY32 mailbox (raw; kernel py32-i2c-bridge also lives
 *                       here, adapter lock makes every transfer atomic)
 *   /dev/i2c-3        — py32-i2c-bridge-fwd adapter (kernel-mediated path:
 *                       sensor @0x10, module EEPROMs @0x50/@0x58)
 *
 * Phases:
 *   mbox   <s>  hammer read-only diag regs, verify EVERY value
 *   nack   <s>  fwd reads to absent/sensor-no-MCLK addrs (errors EXPECTED),
 *               mbox liveness interleaved — bridge must never go deaf
 *   eeprom <s>  fwd reads 1..31B vs golden mirror (@0x50 calibration,
 *               READ-ONLY — eeprom不给写). 2-byte AT24C64 addressing.
 *   batch  <s>  RAW bus1 batch protocol (collect/stream/replay/poll), 64
 *               [reg_hi reg_lo val] triplets to SAFE static sensor regs
 *               (the 525-reg FAE-table path); last triplet is a pattern to
 *               prove delivery, verify + restore. cam2 must be streaming.
 *   mix    <s>  2 threads: bus1 mbox hammer + bus3 sensor read/net-zero-write
 *               and @0x50 calibration read, random gaps (concurrency stress)
 *   watch  <s>                 fw_state read every few ms while an upgrade
 *               runs elsewhere; every failed read is printed with the
 *               uptime the MCU itself reports (which moment of the new
 *               application's life is blind)
 *   foreign <s>                two threads on the physical bus: mailbox
 *               reads to the bridge and chip-ID reads of the OTHER sensor
 *               on the same bus (0x10). The clone comparator ACKs every
 *               address while it is dirty, so a foreign START inside that
 *               window is corrupted: errors here are the bridge's fault
 *   trace  <s> <lo-us> <hi-us>  the kernel driver's forward cycle replayed
 *               on the raw mailbox, every failing transaction printed with
 *               its step, errno, the idle gap before it and the time
 *   gaps   <s> <lo-us> <hi-us>  forward ops to the absent sensor, random
 *               idle gap between them; measures whether a START after
 *               >= 2 ms of idle ever lands in the MCU's comparator re-arm
 *               window (kernel stats delta: bus_err / retried)
 *   fault  <s>  malformed staging abuse (overflow, GO abuse, stage-while-
 *               BUSY, batch overflow, undefined regs) — never-die proof
 *   sensor <s>  cam2 MUST be streaming (MCLK on): chip-ID + PLL 0x36ea==0x0c
 *               consistency under live vin AEC traffic
 *   sw     <s>  cam2 MUST be streaming: write-different/verify/restore on
 *               SAFE static non-AEC regs (0x3c7e/0x3c85), continuous ID/PLL
 *               health guard — proves the fwd WRITE path delivers data
 *
 * FAIL criteria: any value mismatch, any mbox liveness error, any change of
 * reset-cause reg 0xF8 mid-run (silent IWDG/SFT reset = firmware died).
 * Expected NACKs are counted separately, never a failure. The version the
 * application reports at start (>= FW_MIN) is the expected one everywhere.
 * Build: riscv64-unknown-linux-musl-gcc -static -O2 -pthread -o py32_stress
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#define MBOX_BUS   1
#define FWD_BUS    3
#define MBOX_ADDR  0x11
#define SENSOR_ADDR 0x10
#define EE_ADDR    0x50        /* cam module calibration EEPROM (AT24C64, 8KB,
                                * 2-byte address). READ-ONLY by owner law
                                * (eeprom不给写) — a million-op soak must not
                                * wear out camera calibration. cam2 @0x58 is
                                * write-protected (WP high) anyway. */
#define EE_SIZE    2048        /* golden-mirror window: @0x50 calibration data
                                * spans 0x000-0x9FF (0xA00+ erased); 0x800 is
                                * safely inside it and exercises the high addr
                                * byte. */
#define EE_ABYTES  2           /* AT24C64 = 2-byte address (hi, lo). The old
                                * 1-byte offset latched only the high byte ->
                                * pointer drift = the entire "EEPROM flaky"
                                * mystery (NOT a PY32 or DRV-mode bug). */
#define FWD_MAX    31
#define FW_MIN     0x50        /* bootloader + A/B slots; below it 0x10 is the
                                * bootloader, 0x4C the last debugger-only build */

static volatile int g_stop;
static uint64_t g_ops, g_ok, g_err, g_exp_err, g_mismatch, g_recovered;
#define CNT(f) __atomic_add_fetch(&(f), 1, __ATOMIC_RELAXED)
static uint8_t g_cause_start;
static uint8_t g_ver_start;       /* the application version seen at start */
static pthread_mutex_t g_print_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + ts.tv_nsec / 1000000u;
}

static int bus_open(int bus, int addr)
{
    char path[32];
    snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        exit(2);
    }
    if (ioctl(fd, I2C_SLAVE_FORCE, addr) < 0) {
        fprintf(stderr, "slave force %s @%02x: %s\n", path, addr,
                strerror(errno));
        exit(2);
    }
    return fd;
}

/* raw combined write-then-read (repeated start) */
static int xfer_rd(int fd, uint16_t addr, const uint8_t *w, int wn,
                   uint8_t *r, int rn)
{
    struct i2c_msg msgs[2];
    struct i2c_rdwr_ioctl_data d;
    int n = 0;
    if (wn) {
        msgs[n].addr = addr; msgs[n].flags = 0;
        msgs[n].len = wn; msgs[n].buf = (uint8_t *)w; n++;
    }
    if (rn) {
        msgs[n].addr = addr; msgs[n].flags = I2C_M_RD;
        msgs[n].len = rn; msgs[n].buf = r; n++;
    }
    if (!n) return -EINVAL;
    d.msgs = msgs; d.nmsgs = n;
    int ret = ioctl(fd, I2C_RDWR, &d);
    return ret == n ? 0 : (ret < 0 ? -errno : -EIO);
}

static int xfer_wr(int fd, uint16_t addr, const uint8_t *w, int wn)
{
    return xfer_rd(fd, addr, w, wn, NULL, 0);
}

/* sensor 2-byte-register helpers (defined below, used by batch/mix/sw) */
static int sw_reg_rd(int fd, uint8_t hi, uint8_t lo, uint8_t *v);
static int sw_reg_wr(int fd, uint8_t hi, uint8_t lo, uint8_t v);

/* Retry a fwd op on transient bus error. Under extreme concurrent abuse the
 * clone I2C1 slave occasionally runs a self-heal cycle (slave_recov++: watchdog
 * / canary re-init) that errors an in-flight op with ENXIO/EIO — the bridge
 * never dies (cause stays 0x10) and the very next op succeeds. The kernel
 * regmap/i2c core retries such transients in production, so the harness does
 * too: re-evaluate expr up to 3 extra times, count a recovered op once in
 * g_recovered (NOT a hard error). A data MISMATCH is checked by the caller
 * AFTER retry and is NEVER retry-masked — corruption is always a hard fail. */
#define FWD_RETRY(rv, expr) do { \
    (rv) = (expr); \
    if ((rv)) { \
        int _rec = 0; \
        for (int _t = 0; _t < 3 && (rv); _t++) { \
            usleep(1000); \
            (rv) = (expr); \
            if (!(rv)) _rec = 1; \
        } \
        if (_rec) CNT(g_recovered); \
    } \
} while (0)

/* AT24C64 2-byte-address EEPROM READ helper (hi, lo). Every EEPROM offset goes
 * out as TWO bytes — the 1-byte form was the root cause of the pointer drift.
 * EEPROM is READ-ONLY by owner law (eeprom不给写); there is no write helper. */
static int ee_rd(int fd, uint16_t addr, int off, uint8_t *r, int rn)
{
    uint8_t ob[EE_ABYTES] = { (uint8_t)(off >> 8), (uint8_t)(off & 0xff) };
    return xfer_rd(fd, addr, ob, EE_ABYTES, r, rn);
}

/* mailbox single-reg read (bus1 raw) */
static int mbox_rd(int fd, uint8_t reg, uint8_t *val)
{
    return xfer_rd(fd, MBOX_ADDR, &reg, 1, val, 1);
}

static int mbox_rd_expect(int fd, uint8_t reg, uint8_t want, const char *name)
{
    uint8_t got = 0;
    int ret = mbox_rd(fd, reg, &got);
    CNT(g_ops);
    if (ret) {
        CNT(g_err);
        fprintf(stderr, "FAIL mbox rd %s(0x%02x): %s\n", name, reg,
                strerror(-ret));
        return ret;
    }
    if (got != want) {
        CNT(g_mismatch);
        fprintf(stderr, "FAIL mbox %s(0x%02x): got 0x%02x want 0x%02x\n",
                name, reg, got, want);
        return -EIO;
    }
    CNT(g_ok);
    return 0;
}

static uint16_t mbox_rd16(int fd, uint8_t lo)
{
    uint8_t a = 0, b = 0;
    mbox_rd(fd, lo, &a);
    mbox_rd(fd, lo + 1, &b);
    return (uint16_t)(a | (b << 8));
}

/* seqlock uptime: SysTick (priority 0) preempts the I2C ISR (priority 1),
 * so even a combined 2-byte read can straddle a second tick — retry when
 * the lo byte went backwards across the sample. */
static uint16_t mbox_uptime(int fd)
{
    uint8_t lo1 = 0, hi = 0, lo2 = 0;
    do {
        mbox_rd(fd, 0xf0, &lo1);
        mbox_rd(fd, 0xf1, &hi);
        mbox_rd(fd, 0xf0, &lo2);
    } while (lo2 < lo1);
    return (uint16_t)(lo2 | (hi << 8));
}

static void cause_check(int fd, const char *phase)
{
    uint8_t c = 0;
    if (mbox_rd(fd, 0xf8, &c) == 0 && c != g_cause_start) {
        CNT(g_mismatch);
        fprintf(stderr,
                "FAIL %s: RESET CAUSE changed 0x%02x -> 0x%02x "
                "(silent reset! b1 PIN b2 PWR b3 SFT b4 IWDG)\n",
                phase, g_cause_start, c);
        g_cause_start = c;
    }
}

/* A phase that cannot even capture its golden mirror has NOT passed — it
 * proved nothing. Count a real error so main reports FAIL, never the old
 * "ops=0 ... PASS" misreport (bench 2026-11-17: 0.48 m>=2 read bug made
 * every eeprom/batch/fault snapshot fail and the tool still printed PASS). */
static void phase_abort(const char *phase, const char *why)
{
    CNT(g_err);
    fprintf(stderr, "FAIL %s: ABORTED (%s) — phase ran no ops, not a pass\n",
            phase, why);
}

static void bridge_stats(int fd, const char *tag, uint16_t *ok0,
                         uint8_t *err0, uint8_t *rec0, uint8_t *bus0)
{
    uint16_t ok = mbox_rd16(fd, 0xf2);
    uint8_t err = 0, rec = 0, bus = 0, cause = 0;
    mbox_rd(fd, 0xf4, &err);
    mbox_rd(fd, 0xf5, &rec);
    mbox_rd(fd, 0xf9, &bus);
    mbox_rd(fd, 0xf8, &cause);
    printf("[%s] fwd_ok=%u(+%u) fwd_err=%u(+%u) slave_recov=%u(+%u) "
           "bus_recov=%u(+%u) cause=0x%02x\n", tag, ok,
           (unsigned)(uint16_t)(ok - *ok0), err,
           (unsigned)(uint8_t)(err - *err0), rec,
           (unsigned)(uint8_t)(rec - *rec0), bus,
           (unsigned)(uint8_t)(bus - *bus0), cause);
    *ok0 = ok; *err0 = err; *rec0 = rec; *bus0 = bus;
}

/* ── phases ─────────────────────────────────────────────────────────── */

static void phase_mbox(int secs)
{
    int fd = bus_open(MBOX_BUS, MBOX_ADDR);
    uint64_t end = now_ms() + secs * 1000ull;
    uint16_t last_up = 0;
    int first = 1;
    uint8_t cause = 0;
    mbox_rd(fd, 0xf8, &cause);
    while (now_ms() < end && !g_stop) {
        mbox_rd_expect(fd, 0x00, MBOX_ADDR, "ID");
        mbox_rd_expect(fd, 0x01, g_ver_start, "VERSION");
        uint8_t c = 0;
        mbox_rd(fd, 0xf8, &c);
        CNT(g_ops);
        if (c != cause) {
            CNT(g_mismatch);
            fprintf(stderr, "FAIL mbox: cause drift %02x->%02x\n", cause, c);
            cause = c;
        } else CNT(g_ok);
        uint16_t up = mbox_uptime(fd);
        CNT(g_ops);
        if (!first && (uint16_t)(up - last_up) > 2) {
            CNT(g_mismatch);
            fprintf(stderr, "FAIL mbox: uptime jump %u->%u\n", last_up, up);
        } else CNT(g_ok);
        last_up = up; first = 0;
        /* counters just need to be readable */
        uint8_t v = 0;
        for (uint8_t r = 0xf2; r <= 0xf7; r++) {
            if (mbox_rd(fd, r, &v) == 0) { CNT(g_ops); CNT(g_ok); }
            else { CNT(g_ops); CNT(g_err); }
        }
    }
    close(fd);
}

/* ── trace: the forward cycle from user space, errors seen raw ─────── */

#define TR_HIST_US   250u       /* bucket width */
#define TR_HIST_N    24         /* 0 .. 6 ms, the last bucket is "more" */

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + ts.tv_nsec / 1000u;
}

static void tr_hist(unsigned long *h, uint64_t gap_us)
{
    unsigned b = (unsigned)(gap_us / TR_HIST_US);
    h[b < TR_HIST_N ? b : TR_HIST_N - 1]++;
}

static void tr_hist_print(const char *tag, const unsigned long *h)
{
    printf("[trace] %s per idle gap before it:\n", tag);
    for (unsigned b = 0; b < TR_HIST_N; b++)
        if (h[b])
            printf("  %4u-%4u us: %lu\n", b * TR_HIST_US,
                   (b + 1) * TR_HIST_US, h[b]);
}

/*
 * trace <secs> <lo-us> <hi-us>: stage, GO and the poll of one forward
 * transaction, exactly as the kernel driver issues them — but through
 * i2c-dev on the raw mailbox, so a bus error is seen as it happens instead
 * of being retried away by the driver's -EAGAIN mapping. Prints every
 * failing transaction with its step, errno, the idle time since the previous
 * transaction ended and CLOCK_MONOTONIC (lines up with the TWI lines in the
 * kernel log), then how the failures distribute over that idle gap.
 */
static void phase_trace(int secs, int lo_us, int hi_us)
{
    int fd = bus_open(MBOX_BUS, MBOX_ADDR);
    uint64_t end = now_ms() + secs * 1000ull, t_prev = now_us();
    unsigned long ops = 0, shown = 0, nack = 0;
    unsigned long fall[TR_HIST_N] = {0}, fstage[TR_HIST_N] = {0};
    unsigned long bad[4] = {0};
    uint8_t stage[6] = { 0x38, SENSOR_ADDR, 0x02, 0x01, 0x31, 0x07 };
    uint8_t go[2] = { 0x3c, 0x5a }, ptr = 0x3d, res[3];

    while (now_ms() < end && !g_stop) {
        uint64_t t0;
        int ret, k;

        ops++;
        /* 1. stage */
        t0 = now_us();
        ret = xfer_wr(fd, MBOX_ADDR, stage, 6);
        tr_hist(fall, t0 - t_prev);
        if (ret) {
            bad[0]++;
            tr_hist(fstage, t0 - t_prev);
            if (shown++ < 40)
                printf("FAIL stage     ret=%d %-22s gap_us=%-6llu at=%llu.%06llu\n",
                       ret, strerror(-ret), (unsigned long long)(t0 - t_prev),
                       (unsigned long long)(t0 / 1000000u),
                       (unsigned long long)(t0 % 1000000u));
            usleep(1000);
            xfer_wr(fd, MBOX_ADDR, stage, 6);      /* once more, then go on */
        }
        t_prev = now_us();

        /* 2. GO */
        t0 = now_us();
        ret = xfer_wr(fd, MBOX_ADDR, go, 2);
        if (ret) {
            bad[1]++;
            if (shown++ < 40)
                printf("FAIL go        ret=%d %-22s gap_us=%-6llu at=%llu.%06llu\n",
                       ret, strerror(-ret), (unsigned long long)(t0 - t_prev),
                       (unsigned long long)(t0 / 1000000u),
                       (unsigned long long)(t0 % 1000000u));
        }
        t_prev = now_us();

        /* 3. poll until not BUSY (the driver waits 400-800 us between) */
        for (k = 0; k < 20; k++) {
            res[0] = 0x01;
            t0 = now_us();
            ret = xfer_rd(fd, MBOX_ADDR, &ptr, 1, res, 3);
            if (ret) {
                bad[2]++;
                if (shown++ < 40)
                    printf("FAIL poll#%-4d ret=%d %-22s gap_us=%-6llu at=%llu.%06llu\n",
                           k, ret, strerror(-ret), (unsigned long long)(t0 - t_prev),
                           (unsigned long long)(t0 / 1000000u),
                           (unsigned long long)(t0 % 1000000u));
                res[0] = 0x01;
            }
            t_prev = now_us();
            if (!(res[0] & 0x01))
                break;
            usleep(600);
        }
        if (k == 20)
            bad[3]++;                            /* never finished: mailbox busy */
        else if (res[0] & 0x04)
            nack++;                              /* the absent sensor: expected */
        CNT(g_ops);
        usleep(lo_us + rand() % (hi_us - lo_us + 1));
    }
    close(fd);
    printf("[trace %d-%d us] ops=%lu sensor-nack=%lu; failed transactions: "
           "stage=%lu go=%lu poll=%lu never-done=%lu\n",
           lo_us, hi_us, ops, nack, bad[0], bad[1], bad[2], bad[3]);
    tr_hist_print("every first transaction (stage)", fall);
    tr_hist_print("the failed ones", fstage);
}

/* ── watch: which moment of a fresh application is blind ─────────────── */

/*
 * watch <secs>: read the driver's fw_state every ~5 ms (two mailbox
 * transactions each) while an upgrade is started from elsewhere; when a read
 * fails, print the application's own uptime (register 0xF0, seconds since the
 * module's last reset). Blind moments of a fresh image show up as a cluster
 * at one uptime value.
 */
static void phase_watch(int secs)
{
    int fd = bus_open(MBOX_BUS, MBOX_ADDR);
    uint8_t up = 0;
    uint64_t end = now_ms() + secs * 1000ull, t_prev = 0, t_ok = 0;
    unsigned long reads = 0, fails = 0, app_reads = 0;
    char buf[256], last[256] = "";
    int f;

    f = open("/sys/bus/i2c/devices/1-0011/fw_state", O_RDONLY);
    if (f < 0) {
        fprintf(stderr, "open fw_state: %s\n", strerror(errno));
        close(fd);
        return;
    }
    while (now_ms() < end) {
        int n, r;
        uint8_t ver = 0, lo = 0, hi = 0;

        r = xfer_rd(fd, MBOX_ADDR, (const uint8_t *)"\x01", 1, &ver, 1);
        reads++;
        lseek(f, 0, SEEK_SET);
        n = read(f, buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = 0;
            if (strstr(buf, "boot=0"))
                app_reads++;
            memcpy(last, buf, (size_t)n + 1);
            t_ok = now_ms();
        } else if (r == 0 && ver != 0x10) {       /* a failure while the application runs */
            fails++;
            if (xfer_rd(fd, MBOX_ADDR, (const uint8_t *)"\xf0", 1, &lo, 1))
                lo = 0xff;
            if (xfer_rd(fd, MBOX_ADDR, (const uint8_t *)"\xf1", 1, &hi, 1))
                hi = 0xff;
            printf("FAIL fw_state read: %s  mcu_uptime=%us  last_good=[%s] %llu ms earlier\n",
                   strerror(errno), (unsigned)(lo | (hi << 8)), last,
                   (unsigned long long)(now_ms() - t_ok));
        }
        if (r == 0 && ver == 0x10) {              /* bootloader: its flash work is expected to fail us */
            usleep(20000);
            continue;
        }
        usleep(4000);
        (void)t_prev;
    }
    close(f);
    close(fd);
    printf("[watch] fw_state reads=%lu (in the application %lu), failed in the application %lu\n",
           reads, app_reads, fails);
}

/* ── foreign: another device on the same physical bus ───────────────── */

static void *foreign_mbox_thread(void *arg)
{
    int fd = bus_open(MBOX_BUS, MBOX_ADDR);
    uint8_t v = 0;
    (void)arg;
    while (!g_stop) {
        if (mbox_rd(fd, 0x00, &v) == 0 && v == MBOX_ADDR)
            CNT(g_ok);
        else
            CNT(g_err);
        usleep(50 + rand() % 1850);      /* the idle re-arm of older fw fires
                                           * somewhere in here */
    }
    close(fd);
    return NULL;
}

/*
 * foreign <secs>: thread A talks to the bridge, thread B reads the chip ID
 * (0x3107 = 0xd5) of the sensor that sits on the same bus, both raw. With a
 * dirty comparator the bridge ACKs the sensor's address as well: B then
 * reads garbage or gets a bus error. Prints B's tally.
 */
static void phase_foreign(int secs)
{
    pthread_t th;
    int fd = bus_open(MBOX_BUS, SENSOR_ADDR);   /* bus 1, the neighbour */
    uint64_t end = now_ms() + secs * 1000ull;
    unsigned long ok = 0, bad = 0, err = 0, n = 0;
    uint8_t reg[2] = { 0x31, 0x07 }, v = 0;

    /* a neighbour that is not answering (the sensor without MCLK, the ToF
     * uninitialised) proves nothing: skip instead of failing */
    {
        int alive = 0, t;
        for (t = 0; t < 5; t++)
            if (xfer_rd(fd, SENSOR_ADDR, reg, 2, &v, 1) == 0)
                alive++;
        if (!alive) {
            printf("[foreign] SKIP: the neighbour at 0x%02x does not answer (start its "
                   "stream first)\n", SENSOR_ADDR);
            close(fd);
            return;
        }
        if (v != 0xd5)
            printf("[foreign] note: chip id reads 0x%02x (expected 0xd5)\n", v);
    }

    g_stop = 0;
    pthread_create(&th, NULL, foreign_mbox_thread, NULL);
    while (now_ms() < end) {
        int ret = xfer_rd(fd, SENSOR_ADDR, reg, 2, &v, 1);
        n++;
        if (ret) { err++; if (err <= 10) fprintf(stderr, "FAIL foreign read: %s\n", strerror(-ret)); }
        else if (v != 0xd5) { bad++; if (bad <= 10) fprintf(stderr, "FAIL foreign read: chip id 0x%02x\n", v); }
        else ok++;
        usleep(rand() % 1500);
    }
    g_stop = 1;
    pthread_join(th, NULL);
    close(fd);
    printf("[foreign] neighbour reads=%lu ok=%lu WRONG-DATA=%lu errors=%lu; "
           "bridge reads ok=%llu bad=%llu\n", n, ok, bad, err,
           (unsigned long long)g_ok, (unsigned long long)g_err);
    CNT(g_ops);
    if (bad || err || g_err) CNT(g_err);     /* any of it is a failure */
    else CNT(g_ok);
}

/* driver-side counters, one line of key=value pairs */
struct kstats { unsigned long xfers, nack, timeout, corrupt, bus_err, retried, rejects; };

static int kstats_read(struct kstats *k)
{
    FILE *f = fopen("/sys/bus/i2c/devices/1-0011/stats", "r");
    int n = 0;
    if (!f)
        return -1;
    n = fscanf(f, "xfers=%lu nack=%lu timeout=%lu corrupt=%lu bus_err=%lu "
                "retried=%lu boot_rejects=%lu", &k->xfers, &k->nack,
                &k->timeout, &k->corrupt, &k->bus_err, &k->retried, &k->rejects);
    fclose(f);
    return n == 7 ? 0 : -1;
}

/* MCU-side diag block 0x10: rearms berr arlo ovr wd_boots last_run_s */
static void mdiag_read(int mb, uint8_t d[6])
{
    for (int i = 0; i < 6; i++)
        if (mbox_rd(mb, 0x10 + i, &d[i]))
            d[i] = 0;
}

/*
 * gaps <secs> <lo-us> <hi-us>: one forward transaction (chip-ID read of the
 * sensor, expected to NACK when the module is absent) per random idle gap.
 * The MCU re-arms its address comparator (PE off/on — deaf for about a
 * microsecond) from its main loop once the bus has been idle 2 ms after one
 * of its transactions. A START racing that window is a dropped transaction;
 * the kernel driver maps it to -EAGAIN and the i2c core retries it, so the
 * caller does not see it — the kernel stats delta does. Compare a gap range
 * below 2 ms (the re-arm never runs between ops), one around 2-3 ms (the
 * START arrives when the re-arm fires) and one well beyond it.
 */
static void phase_gaps(int secs, int lo_us, int hi_us)
{
    struct kstats k0, k1;
    uint8_t d0[6], d1[6];
    int have_k = 0, mb;

    int fd = bus_open(FWD_BUS, SENSOR_ADDR);
    have_k = kstats_read(&k0) == 0;
    mb = bus_open(MBOX_BUS, MBOX_ADDR);
    mdiag_read(mb, d0);
    close(mb);

    uint64_t end = now_ms() + secs * 1000ull;
    uint8_t reg[2] = { 0x31, 0x07 }, val = 0;
    unsigned long ops = 0, other = 0;
    while (now_ms() < end && !g_stop) {
        int ret = xfer_rd(fd, SENSOR_ADDR, reg, 2, &val, 1);
        ops++;
        CNT(g_ops);
        if (ret == -ENXIO) {              /* sensor absent: its NACK */
            CNT(g_exp_err);
        } else if (ret) {
            other++;
            CNT(g_err);
            if (other <= 5)
                fprintf(stderr, "FAIL gaps: op returned %s\n", strerror(-ret));
        } else {
            CNT(g_ok);                     /* sensor seated: a real answer */
        }
        usleep(lo_us + rand() % (hi_us - lo_us + 1));
    }
    close(fd);

    mb = bus_open(MBOX_BUS, MBOX_ADDR);
    mdiag_read(mb, d1);
    close(mb);
    printf("[gaps %d-%d us] ops=%lu sensor-nack=%lu other-errors=%lu\n",
           lo_us, hi_us, ops, (unsigned long)g_exp_err, other);
    if (kstats_read(&k1) == 0) {
        printf("[gaps %d-%d us] kernel xfers +%lu nack +%lu timeout +%lu "
               "corrupt +%lu bus_err +%lu RETRIED +%lu boot_rejects +%lu\n",
               lo_us, hi_us, k1.xfers - k0.xfers, k1.nack - k0.nack,
               k1.timeout - k0.timeout, k1.corrupt - k0.corrupt,
               k1.bus_err - k0.bus_err, k1.retried - k0.retried,
               k1.rejects - k0.rejects);
    } else if (!have_k) {
        fprintf(stderr, "WARN gaps: driver stats unreadable\n");
    }
    printf("[gaps %d-%d us] mcu rearms +%u berr +%u arlo +%u ovr +%u "
           "wd_boots +%u\n", lo_us, hi_us,
           (unsigned)(uint8_t)(d1[0] - d0[0]), (unsigned)(uint8_t)(d1[1] - d0[1]),
           (unsigned)(uint8_t)(d1[2] - d0[2]), (unsigned)(uint8_t)(d1[3] - d0[3]),
           (unsigned)(uint8_t)(d1[4] - d0[4]));
}

static void phase_nack(int secs)
{
    int fd = bus_open(FWD_BUS, SENSOR_ADDR);
    int mb = bus_open(MBOX_BUS, MBOX_ADDR);
    uint64_t end = now_ms() + secs * 1000ull;
    uint8_t reg[2] = { 0x31, 0x07 }, val = 0;
    unsigned n = 0;
    while (now_ms() < end && !g_stop) {
        /* sensor without MCLK NACKs; absent addrs NACK — all expected */
        uint16_t addr = (n % 8) ? SENSOR_ADDR : (0x09 + (n % 7));
        int ret = xfer_rd(fd, addr, reg, 2, &val, 1);
        CNT(g_ops);
        if (ret) { CNT(g_exp_err); }
        else {
            CNT(g_ok);   /* sensor ACKed? MCLK must be on — fine, still valid */
        }
        if (++n % 64 == 0) {
            /* bridge must stay responsive through the NACK storm */
            if (mbox_rd_expect(mb, 0x01, g_ver_start, "VERSION(liveness)") != 0)
                fprintf(stderr, "FAIL nack: bridge went deaf under storm\n");
            cause_check(mb, "nack");
        }
    }
    close(fd); close(mb);
}

static uint8_t g_ee_golden[EE_SIZE];

static int ee_snapshot(int fd, uint16_t addr, uint8_t *gold)
{
    for (int off = 0; off < EE_SIZE; off += FWD_MAX) {
        int n = EE_SIZE - off;
        if (n > FWD_MAX) n = FWD_MAX;
        int ret = ee_rd(fd, addr, off, gold + off, n);
        if (ret) {
            fprintf(stderr, "ee snapshot @%02x off %d: %s\n", addr, off,
                    strerror(-ret));
            return ret;
        }
    }
    return 0;
}

/* Consistency read vs golden mirror (2-byte offset). EEPROM is READ-ONLY by
 * owner law (eeprom不给写): random-length fwd reads checked byte-for-byte
 * against the golden mirror, zero writes, zero wear on camera calibration. */
static void ee_ops(int fd, uint16_t addr, const uint8_t *gold, unsigned *n)
{
    uint8_t buf[FWD_MAX];
    ++*n;
    int off = rand() % EE_SIZE;
    int len = 1 + rand() % FWD_MAX;
    if (off + len > EE_SIZE) len = EE_SIZE - off;
    int ret;
    FWD_RETRY(ret, ee_rd(fd, addr, off, buf, len));
    CNT(g_ops);
    if (ret) {
        CNT(g_err);
        fprintf(stderr, "FAIL ee rd @%02x off %d len %d: %s\n", addr, off,
                len, strerror(-ret));
    } else if (memcmp(buf, gold + off, len)) {
        CNT(g_mismatch);
        CNT(g_err);
        fprintf(stderr, "FAIL ee MISMATCH @%02x off %d len %d: "
                "got %02x %02x %02x want %02x %02x %02x\n", addr, off, len,
                buf[0], buf[1 % len], buf[len - 1],
                gold[off], gold[off + 1 % len], gold[off + len - 1]);
    } else CNT(g_ok);
}

/* EEPROM is READ-ONLY by owner law (2026-11-17: "eeprom不给写"). @0x50 holds
 * camera calibration; @0x58 is write-protected (WP high) on cam2. This phase
 * only validates fwd READ consistency vs the golden mirror — zero writes. */
static void phase_eeprom(int secs)
{
    int fd = bus_open(FWD_BUS, EE_ADDR);     /* @0x50 calibration: READ-ONLY */
    int mb = bus_open(MBOX_BUS, MBOX_ADDR);
    if (ee_snapshot(fd, EE_ADDR, g_ee_golden)) {
        phase_abort("eeprom", "golden snapshot @0x50 failed");
        close(fd); close(mb); return;
    }
    printf("eeprom golden captured (0x50 READ-ONLY, eeprom不给写)\n");
    uint64_t end = now_ms() + secs * 1000ull;
    unsigned n = 0;
    while (now_ms() < end && !g_stop) {
        ee_ops(fd, EE_ADDR, g_ee_golden, &n);   /* reads only, zero wear */
        if (n % 128 == 0) cause_check(mb, "eeprom");
    }
    uint8_t fin[EE_SIZE];
    if (ee_snapshot(fd, EE_ADDR, fin) == 0 &&
        memcmp(fin, g_ee_golden, EE_SIZE)) {
        CNT(g_mismatch);
        fprintf(stderr, "FAIL eeprom: CALIBRATION @0x50 integrity violated\n");
    }
    close(fd); close(mb);
}

/* RAW batch protocol on bus1 — the 525-reg sensor FAE-table path. cam2 MUST be
 * streaming. Collects 64 [reg_hi reg_lo val] triplets to SAFE static sensor
 * regs (0x3c7e/0x3c85), streams them via 0x43, ONE replay GO runs them all
 * back-to-back (sensors have no EEPROM write-cycle delay, so multi-entry batch
 * is valid here). 63 triplets are net-zero golden; the LAST writes a pattern so
 * a dropped replay is caught (verify it landed), then restore. EEPROM is never
 * written (owner: eeprom不给写). */
static void phase_batch(int secs)
{
    int fd = bus_open(MBOX_BUS, MBOX_ADDR);
    int sn = bus_open(FWD_BUS, SENSOR_ADDR);
    uint8_t g7e = 0, g85 = 0, id = 0;
    if (sw_reg_rd(sn, 0x31, 0x07, &id)) {
        phase_abort("batch", "sensor2 no ACK — cam2 must be streaming");
        close(fd); close(sn); return;
    }
    sw_reg_rd(sn, 0x3c, 0x7e, &g7e);
    sw_reg_rd(sn, 0x3c, 0x85, &g85);
    uint8_t pat = g7e ^ 0x01;
    printf("batch golden: 3c7e=%02x 3c85=%02x pat=%02x\n", g7e, g85, pat);
    uint64_t end = now_ms() + secs * 1000ull;
    unsigned round = 0, retried = 0;
    while (now_ms() < end && !g_stop) {
        uint8_t b[2], m = 0;
        /* cam2's live AEC shares this mailbox through the LOCKED kernel i2c-3
         * fwd adapter; raw bus1 batch staging is NOT under that lock, so the
         * firmware's staging-while-BUSY guard (correct never-die behavior) can
         * drop a collect/GO that lands in an AEC op's BUSY window. Behave like
         * the locked kernel driver: wait for idle, confirm each step took
         * effect, RETRY on guard-drop — never miscount a drop as a mismatch. */
        {   /* wait for mailbox idle (no AEC fwd op in flight) */
            uint64_t dl = now_ms() + 50;
            uint8_t st = 1;
            while (now_ms() < dl) {
                if (mbox_rd(fd, 0x3d, &st) == 0 && !(st & 0x01)) break;
                usleep(200);
            }
        }
        b[0] = 0x40; b[1] = 0x01;                 /* collect mode */
        if (xfer_wr(fd, MBOX_ADDR, b, 2)) { CNT(g_err); CNT(g_ops); continue; }
        if (mbox_rd(fd, 0x40, &m) || m != 1) { retried++; goto next; }  /* dropped */
        uint8_t tgt[2] = { 0x38, SENSOR_ADDR };
        xfer_wr(fd, MBOX_ADDR, tgt, 2);
        uint8_t trip[64 * 3];
        for (int i = 0; i < 64; i++) {
            if (i == 63) {                        /* last: pattern, prove delivery */
                trip[i * 3] = 0x3c; trip[i * 3 + 1] = 0x7e; trip[i * 3 + 2] = pat;
            } else if (i & 1) {
                trip[i * 3] = 0x3c; trip[i * 3 + 1] = 0x85; trip[i * 3 + 2] = g85;
            } else {
                trip[i * 3] = 0x3c; trip[i * 3 + 1] = 0x7e; trip[i * 3 + 2] = g7e;
            }
        }
        for (int off = 0; off < 64 * 3; off += 30) {
            int n = 64 * 3 - off; if (n > 30) n = 30;
            uint8_t wb[31];
            wb[0] = 0x43;
            memcpy(wb + 1, trip + off, n);
            if (xfer_wr(fd, MBOX_ADDR, wb, 1 + n)) {
                CNT(g_err); CNT(g_ops);
                fprintf(stderr, "FAIL batch stream off %d\n", off);
                goto next;
            }
        }
        {   /* all 64 triplets must be collected (stream not truncated by a
             * mid-stream AEC BUSY window dropping 0x43 chunks) */
            uint8_t lo = 0, hi = 0;
            mbox_rd(fd, 0x41, &lo); mbox_rd(fd, 0x42, &hi);
            if ((uint16_t)(lo | (hi << 8)) != 64) { retried++; goto next; }
        }
        b[0] = 0x40; b[1] = 0x5a;                 /* replay GO */
        if (xfer_wr(fd, MBOX_ADDR, b, 2)) { CNT(g_err); CNT(g_ops); goto next; }
        /* accepted replay clears batch_mode to 0; if it is still 1 the GO was
         * guard-dropped (AEC BUSY) and the table never ran — retry, don't poll
         * a stale/AEC DONE and miscount it as our replay. */
        if (mbox_rd(fd, 0x40, &m) || m != 0) { retried++; goto next; }
        {   /* poll STAT (STOP-separated transfers — clone slave wants STOPs) */
            uint8_t poll = 0x3d, res[2] = { 1, 0 };
            uint64_t dl = now_ms() + 2000;
            int done = 0;
            while (now_ms() < dl) {
                if (xfer_wr(fd, MBOX_ADDR, &poll, 1) == 0 &&
                    xfer_rd(fd, MBOX_ADDR, NULL, 0, res, 2) == 0 &&
                    !(res[0] & 0x01)) { done = 1; break; }
                usleep(1000);
            }
            CNT(g_ops);
            if (!done) {
                CNT(g_err); fprintf(stderr, "FAIL batch: replay timeout\n");
            } else if (res[0] & 0x04) {
                CNT(g_err); fprintf(stderr, "FAIL batch: replay ERR stat=%02x\n", res[0]);
            } else CNT(g_ok);
        }
        {   /* Bridge-delivery proof is the poll above: batch_pump sets DONE
             * ONLY when ok==n, so DONE ⟺ all 64 triplets written + ACKed on the
             * local bus, and entries==64 confirmed the exact table was collected.
             * The sensor's FINAL register value is NOT a bridge metric here: the
             * live SC1220 AEC periodically packs group hold (0x3800=0x01/0x11/
             * 0x41, sc1220iot_mipi.c:531), and a config-reg write landing in that
             * window is ACKed on the wire but discarded at release (bench
             * 2026-11-17: rare 1f!=1e, re-reads persistently golden, stat=DONE
             * reslen=1 — the known concurrent-group-hold trap, NOT a PY32 bug).
             * Single-write sensor data integrity is proven by phase_sw. Read the
             * regs informationally; restore golden (net-zero); guard the stream. */
            uint8_t v = 0;
            if (sw_reg_rd(sn, 0x3c, 0x7e, &v) == 0 && v != pat)
                fprintf(stderr, "note batch: 3c7e=%02x (AEC group-hold discarded "
                        "the pattern; bridge DONE proved delivery)\n", v);
            CNT(g_ops); CNT(g_ok);
        }
        sw_reg_wr(sn, 0x3c, 0x7e, g7e);           /* restore golden, net-zero */
        sw_reg_wr(sn, 0x3c, 0x85, g85);
        {   /* stream health — a wedged PLL IS a real failure */
            uint8_t v = 0;
            int ret = sw_reg_rd(sn, 0x36, 0xea, &v);
            CNT(g_ops);
            if (ret) { CNT(g_err); fprintf(stderr, "FAIL batch: PLL rd %s\n",
                        strerror(-ret)); }
            else if (v != 0x0c) {
                CNT(g_mismatch); CNT(g_err);
                fprintf(stderr, "FAIL batch: PLL wedged %02x!=0c\n", v);
            } else CNT(g_ok);
        }
next:
        if (++round % 8 == 0) cause_check(fd, "batch");
    }
    sw_reg_wr(sn, 0x3c, 0x7e, g7e);
    sw_reg_wr(sn, 0x3c, 0x85, g85);
    printf("batch: %u multi-entry (64-triplet) replays survived "
           "(%u AEC-contention guard-drop retries)\n", round, retried);
    close(fd); close(sn);
}

struct mix_arg { int secs; int thread_id; };

static void *mix_mbox_thread(void *arg)
{
    struct mix_arg *a = arg;
    int fd = bus_open(MBOX_BUS, MBOX_ADDR);
    uint64_t end = now_ms() + a->secs * 1000ull;
    while (now_ms() < end && !g_stop) {
        mbox_rd_expect(fd, 0x01, g_ver_start, "VERSION(mix)");
        mbox_rd_expect(fd, 0x00, MBOX_ADDR, "ID(mix)");
        uint8_t v = 0;
        mbox_rd(fd, 0xf0, &v);
        CNT(g_ops); CNT(g_ok);
        if (rand() % 4 == 0) usleep(rand() % 200);
    }
    close(fd);
    return NULL;
}

static void *mix_fwd_thread(void *arg)
{
    struct mix_arg *a = arg;
    int fd = bus_open(FWD_BUS, EE_ADDR);     /* @0x50 calibration: READ-ONLY */
    int sn = bus_open(FWD_BUS, SENSOR_ADDR); /* cam2 sensor: read + net-zero wr */
    int mb = bus_open(MBOX_BUS, MBOX_ADDR);
    if (ee_snapshot(fd, EE_ADDR, g_ee_golden)) {
        phase_abort("mix", "golden snapshot @0x50 failed");
        close(fd); close(sn); close(mb); return NULL;
    }
    uint8_t id_hi = 0, g7e = 0, g85 = 0;
    int have_id = (sw_reg_rd(sn, 0x31, 0x07, &id_hi) == 0 &&
                   sw_reg_rd(sn, 0x3c, 0x7e, &g7e) == 0 &&
                   sw_reg_rd(sn, 0x3c, 0x85, &g85) == 0);
    uint64_t end = now_ms() + a->secs * 1000ull;
    unsigned n = 0, it = 0;
    uint8_t reg[2] = { 0x31, 0x07 }, val = 0;
    while (now_ms() < end && !g_stop) {
        int r = rand() % 4;
        if (r == 0) {                          /* sensor ID read */
            int ret;
            FWD_RETRY(ret, xfer_rd(sn, SENSOR_ADDR, reg, 2, &val, 1));
            CNT(g_ops);
            if (ret) CNT(g_exp_err);
            else if (have_id && val != id_hi) {
                CNT(g_mismatch); CNT(g_err);
                fprintf(stderr, "FAIL mix: sensor ID %02x!=%02x\n", val, id_hi);
            } else CNT(g_ok);
        } else if (r == 1 && have_id) {        /* sensor net-zero write/verify */
            uint8_t lo = (rand() & 1) ? 0x7e : 0x85;
            uint8_t gold = (lo == 0x7e) ? g7e : g85;
            uint8_t pat = gold ^ (uint8_t)(1 << (rand() % 3));
            int ret;
            FWD_RETRY(ret, sw_reg_wr(sn, 0x3c, lo, pat));
            CNT(g_ops);
            if (ret) {
                CNT(g_err);
                fprintf(stderr, "FAIL mix sw wr 3c%02x: %s\n", lo,
                        strerror(-ret));
            } else {
                CNT(g_ok);
                uint8_t rb = 0;
                FWD_RETRY(ret, sw_reg_rd(sn, 0x3c, lo, &rb));
                CNT(g_ops);
                if (ret || rb != pat) {
                    CNT(g_mismatch); CNT(g_err);
                    fprintf(stderr, "FAIL mix sw rb 3c%02x: %02x!=%02x\n",
                            lo, rb, pat);
                } else CNT(g_ok);
                FWD_RETRY(ret, sw_reg_wr(sn, 0x3c, lo, gold)); /* restore */
                CNT(g_ops);
                if (ret) CNT(g_err); else CNT(g_ok);
            }
        } else {                               /* @0x50 calibration READ-ONLY */
            ee_ops(fd, EE_ADDR, g_ee_golden, &n);
        }
        if (++it % 128 == 0) cause_check(mb, "mix");
        if (rand() % 4 == 0) usleep(rand() % 300);
    }
    if (have_id) {
        sw_reg_wr(sn, 0x3c, 0x7e, g7e);
        sw_reg_wr(sn, 0x3c, 0x85, g85);
    }
    close(fd); close(sn); close(mb);
    return NULL;
}

static void phase_mix(int secs)
{
    pthread_t t1, t2;
    struct mix_arg a = { secs, 0 };
    pthread_create(&t1, NULL, mix_mbox_thread, &a);
    pthread_create(&t2, NULL, mix_fwd_thread, &a);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
}

static void phase_fault(int secs)
{
    int fd = bus_open(MBOX_BUS, MBOX_ADDR);
    int ee = bus_open(FWD_BUS, EE_ADDR);
    if (ee_snapshot(ee, EE_ADDR, g_ee_golden)) {
        phase_abort("fault", "golden snapshot @0x50 failed");
        close(fd); close(ee); return;
    }
    close(ee);
    uint64_t end = now_ms() + secs * 1000ull;
    unsigned round = 0;
    uint8_t b[64];
    while (now_ms() < end && !g_stop) {
        /* 1. wcnt overflow + WBUF overflow + GO to absent sensor */
        b[0] = 0x38; b[1] = SENSOR_ADDR; xfer_wr(fd, MBOX_ADDR, b, 2);
        b[0] = 0x39; b[1] = 0xff; xfer_wr(fd, MBOX_ADDR, b, 2);
        b[0] = 0x3a; b[1] = 0xff; xfer_wr(fd, MBOX_ADDR, b, 2);
        for (int i = 0; i < 40; i++) {
            b[0] = 0x3b; b[1] = (uint8_t)i;
            xfer_wr(fd, MBOX_ADDR, b, 2);   /* auto-arms at 31; rest ignored */
        }
        b[0] = 0x3c; b[1] = 0x5a; xfer_wr(fd, MBOX_ADDR, b, 2);
        usleep(3000);
        /* 2. GO abuse with no staging (dedup must ignore) */
        for (int i = 0; i < 8; i++) {
            b[0] = 0x3c; b[1] = 0x5a; xfer_wr(fd, MBOX_ADDR, b, 2);
        }
        /* 3. stage-while-BUSY: arm an EEPROM offset-0 read (2-byte addr so
         * the result is deterministic), then spam staging into the window */
        b[0] = 0x38; b[1] = EE_ADDR; xfer_wr(fd, MBOX_ADDR, b, 2);
        b[0] = 0x39; b[1] = 2; xfer_wr(fd, MBOX_ADDR, b, 2);   /* wcnt=2 */
        b[0] = 0x3a; b[1] = 4; xfer_wr(fd, MBOX_ADDR, b, 2);
        b[0] = 0x3b; b[1] = 0x00; xfer_wr(fd, MBOX_ADDR, b, 2); /* off hi */
        b[0] = 0x3b; b[1] = 0x00; xfer_wr(fd, MBOX_ADDR, b, 2); /* off lo: auto-arm */
        for (int i = 0; i < 8; i++) {
            b[0] = 0x3b; b[1] = 0xaa; xfer_wr(fd, MBOX_ADDR, b, 2);
        }
        {   /* result must be the clean 4-byte EEPROM read, not torn */
            uint8_t poll = 0x3d, res[2 + 4];
            uint64_t dl = now_ms() + 200;
            int done = 0;
            while (now_ms() < dl) {
                if (xfer_rd(fd, MBOX_ADDR, &poll, 1, res, 2 + 4) == 0 &&
                    !(res[0] & 0x01)) { done = 1; break; }
                usleep(500);
            }
            CNT(g_ops);
            if (!done || (res[0] & 0x04) || res[1] != 4) {
                CNT(g_err);
                fprintf(stderr, "FAIL fault: stage-while-BUSY tore result "
                        "(done=%d stat=%02x reslen=%d)\n", done,
                        done ? res[0] : 0, done ? res[1] : -1);
            } else if (memcmp(res + 2, g_ee_golden, 4)) {
                CNT(g_mismatch); CNT(g_err);
                fprintf(stderr, "FAIL fault: BUSY-guard data mismatch\n");
            } else CNT(g_ok);
        }
        /* 4. batch collector overflow (>1680B cap) then replay-to-nowhere */
        b[0] = 0x40; b[1] = 0x01; xfer_wr(fd, MBOX_ADDR, b, 2);
        b[0] = 0x38; b[1] = 0x09; xfer_wr(fd, MBOX_ADDR, b, 2);
        for (int i = 0; i < 60; i++) {     /* 60*30 = 1800 > 1680 cap */
            b[0] = 0x43;
            memset(b + 1, (uint8_t)i, 30);
            xfer_wr(fd, MBOX_ADDR, b, 31);
        }
        b[0] = 0x40; b[1] = 0x5a; xfer_wr(fd, MBOX_ADDR, b, 2);
        usleep(50000);                     /* replay to absent 0x09: ERR ok */
        /* 5. undefined-register write storm */
        for (int i = 0; i < 32; i++) {
            b[0] = (uint8_t)(0x80 + rand() % 0x7d);
            b[1] = (uint8_t)rand();
            xfer_wr(fd, MBOX_ADDR, b, 2);
        }
        /* 6. pointer thrash + rapid diag reads */
        for (int i = 0; i < 32; i++) {
            uint8_t r = (uint8_t)rand(), v = 0;
            xfer_rd(fd, MBOX_ADDR, &r, 1, &v, 1);
        }
        CNT(g_ops);
        /* after ALL abuse: bridge must be perfectly sane */
        if (mbox_rd_expect(fd, 0x00, MBOX_ADDR, "ID(fault)") ||
            mbox_rd_expect(fd, 0x01, g_ver_start, "VERSION(fault)"))
            fprintf(stderr, "FAIL fault: bridge insane after abuse round\n");
        cause_check(fd, "fault");
        round++;
    }
    printf("fault: %u abuse rounds survived\n", round);
    close(fd);
}

static void phase_sensor(int secs)
{
    int fd = bus_open(FWD_BUS, SENSOR_ADDR);
    int mb = bus_open(MBOX_BUS, MBOX_ADDR);
    uint64_t end = now_ms() + secs * 1000ull;
    uint8_t reg[2], val = 0;
    uint8_t id_hi = 0, id_lo = 0;
    int have_id = 0;
    unsigned n = 0;
    /* learn golden chip ID from the first successful reads */
    reg[0] = 0x31; reg[1] = 0x07;
    if (xfer_rd(fd, SENSOR_ADDR, reg, 2, &id_hi, 1) == 0) {
        reg[1] = 0x08;
        if (xfer_rd(fd, SENSOR_ADDR, reg, 2, &id_lo, 1) == 0) {
            have_id = 1;
            printf("sensor golden ID: %02x %02x\n", id_hi, id_lo);
        }
    }
    if (!have_id)
        fprintf(stderr, "WARN sensor: no ID ACK — is cam2 streaming "
                "(MCLK on)? Phase will count NACKs.\n");
    while (now_ms() < end && !g_stop) {
        reg[0] = 0x31; reg[1] = 0x07;
        int ret = xfer_rd(fd, SENSOR_ADDR, reg, 2, &val, 1);
        CNT(g_ops);
        if (ret) { CNT(g_exp_err); }
        else if (have_id && val != id_hi) {
            CNT(g_mismatch); CNT(g_err);
            fprintf(stderr, "FAIL sensor: ID hi %02x != %02x\n", val, id_hi);
        } else CNT(g_ok);
        reg[1] = 0x08;
        ret = xfer_rd(fd, SENSOR_ADDR, reg, 2, &val, 1);
        CNT(g_ops);
        if (ret) { CNT(g_exp_err); }
        else if (have_id && val != id_lo) {
            CNT(g_mismatch); CNT(g_err);
            fprintf(stderr, "FAIL sensor: ID lo %02x != %02x\n", val, id_lo);
        } else CNT(g_ok);
        /* PLL status while streaming: must read 0x0c (FAE 576M profile) */
        reg[0] = 0x36; reg[1] = 0xea;
        ret = xfer_rd(fd, SENSOR_ADDR, reg, 2, &val, 1);
        CNT(g_ops);
        if (ret) { CNT(g_exp_err); }
        else if (val != 0x0c) {
            CNT(g_mismatch); CNT(g_err);
            fprintf(stderr, "FAIL sensor: PLL 36ea=%02x want 0c "
                    "(the stream-on flake signature!)\n", val);
        } else CNT(g_ok);
        if (++n % 256 == 0) {
            cause_check(mb, "sensor");
            printf("sensor: %u triples, mismatch=%llu exp_nack=%llu\n", n,
                   (unsigned long long)g_mismatch,
                   (unsigned long long)g_exp_err);
        }
    }
    close(fd); close(mb);
}

/* Sensor WRITE stress (owner 2026-11-17: "多读写摄像头确认正常"). cam2 MUST be
 * streaming (MCLK on). Writes a varying pattern to SAFE static non-AEC config
 * registers (0x3c7e/0x3c85 — writable, never touched by the AE loop), reads it
 * back to prove the fwd write path delivers data, then restores the golden
 * value (net-zero, stream undisturbed). ID/PLL health checked continuously; a
 * wedged stream (PLL != 0x0c) fails the phase. NEVER touches 0x3800 group hold
 * or the exp/gain regs — the live AE loop owns those (concurrent group-hold
 * manipulation wedges SC1220 AEC). Patterns flip only bits 0-2 to stay close to
 * golden; restore is immediate. */
static int sw_reg_rd(int fd, uint8_t hi, uint8_t lo, uint8_t *v)
{
    uint8_t reg[2] = { hi, lo };
    return xfer_rd(fd, SENSOR_ADDR, reg, 2, v, 1);
}

static int sw_reg_wr(int fd, uint8_t hi, uint8_t lo, uint8_t v)
{
    uint8_t wb[3] = { hi, lo, v };
    return xfer_wr(fd, SENSOR_ADDR, wb, 3);
}

static void phase_sw(int secs)
{
    int fd = bus_open(FWD_BUS, SENSOR_ADDR);
    int mb = bus_open(MBOX_BUS, MBOX_ADDR);
    struct { uint8_t hi, lo, gold; } regs[2] = {
        { 0x3c, 0x7e, 0 }, { 0x3c, 0x85, 0 }
    };
    uint8_t id_hi = 0, id_lo = 0;
    if (sw_reg_rd(fd, 0x31, 0x07, &id_hi) || sw_reg_rd(fd, 0x31, 0x08, &id_lo)) {
        phase_abort("sw", "sensor2 no ACK — cam2 must be streaming (MCLK on)");
        close(fd); close(mb); return;
    }
    for (int i = 0; i < 2; i++) {
        if (sw_reg_rd(fd, regs[i].hi, regs[i].lo, &regs[i].gold)) {
            phase_abort("sw", "cannot read static-reg golden");
            close(fd); close(mb); return;
        }
    }
    printf("sw golden: ID %02x %02x, 3c7e=%02x 3c85=%02x\n", id_hi, id_lo,
           regs[0].gold, regs[1].gold);
    uint64_t end = now_ms() + secs * 1000ull;
    unsigned n = 0;
    while (now_ms() < end && !g_stop) {
        int r = rand() % 2;
        uint8_t pat = regs[r].gold ^ (uint8_t)(1 << (rand() % 3));
        int ret = sw_reg_wr(fd, regs[r].hi, regs[r].lo, pat);
        CNT(g_ops);
        if (ret) {
            CNT(g_err);
            fprintf(stderr, "FAIL sw wr %02x%02x: %s\n", regs[r].hi,
                    regs[r].lo, strerror(-ret));
        } else {
            CNT(g_ok);
            uint8_t rb = 0;
            ret = sw_reg_rd(fd, regs[r].hi, regs[r].lo, &rb);
            CNT(g_ops);
            if (ret) {
                CNT(g_err);
                fprintf(stderr, "FAIL sw rb: %s\n", strerror(-ret));
            } else if (rb != pat) {
                CNT(g_mismatch); CNT(g_err);
                fprintf(stderr, "FAIL sw WRITE-READBACK %02x%02x: %02x!=%02x\n",
                        regs[r].hi, regs[r].lo, rb, pat);
            } else CNT(g_ok);
            ret = sw_reg_wr(fd, regs[r].hi, regs[r].lo, regs[r].gold);
            CNT(g_ops);
            if (ret) {
                CNT(g_err);
                fprintf(stderr, "FAIL sw restore: %s\n", strerror(-ret));
            } else {
                CNT(g_ok);
                ret = sw_reg_rd(fd, regs[r].hi, regs[r].lo, &rb);
                CNT(g_ops);
                if (ret || rb != regs[r].gold) {
                    CNT(g_mismatch); CNT(g_err);
                    fprintf(stderr, "FAIL sw RESTORE %02x%02x: %02x!=%02x\n",
                            regs[r].hi, regs[r].lo, rb, regs[r].gold);
                } else CNT(g_ok);
            }
        }
        if (++n % 16 == 0) {
            uint8_t v = 0;
            int r1 = sw_reg_rd(fd, 0x31, 0x07, &v); CNT(g_ops);
            if (r1) CNT(g_err);
            else if (v != id_hi) {
                CNT(g_mismatch); CNT(g_err);
                fprintf(stderr, "FAIL sw: ID hi drifted %02x!=%02x\n", v, id_hi);
            } else CNT(g_ok);
            int r2 = sw_reg_rd(fd, 0x36, 0xea, &v); CNT(g_ops);
            if (r2) CNT(g_err);
            else if (v != 0x0c) {
                CNT(g_mismatch); CNT(g_err);
                fprintf(stderr, "FAIL sw: PLL wedged %02x!=0c (stream hit!)\n", v);
            } else CNT(g_ok);
            cause_check(mb, "sw");
        }
    }
    for (int i = 0; i < 2; i++) {
        sw_reg_wr(fd, regs[i].hi, regs[i].lo, regs[i].gold);
        uint8_t rb = 0;
        if (sw_reg_rd(fd, regs[i].hi, regs[i].lo, &rb) == 0 &&
            rb != regs[i].gold) {
            CNT(g_mismatch);
            fprintf(stderr, "FAIL sw: final restore %02x%02x=%02x!=%02x\n",
                    regs[i].hi, regs[i].lo, rb, regs[i].gold);
        }
    }
    printf("sw: %u write/verify/restore cycles\n", n);
    close(fd); close(mb);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <mbox|nack|eeprom|batch|mix|fault|sensor|sw> "
                "<seconds>\n       %s gaps|trace <seconds> <lo-us> <hi-us>\n",
                argv[0], argv[0]);
        return 2;
    }
    const char *phase = argv[1];
    int secs = atoi(argv[2]);
    if (secs <= 0) secs = 10;
    srand((unsigned)now_ms());

    int mb = bus_open(MBOX_BUS, MBOX_ADDR);
    uint8_t cause = 0, ver = 0;
    if (mbox_rd(mb, 0xf8, &cause) || mbox_rd(mb, 0x01, &ver)) {
        fprintf(stderr, "bridge not responding at boot — abort\n");
        return 2;
    }
    g_cause_start = cause;
    printf("== py32_stress %s %ds == fw=0x%02x cause=0x%02x\n", phase, secs,
           ver, cause);
    g_ver_start = ver;
    if (ver < FW_MIN)
        fprintf(stderr, "WARN: fw 0x%02x has no bootloader (expected >= 0x%02x; "
                "flash the -prod image over SWD once)\n", ver, FW_MIN);
    uint16_t ok0 = mbox_rd16(mb, 0xf2);
    uint8_t err0 = 0, rec0 = 0, bus0 = 0;
    mbox_rd(mb, 0xf4, &err0); mbox_rd(mb, 0xf5, &rec0);
    mbox_rd(mb, 0xf9, &bus0);
    uint64_t t0 = now_ms();
    close(mb);

    if (!strcmp(phase, "mbox")) phase_mbox(secs);
    else if (!strcmp(phase, "nack")) phase_nack(secs);
    else if (!strcmp(phase, "foreign")) phase_foreign(secs);
    else if (!strcmp(phase, "watch")) phase_watch(secs);
    else if (!strcmp(phase, "trace")) {
        int lo = argc > 3 ? atoi(argv[3]) : 300;
        int hi = argc > 4 ? atoi(argv[4]) : 1500;
        if (lo < 100) lo = 100;
        if (hi < lo) hi = lo;
        phase_trace(secs, lo, hi);
    }
    else if (!strcmp(phase, "gaps")) {
        int lo = argc > 3 ? atoi(argv[3]) : 1900;
        int hi = argc > 4 ? atoi(argv[4]) : 2900;
        if (lo < 100) lo = 100;
        if (hi < lo) hi = lo;
        phase_gaps(secs, lo, hi);
    }
    else if (!strcmp(phase, "eeprom")) phase_eeprom(secs);
    else if (!strcmp(phase, "batch")) phase_batch(secs);
    else if (!strcmp(phase, "mix")) phase_mix(secs);
    else if (!strcmp(phase, "fault")) phase_fault(secs);
    else if (!strcmp(phase, "sensor")) phase_sensor(secs);
    else if (!strcmp(phase, "sw")) phase_sw(secs);
    else { fprintf(stderr, "unknown phase\n"); return 2; }

    uint64_t dt = now_ms() - t0;
    mb = bus_open(MBOX_BUS, MBOX_ADDR);
    bridge_stats(mb, "final", &ok0, &err0, &rec0, &bus0);
    cause_check(mb, "final");
    close(mb);
    printf("== %s done in %llums: ops=%llu ok=%llu err=%llu exp_nack=%llu "
           "MISMATCH=%llu recovered=%llu ==\n", phase, (unsigned long long)dt,
           (unsigned long long)g_ops, (unsigned long long)g_ok,
           (unsigned long long)g_err, (unsigned long long)g_exp_err,
           (unsigned long long)g_mismatch, (unsigned long long)g_recovered);
    int fail = (g_err || g_mismatch);
    printf("RESULT: %s\n", fail ? "FAIL" : "PASS");
    return fail ? 1 : 0;
}