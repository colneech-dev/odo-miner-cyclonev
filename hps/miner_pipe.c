/*
 * miner_pipe.c — Stratum mining daemon for the PIPELINED OdoCrypt FPGA core.
 *
 * Counterpart to miner.c (sequential FSM). The pipelined bitstream bakes the
 * epoch in and free-runs, so this daemon is much simpler than the FSM one:
 *   - no epoch-table streaming (verify the baked-in REG_PIPE_SEED instead),
 *   - no nonce-range allocation (the core sweeps all nonces continuously),
 *   - on each new job: build the header, write header+target+COMMIT,
 *   - poll the found-FIFO, validate each nonce against the current job with the
 *     oracle (== upstream odocrypt.cpp), and submit the ones that meet target.
 *
 * Validating against the *current* job is also the stale-job guard: a nonce
 * computed for a previous header (one that slipped past the wrapper's settle
 * window) recomputes to a non-qualifying hash and is dropped.
 *
 * Usage: odo-miner-pipe <host> <port> <worker> [pass]
 *   (or STRATUM_HOST / STRATUM_PORT / STRATUM_WORKER env vars)
 */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE          /* sync(), reboot() */

#include "stratum.h"
#include "job.h"
#include "odocrypt_header.h"
#include "odocrypt_state.h"
#include "KeccakP-800-SnP.h"
#include "miner_io_pipe.h"
#include "thermal.h"
#include "reject_log.h"
#include "near_miss.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include <signal.h>
#include <time.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <sys/reboot.h>
#include <sys/stat.h>

static volatile sig_atomic_t g_term = 0;
static void on_sig(int s) { (void)s; g_term = 1; }

/* Epoch state for share validation — generated once to match the bitstream. */
static odo_epoch_state_t g_epoch;

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { ms / 1000u, (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
}

/* OdoCrypt + Keccak PoW for (header, nonce), nonce injected at bytes 76..79. */
static void compute_pow(const uint8_t header[80], uint32_t nonce, uint8_t hash[32])
{
    uint8_t st[KeccakP800_stateSizeInBytes];
    memset(st, 0, sizeof(st));
    memcpy(st, header, 80);
    st[76] = (uint8_t)(nonce);       st[77] = (uint8_t)(nonce >> 8);
    st[78] = (uint8_t)(nonce >> 16); st[79] = (uint8_t)(nonce >> 24);
    st[80] = 1;
    odo_encrypt(&g_epoch, st, st);
    KeccakP800_Permute_12rounds(st);
    memcpy(hash, st, 32);
}

/* uint256 hash <= target (little-endian, byte[31] = MSB). */
static int target_met(const uint8_t hash[32], const uint8_t target[32])
{
    for (int i = 31; i >= 0; i--) {
        if (hash[i] < target[i]) return 1;
        if (hash[i] > target[i]) return 0;
    }
    return 1;
}

/* -----------------------------------------------------------------------
 * Status JSON — same schema odod writes, so odo-ui / odo-webd render the
 * pipelined miner on the screen + web dashboard with no changes.
 * ---------------------------------------------------------------------- */
static struct {
    char     pool[80];
    int      connected;
    char     job_id[JOB_MAX_JOBID_LEN];
    uint32_t epoch;             /* CURRENT JOB's epoch (overwritten per job)  */
    uint32_t bitstream_epoch;   /* FPGA's baked-in epoch (fixed at startup) -
                                  * the authoritative epoch-renewal trigger is
                                  * epoch != bitstream_epoch, not a wall-clock
                                  * guess (see epoch-update.sh) */
    uint32_t epoch_interval;
    uint64_t found;
    uint64_t shares;
    uint64_t shares_accepted;   /* pool-confirmed result:true (H3)  */
    uint64_t shares_rejected;   /* pool-confirmed result:false (H3) */
    time_t   last_share;
    time_t   started;
    double   work_acc;        /* cumulative expected hashes from accepted shares */
    double   hashrate;        /* H/s = work_acc / uptime (pool-style estimate)   */
    double   best_diff_session; /* highest difficulty share this run */
    double   best_diff_alltime; /* highest difficulty share ever (persisted) */
    uint64_t blocks_found;      /* shares that ALSO met the network target,
                                  * ever (persisted) — a genuine found block,
                                  * not just a pool share */
    time_t   last_block;        /* unix time of the most recent block (0 = none yet) */
    int      temp_c;            /* DS18B20 reading, -1 = no sensor/no reading yet */
    int      fan_pct;           /* current commanded fan speed, 0-100 (%) */
    int      fan_rpm;           /* tach-measured RPM, -1 = no tach */
    int      pool_slot;         /* active pool: 1 = primary, 2 = backup */
    int      pool_count;        /* number of configured pools (1 or 2) */
} g_st;

/* UI control files (odo-ui touches these; the daemon polls them): */
#define FAN_BOOST_PATH   "/run/odod/fan_boost"     /* present => force fan 100% */
#define RESET_STATS_PATH "/run/odod/reset_stats"   /* present => reset session stats */

/* -----------------------------------------------------------------------
 * Thermal monitoring runs on its own thread so a tach-sampling window
 * (thermal_tach_rpm blocks for its full duration) never delays draining
 * the FPGA's 1-deep found-FIFO. g_therm_mu only guards the three fields
 * above between this thread and status_write() on the main thread.
 * ---------------------------------------------------------------------- */
static pthread_mutex_t g_therm_mu = PTHREAD_MUTEX_INITIALIZER;

/* Reset button (pio_thermal bit2): hold ~2 s to reboot. Polled at 10 Hz during
 * the thermal thread's idle window; the line idles high, so a floating/unpressed
 * pin never triggers, and the long hold rules out accidental brushes. */
#define RESET_HOLD_TICKS  20   /* 20 x 100 ms = ~2 s held */

static void *thermal_thread(void *arg)
{
    (void)arg;
    if (thermal_init() != 0)
        fprintf(stderr, "[pipe] thermal_init failed; fan control disabled\n");

    int reset_held = 0;
    int read_fail = 0;
    while (!g_term) {
        int t;
        if (thermal_read_c(&t) == 0) {
            read_fail = 0;
            if (access(FAN_BOOST_PATH, F_OK) == 0)
                thermal_fan_set_pct(100);   /* UI-forced full speed (soak/stress) */
            else
                thermal_fan_update(t);       /* normal temperature ramp */
            int rpm = thermal_tach_rpm(200);
            pthread_mutex_lock(&g_therm_mu);
            g_st.temp_c  = t;
            g_st.fan_pct = thermal_fan_state();
            g_st.fan_rpm = rpm;
            pthread_mutex_unlock(&g_therm_mu);
        } else if (++read_fail >= 3) {
            /* Sustained sensor-read failure: force the fan to full as a
             * thermal-safety default rather than holding the last duty — this
             * board browns out at T=6 if it overheats. */
            thermal_fan_set_pct(100);
            pthread_mutex_lock(&g_therm_mu);
            g_st.fan_pct = thermal_fan_state();
            pthread_mutex_unlock(&g_therm_mu);
        }
        /* Idle window doubles as the reset-button poll (10 Hz). */
        for (int i = 0; i < 20 && !g_term; i++) {
            if (thermal_reset_pressed()) {
                if (++reset_held >= RESET_HOLD_TICKS) {
                    /* reboot() directly — NOT system("reboot"): fork() in this
                     * worker thread while the main thread holds malloc/stdio
                     * locks can deadlock the child before exec. sync()+reboot()
                     * are bare syscalls, no fork. */
                    fprintf(stderr, "[pipe] reset button held -- rebooting\n");
                    sync();
                    reboot(RB_AUTOBOOT);
                    fprintf(stderr, "[pipe] reboot() failed: %s\n", strerror(errno));
                    reset_held = 0;
                }
            } else {
                reset_held = 0;
            }
            sleep_ms(100);
        }
    }
    thermal_shutdown();
    return NULL;
}

/* -----------------------------------------------------------------------
 * best_diff_alltime / blocks_found persistence — separate file from the FSM
 * daemon's /var/lib/odod/stats (different share-counting semantics; only
 * the all-time records would make sense to share, not worth the format
 * coordination between two independently-evolving daemons).
 * ---------------------------------------------------------------------- */
#define PIPE_STATS_PATH "/var/lib/odod/stats_pipe"

static void stats_load(void)
{
    FILE *f = fopen(PIPE_STATS_PATH, "r");
    if (!f) return;
    double best = 0.0;
    unsigned long long blocks = 0;
    /* THIRD FIELD, last_block (unix time), added 2026-12-04: it was not saved
     * before, so a restart reported last_block=0 and the UI could not say how
     * long ago a block was found. An old two-field file still loads. */
    long long last_block = 0;
    int n = fscanf(f, "%lf %llu %lld", &best, &blocks, &last_block);
    if (n >= 3 && last_block > 0)
        g_st.last_block = (time_t)last_block;
    if (n >= 1)
        g_st.best_diff_alltime = best;
    if (n >= 2)
        g_st.blocks_found = blocks;
    fclose(f);
}

static void stats_save(void)
{
    FILE *f = fopen(PIPE_STATS_PATH ".tmp", "w");
    if (!f) return;
    fprintf(f, "%.6g %" PRIu64 " %lld\n", g_st.best_diff_alltime, g_st.blocks_found,
            (long long)g_st.last_block);
    fclose(f);
    rename(PIPE_STATS_PATH ".tmp", PIPE_STATS_PATH);
}

/* Difficulty of a 32-byte LE hash relative to the OdoCrypt diff-1 target
 * (0xFFFF << 208). Uses the top bytes for a good double approximation.
 * Mirrors miner.c's hash_to_difficulty exactly (same diff-1 convention). */
static double hash_to_difficulty(const uint8_t hash_le[32])
{
    double h = 0.0;
    int i;
    for (i = 31; i >= 24; i--)
        h = h * 256.0 + (double)hash_le[i];
    if (h < 1.0) {
        for (i = 23; i >= 16; i--)
            h = h * 256.0 + (double)hash_le[i];
        if (h < 1.0) return 1e15;
        return (double)0xFFFF0000U / h * 18446744073709551616.0;
    }
    return (double)0xFFFF0000U / h;
}

/* Expected number of hashes represented by one share at this target:
 * P(hash <= target) = target / 2^256, so each accepted share is ~2^256/target
 * hashes of work. The free-running core has no hardware hash counter, so this
 * statistical estimate (summed over accepted shares / uptime) is the only sound
 * hashrate measure — the found nonces themselves are random, not a sweep count.
 * target is little-endian (byte[31] = MSB). */
static double share_work(const uint8_t target[32])
{
    double tv = 0.0;
    for (int i = 31; i >= 0; i--) tv = tv * 256.0 + (double)target[i];
    if (tv <= 0.0) return 0.0;
    return ldexp(1.0, 256) / tv;          /* 2^256 / target */
}

/* Monotonic seconds — immune to the wall-clock step when the board's clock
 * syncs after boot (using time(NULL) for elapsed gave uptime ~= now and
 * hashrate ~= 0 because g_st.started was captured at ~unix 0). */
static double g_mono_start;
static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ---- pool rejects: which share, and why (reject_log.h) ---------------------------------------------------------
 * stratum.c prints the raw reply, which names only a request id. Every submit is remembered by id here, and the
 * stratum client's on_submit_result hook turns a reject into one line carrying the pool's reason, the job and the
 * nonce, in the journal AND in a size-bounded file that survives journal rotation and reboots. */
#define PIPE_REJECT_PATH      "/var/lib/odod/rejects.log"
#define PIPE_REJECT_MAX_BYTES (256 * 1024)       /* then renamed to .1: at most ~512 KB in all */

static struct submit_ring g_subring;

/* near_miss.h: a share at least this fraction of its job's NETWORK difficulty is logged (never sampled).
 * ODOD_NEAR_MISS_RATIO overrides the default 0.1; read in main(). */
static double g_near_miss_ratio = NEAR_MISS_RATIO_DEFAULT;

static void reject_persist(const char *text)
{
    struct stat sb;
    if (stat(PIPE_REJECT_PATH, &sb) == 0 && sb.st_size > PIPE_REJECT_MAX_BYTES)
        (void)rename(PIPE_REJECT_PATH, PIPE_REJECT_PATH ".1");
    FILE *f = fopen(PIPE_REJECT_PATH, "a");
    if (!f) {
        static int moaned;            /* once: a log that cannot be written is worth one line, not one per reject */
        if (!moaned) {
            moaned = 1;
            fprintf(stderr, "[pipe] cannot write %s: %s -- rejects will only be in the journal\n",
                    PIPE_REJECT_PATH, strerror(errno));
        }
        return;
    }
    time_t now = time(NULL);
    struct tm tmv;
    char ts[32] = "?";
    if (gmtime_r(&now, &tmv))
        strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tmv);
    fprintf(f, "%s %s\n", ts, text);
    fclose(f);
}

static void on_submit_result(void *user, uint64_t id, bool accepted, const char *line)
{
    (void)user;
    if (accepted)
        return;
    char reason[REJECT_REASON_MAX];
    char text[256];
    long code;
    reject_extract(line, reason, sizeof reason, &code);
    reject_format(text, sizeof text, id, reason, code, submit_ring_find(&g_subring, id), time(NULL));
    printf("[pipe] %s\n", text);
    reject_persist(text);
}

/* stratum_init() memsets the context, so the hook must be installed again after EVERY init (pool failover too). */
static void install_stratum_hooks(stratum_ctx_t *st)
{
    st->on_submit_result = on_submit_result;
    st->on_submit_result_user = NULL;
}

/* stratum_submit_share() plus the bookkeeping that lets a later reject name its share. */
static int submit_tracked(stratum_ctx_t *st, const job_t *job, uint32_t nonce)
{
    int rc = stratum_submit_share(st, job, nonce);
    if (rc == 0)
        submit_ring_put(&g_subring, st->next_id - 1, job->job_id, nonce, time(NULL));
    return rc;
}

static void status_write(void)
{
    const char *path = getenv("ODOD_STATUS_FILE");
    if (!path) path = "/run/odod/status.json";
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    time_t now = time(NULL);
    double up = mono_s() - g_mono_start;          /* elapsed, clock-step safe */
    g_st.hashrate = (up > 0.0) ? g_st.work_acc / up : 0.0;
    /* long long, not long: on 32-bit ARM `long` is 32-bit and these Unix-time
     * values truncate past 2038 (the epoch sum already sits near 1.78e9). */
    long long enext = (g_st.epoch && g_st.epoch_interval)
               ? (long long)g_st.epoch + (long long)g_st.epoch_interval : 0LL;
    pthread_mutex_lock(&g_therm_mu);
    int temp_c = g_st.temp_c, fan_pct = g_st.fan_pct, fan_rpm = g_st.fan_rpm;
    pthread_mutex_unlock(&g_therm_mu);
    fprintf(f,
        "{\n"
        "  \"pool\": \"%s\",\n"
        "  \"connected\": %s,\n"
        "  \"core\": \"pipelined\",\n"
        "  \"job_id\": \"%s\",\n"
        "  \"epoch\": %" PRIu32 ",\n"
        "  \"bitstream_epoch\": %" PRIu32 ",\n"
        "  \"epoch_interval\": %" PRIu32 ",\n"
        "  \"epoch_next\": %lld,\n"
        "  \"hashrate\": %.1f,\n"
        "  \"hashes_total\": 0,\n"
        "  \"shares_found\": %" PRIu64 ",\n"
        "  \"shares_submitted\": %" PRIu64 ",\n"
        "  \"shares_accepted\": %" PRIu64 ",\n"
        "  \"shares_rejected\": %" PRIu64 ",\n"
        "  \"last_share\": %lld,\n"
        "  \"best_diff_session\": %.6g,\n"
        "  \"best_diff_alltime\": %.6g,\n"
        "  \"blocks_found\": %" PRIu64 ",\n"
        "  \"last_block\": %lld,\n"
        "  \"temp_c\": %d,\n"
        "  \"fan_duty_pct\": %d,\n"
        "  \"fan_rpm\": %d,\n"
        "  \"backend\": \"%s\",\n"
        "  \"pool_slot\": %d,\n"
        "  \"pool_count\": %d,\n"
        "  \"uptime\": %lld,\n"
        "  \"updated\": %lld\n"
        "}\n",
        g_st.pool, g_st.connected ? "true" : "false", g_st.job_id,
        g_st.epoch, g_st.bitstream_epoch, g_st.epoch_interval, enext, g_st.hashrate,
        g_st.found, g_st.shares, g_st.shares_accepted, g_st.shares_rejected,
        (long long)g_st.last_share,
        g_st.best_diff_session, g_st.best_diff_alltime,
        g_st.blocks_found, (long long)g_st.last_block,
        temp_c, fan_pct, fan_rpm, miner_io_pipe_backend(),
        g_st.pool_slot, g_st.pool_count,
        (long long)up, (long long)now);
    fclose(f);
    rename(tmp, path);
}

int main(int argc, char **argv)
{
    const char *host   = argc > 1 ? argv[1] : getenv("STRATUM_HOST");
    const char *port   = argc > 2 ? argv[2] : getenv("STRATUM_PORT");
    const char *worker = argc > 3 ? argv[3] : getenv("STRATUM_WORKER");
    const char *pass   = argc > 4 ? argv[4] : "x";
    if (!host || !port || !worker) {
        fprintf(stderr, "usage: %s <host> <port> <worker> [pass]\n", argv[0]);
        return 1;
    }

    signal(SIGINT,  on_sig);
    signal(SIGTERM, on_sig);

    if (miner_io_pipe_init() != 0) {
        fprintf(stderr, "[pipe] miner_io_pipe_init failed (run as root?)\n");
        return 1;
    }
    uint32_t seed = miner_io_pipe_seed();
    uint32_t ver  = miner_io_pipe_version();
    printf("[pipe] FPGA epoch=%" PRIu32 " (0x%08" PRIx32 ") version=0x%08" PRIx32 "\n",
           seed, seed, ver);
    odo_epoch_generate(&g_epoch, seed);   /* validation uses the baked-in epoch */

    /* Optional backup pool: tried alternately after each failed connect. */
    const char *hosts[2] = { host, getenv("ODOD_POOL_HOST2") };
    const char *ports[2] = { port, getenv("ODOD_POOL_PORT2") };
    int n_pools  = (hosts[1] && hosts[1][0] && ports[1] && ports[1][0]) ? 2 : 1;
    int pool_idx = 0;
    if (n_pools > 1)
        printf("[pipe] backup pool configured: %s:%s\n", hosts[1], ports[1]);

    /* Seed the status struct: pool string, epoch params, start time. */
    snprintf(g_st.pool, sizeof(g_st.pool), "%s:%s", host, port);
    g_st.pool_count      = n_pools;
    g_st.pool_slot       = pool_idx + 1;
    g_st.epoch           = seed;   /* overwritten per job below */
    g_st.bitstream_epoch = seed;   /* fixed: what's actually baked into the FPGA */
    g_st.started = time(NULL);
    g_st.temp_c  = -1;             /* no reading yet */
    g_st.fan_rpm = -1;
    g_mono_start = mono_s();       /* clock-step-safe uptime baseline */
    stats_load();                  /* best_diff_alltime, survives reboots */
    status_write();

    pthread_t therm_tid;
    int have_therm = (pthread_create(&therm_tid, NULL, thermal_thread, NULL) == 0);
    if (!have_therm)
        fprintf(stderr, "[pipe] failed to start thermal thread\n");

    stratum_ctx_t st;
    if (stratum_init(&st, host, port, worker, pass) != 0) {
        fprintf(stderr, "[pipe] stratum_init failed\n");
        miner_io_pipe_shutdown();
        return 1;
    }
    g_st.epoch_interval = st.odo_interval;   /* from ODO_TESTNET/ODO_EPOCH_INTERVAL */
    install_stratum_hooks(&st);
    g_near_miss_ratio = near_miss_ratio_parse(getenv("ODOD_NEAR_MISS_RATIO"));
    if (g_near_miss_ratio != NEAR_MISS_RATIO_DEFAULT)
        printf("[pipe] NEAR-MISS logging: shares >= %.3g of the network difficulty\n",
               g_near_miss_ratio);

    job_t cur; job_init(&cur);
    int have_cur = 0;
    uint64_t found = 0, shares = 0, stale = 0;
    time_t last_status = 0;

    while (!g_term) {
        if (stratum_connect(&st) != 0) {
            fprintf(stderr, "[pipe] connect %s:%s failed; retry in 5 s\n",
                    hosts[pool_idx], ports[pool_idx]);
            g_st.connected = 0;
            status_write();
            if (n_pools > 1) {
                pool_idx = (pool_idx + 1) % n_pools;
                g_st.pool_slot = pool_idx + 1;
                if (stratum_init(&st, hosts[pool_idx], ports[pool_idx], worker, pass) != 0) {
                    /* Only fails on NULL args, which can't happen here (all four
                     * come from validated argv/env at startup) — but don't mine
                     * blind against a zeroed ctx if that assumption ever breaks. */
                    fprintf(stderr, "[pipe] stratum_init failed for backup pool %s:%s\n",
                            hosts[pool_idx], ports[pool_idx]);
                    sleep_ms(5000);
                    continue;
                }
                g_st.epoch_interval = st.odo_interval;
                install_stratum_hooks(&st);
                snprintf(g_st.pool, sizeof(g_st.pool), "%s:%s",
                         hosts[pool_idx], ports[pool_idx]);
                printf("[pipe] switching to pool %s:%s\n",
                       hosts[pool_idx], ports[pool_idx]);
            }
            sleep_ms(5000);
            continue;
        }
        printf("[pipe] connected to %s:%s\n", hosts[pool_idx], ports[pool_idx]);
        have_cur = 0;
        g_st.connected = 1;
        status_write();

        while (!g_term) {
            /* WS3b: pace the loop on the found-nonce wait, then service stratum
             * non-blocking. The UIO backend blocks on the found-nonce IRQ (waking
             * the drain the instant a nonce lands); the /dev/mem backend does a
             * bounded ~5 ms nap (returning early if one is already pending), so
             * both keep the ~200/s drain that the 1-deep found-latch needs (a
             * 50 ms cap previously dropped most finds, incl. potential blocks).
             *
             * A negative return means the backend itself has faulted (mmap/fd
             * gone bad) — spinning on that with no backoff would peg the single
             * ARM core with no chance of recovery. Back off and let the loop's
             * own connection-retry cadence apply; if the fault is permanent, the
             * hardware watchdog (if enabled) or an operator restart recovers it. */
            if (miner_io_pipe_wait(5) < 0) {
                fprintf(stderr, "[pipe] miner_io backend error; backing off\n");
                sleep_ms(1000);
                continue;
            }
            if (stratum_poll(&st, 0) < 0) {
                fprintf(stderr, "[pipe] poll error; reconnecting\n");
                break;
            }

            /* Drain the found-FIFO FIRST, validating against whatever job is
             * CURRENTLY live in `cur` — a nonce sitting in the FIFO was found
             * for that job, not for a new job that might arrive this same
             * iteration below. Doing this before a possible dispatch() of a new
             * job (which used to happen first) prevents a genuine find from
             * being checked against the wrong header and silently bucketed as
             * stale — that was a guaranteed miss on every job switch, not just
             * a race window, since dispatch() ran unconditionally before drain
             * whenever a new job had already arrived in the same tick.
             *
             * Bounded to one FIFO depth's worth of iterations (the hardware FIFO
             * is 8 deep) plus margin, so a stuck FSTATUS.VALID (hardware fault)
             * can't turn this into an infinite loop. */
            if (have_cur) {
                uint32_t nonce;
                int drained = 0;
                while (drained++ < 64 && miner_io_pipe_poll(&nonce) == 0) {
                    found++;
                    g_st.found = found;
                    uint8_t h[32];
                    compute_pow(cur.header, nonce, h);
                    if (target_met(h, cur.share_target)) {
                        if (submit_tracked(&st, &cur, nonce) == 0) {
                            shares++;
                            g_st.shares     = shares;
                            g_st.last_share = time(NULL);
                            g_st.work_acc  += share_work(cur.share_target);
                            double d = hash_to_difficulty(h);
                            if (d > g_st.best_diff_session)
                                g_st.best_diff_session = d;
                            int new_best = (d > g_st.best_diff_alltime);
                            if (new_best)
                                g_st.best_diff_alltime = d;
                            int is_block = target_met(h, cur.target);
                            if (is_block) {
                                g_st.blocks_found++;
                                g_st.last_block = time(NULL);
                                printf("[pipe] *** BLOCK FOUND *** job=%s nonce=0x%08"
                                       PRIx32 " diff=%.6g (blocks_found=%" PRIu64 ")\n",
                                       cur.job_id, nonce, d, g_st.blocks_found);
                            }
                            /* NEAR-MISS: a share that was a sizeable fraction of a block. The per-share SHARE lines
                             * rotate out of the journal in ~2 days, so the closest this board has come would
                             * otherwise be unanswerable. Rare, hence always logged (see near_miss.h).
                             * hash_to_difficulty() of the network TARGET is the network difficulty in the same
                             * diff-1 convention as the share's d. */
                            if (!is_block) {
                                double nd = hash_to_difficulty(cur.target);
                                if (near_miss_hit(d, nd, g_near_miss_ratio))
                                    printf("[pipe] NEAR-MISS job=%s nonce=0x%08" PRIx32
                                           " diff=%.6g net=%.6g ratio=%.3f\n",
                                           cur.job_id, nonce, d, nd, d / nd);
                            }
                            if (new_best || is_block)
                                stats_save();
                            printf("[pipe] SHARE job=%s nonce=0x%08" PRIx32
                                   " diff=%.6g (found=%" PRIu64 " shares=%" PRIu64 ")\n",
                                   cur.job_id, nonce, d, found, shares);
                        } else {
                            fprintf(stderr, "[pipe] stratum_submit_share failed\n");
                        }
                    } else {
                        stale++;   /* old-header nonce past the settle window — drop */
                    }
                }
            }

            job_t nj;
            if (stratum_get_job(&st, &nj)) {
                int same = have_cur && job_same(&nj, &cur);
                if (!same) {
                    cur = nj;
                    have_cur = 1;
                    if (cur.epoch != seed) {
                        fprintf(stderr, "[pipe] WARN job epoch %" PRIu32
                                " != bitstream epoch %" PRIu32 " — bitstream stale;"
                                " shares invalid until reconfigure (Phase 2)\n",
                                cur.epoch, seed);
                    }
                    odocrypt_build_header(&cur, cur.header);
                    miner_io_pipe_dispatch(cur.header, cur.share_target);
                    snprintf(g_st.job_id, sizeof(g_st.job_id), "%s", cur.job_id);
                    g_st.epoch = cur.epoch;
                    printf("[pipe] new job id=%s epoch=%" PRIu32 " dispatched\n",
                           cur.job_id, cur.epoch);
                }
            }
            if (!have_cur) goto status_tick;

        status_tick:
            /* Refresh status.json ~every 3 s for odo-ui / odo-webd. */
            {
                time_t now = time(NULL);
                if (now - last_status >= 3) {
                    last_status = now;
                    /* UI-requested session reset: clear best-diff + restart the
                     * hashrate average. Pool-confirmed share counts are left
                     * alone (they mirror the pool's authoritative view). */
                    if (access(RESET_STATS_PATH, F_OK) == 0) {
                        unlink(RESET_STATS_PATH);
                        g_st.best_diff_session = 0.0;
                        g_st.work_acc = 0.0;
                        g_mono_start = mono_s();
                    }
                    stratum_share_stats(&st, &g_st.shares_accepted,
                                        &g_st.shares_rejected);
                    status_write();
                }
            }
        }
        g_st.connected = 0;
        status_write();
        stratum_disconnect(&st);
    }

    stratum_destroy(&st);
    miner_io_pipe_shutdown();
    if (have_therm)
        pthread_join(therm_tid, NULL);
    printf("[pipe] exit: found=%" PRIu64 " shares=%" PRIu64 " stale=%" PRIu64 "\n",
           found, shares, stale);
    return 0;
}
