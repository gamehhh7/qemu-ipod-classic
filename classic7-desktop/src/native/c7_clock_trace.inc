/*
 * Classic7 audio-pacing diagnostic for H-R123-ICOUNT-NONIDLE-GAP.
 *
 * Opt-in only: CLASSIC7_ICOUNT_GAP=1. When the variable is unset or "0"
 * every hook returns after a once-cached check. Sleep stays on by
 * default, fixed shift is unchanged, and this code never writes guest
 * state, vm_clock_warp_start, qemu_icount, or qemu_icount_bias.
 *
 * Host monotonic time since the previous sample is charged to the bucket
 * latched then:
 *   exec    - some CPU is not idle (warp will not arm)
 *   warp    - all CPUs idle and vm_clock_warp_start > 0
 *             (a warp was recorded; fixed-shift leaves the field 0
 *             until then, and -1 means no warp is in progress)
 *   gap     - all CPUs idle and no warp is recorded
 *             (wall neither executing nor inside an idle warp)
 *   stopped - runstate is not running (kept out of the three buckets)
 *
 * About every 5s a single stderr line reports nanoseconds in each bucket
 * since the previous line, plus how often icount_start_warp_timer
 * returned early for !all_cpu_threads_idle(), for no deadline, or took
 * the sleep-disabled bias jump.
 */
#define C7_GAP_REPORT_NS (5 * NANOSECONDS_PER_SECOND)

enum {
    C7_EXEC = 0,
    C7_WARP,
    C7_GAP,
    C7_STOPPED,
    C7_NBUCKET
};

enum {
    C7_EV_NONE = 0,
    C7_EV_NOT_IDLE,
    C7_EV_NO_DEADLINE,
    C7_EV_SLEEP_OFF
};

/* Static storage is unlocked; qemu_spin_init() stores 0. */
static QemuSpin c7_gap_lock;
static int c7_gap_on = -1;
static int c7_latched = C7_STOPPED;
static int c7_have_sample;
static int64_t c7_last_ns;
static int64_t c7_report_ns;
static int64_t c7_ns[C7_NBUCKET];
static uint64_t c7_ret_not_idle;
static uint64_t c7_ret_no_deadline;
static uint64_t c7_sleep_off;

static bool c7_gap_enabled(void)
{
    int v = qatomic_read(&c7_gap_on);

    if (unlikely(v < 0)) {
        const char *e = getenv("CLASSIC7_ICOUNT_GAP");

        /*
         * "1" enables. Unset and "0" stay off. Any other non-empty
         * value also enables so the flag is not spelling-sensitive.
         */
        v = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
        qatomic_set(&c7_gap_on, v);
    }
    return v == 1;
}

/* Candidate-only, opt-in read-only attribution of rejected warp starts. */
static void c7_wake_observe(void)
{
    static int enabled = -1;
    static QemuSpin lock;
    static int64_t since;
    static uint64_t halted, runnable, queued, stop;
    static struct { uint32_t mask; uint64_t pc, n; } bins[16];
    CPUState *cpu;
    int64_t now;
    int i;

    if (qatomic_read(&enabled) < 0) {
        const char *e = getenv("CLASSIC7_ICOUNT_WAKE");
        qatomic_set(&enabled, e && *e && *e != '0');
    }
    if (!qatomic_read(&enabled)) {
        return;
    }
    now = get_clock();
    qemu_spin_lock(&lock);
    if (!since) {
        since = now;
    }
    CPU_FOREACH(cpu) {
        uint32_t mask;
        uint64_t pc;
        if (cpu_thread_is_idle(cpu)) {
            continue;
        }
        mask = qatomic_read(&cpu->interrupt_request);
        pc = CPU_GET_CLASS(cpu)->get_pc(cpu);
        halted += !!cpu->halted;
        runnable += !cpu->halted;
        queued += !cpu_work_list_empty(cpu);
        stop += !!cpu->stop;
        for (i = 0; i < 16; i++) {
            if (!bins[i].n || (bins[i].mask == mask && bins[i].pc == pc)) {
                bins[i].mask = mask;
                bins[i].pc = pc;
                bins[i].n++;
                break;
            }
        }
    }
    if (now - since >= 5000000000LL) {
        fprintf(stderr, "classic7-icount-wake: wall_ns=%" PRId64
                " halted=%" PRIu64 " runnable=%" PRIu64
                " queued=%" PRIu64 " stop=%" PRIu64 "\n",
                now - since, halted, runnable, queued, stop);
        for (i = 0; i < 16; i++) {
            if (bins[i].n) {
                fprintf(stderr, "classic7-icount-wake-bin: mask=%08x pc=%"
                        PRIx64 " n=%" PRIu64 "\n",
                        bins[i].mask, bins[i].pc, bins[i].n);
                bins[i].n = 0;
            }
        }
        halted = runnable = queued = stop = 0;
        since = now;
    }
    qemu_spin_unlock(&lock);
}

static int c7_gap_classify(void)
{
    unsigned seq;
    int64_t warp_start;

    if (!runstate_is_running()) {
        return C7_STOPPED;
    }
    /*
     * Not-idle wins over an armed warp. icount_start_warp_timer refuses
     * to arm while any CPU is runnable, so that wall time is "exec"
     * even if a previous warp has not been accounted yet.
     */
    if (!all_cpu_threads_idle()) {
        return C7_EXEC;
    }
    do {
        seq = seqlock_read_begin(&timers_state.vm_clock_seqlock);
        warp_start = timers_state.vm_clock_warp_start;
    } while (seqlock_read_retry(&timers_state.vm_clock_seqlock, seq));
    /*
     * icount_warp_rt treats only -1 as "no warp". Fixed shift never
     * stores that sentinel up front (the field is BSS 0), and the
     * arming path does not replace 0, so 0 is not a recorded warp.
     * A recorded arming stores the virtual-RT clock, which is > 0.
     */
    return warp_start > 0 ? C7_WARP : C7_GAP;
}

static void c7_gap_report(const int64_t *ns, uint64_t n_not_idle,
                          uint64_t n_no_deadline, uint64_t n_sleep_off)
{
    int64_t wall = ns[C7_EXEC] + ns[C7_WARP] + ns[C7_GAP] + ns[C7_STOPPED];
    int exec_pct = 0;
    int warp_pct = 0;
    int gap_pct = 0;

    if (wall > 0) {
        exec_pct = (int)((ns[C7_EXEC] * 100) / wall);
        warp_pct = (int)((ns[C7_WARP] * 100) / wall);
        gap_pct = (int)((ns[C7_GAP] * 100) / wall);
    }
    /* stderr, not error_report: one greppable line, no monitor prefix. */
    fprintf(stderr,
            "classic7-icount-gap: wall_ns=%" PRId64
            " exec_ns=%" PRId64
            " warp_ns=%" PRId64
            " gap_ns=%" PRId64
            " stopped_ns=%" PRId64
            " exec_pct=%d warp_pct=%d gap_pct=%d"
            " ret_not_idle=%" PRIu64
            " ret_no_deadline=%" PRIu64
            " sleep_off=%" PRIu64
            " shift=%d sleep=%d\n",
            wall,
            ns[C7_EXEC], ns[C7_WARP], ns[C7_GAP], ns[C7_STOPPED],
            exec_pct, warp_pct, gap_pct,
            n_not_idle, n_no_deadline, n_sleep_off,
            (int)qatomic_read(&timers_state.icount_time_shift),
            icount_sleep ? 1 : 0);
    fflush(stderr);
}

/* Charge elapsed host time to the previously latched bucket, then latch. */
static void c7_gap_sample(int event)
{
    int64_t now;
    int64_t delta;
    int bucket;
    int64_t report_ns[C7_NBUCKET];
    uint64_t n_not_idle = 0;
    uint64_t n_no_deadline = 0;
    uint64_t n_sleep_off = 0;
    bool do_report = false;
    int i;

    if (!c7_gap_enabled()) {
        return;
    }

    bucket = c7_gap_classify();
    now = get_clock();

    qemu_spin_lock(&c7_gap_lock);
    /*
     * c7_have_sample, not a zero timestamp: get_clock() can be 0 and
     * must still arm the 5s window.
     */
    if (c7_have_sample) {
        delta = now - c7_last_ns;
        if (delta > 0 && c7_latched >= 0 && c7_latched < C7_NBUCKET) {
            c7_ns[c7_latched] += delta;
        }
    } else {
        c7_report_ns = now;
        c7_have_sample = 1;
    }
    c7_last_ns = now;
    c7_latched = bucket;
    if (event == C7_EV_NOT_IDLE) {
        c7_ret_not_idle++;
    } else if (event == C7_EV_NO_DEADLINE) {
        c7_ret_no_deadline++;
    } else if (event == C7_EV_SLEEP_OFF) {
        c7_sleep_off++;
    }
    if (c7_have_sample && now - c7_report_ns >= C7_GAP_REPORT_NS) {
        for (i = 0; i < C7_NBUCKET; i++) {
            report_ns[i] = c7_ns[i];
            c7_ns[i] = 0;
        }
        n_not_idle = c7_ret_not_idle;
        n_no_deadline = c7_ret_no_deadline;
        n_sleep_off = c7_sleep_off;
        c7_ret_not_idle = 0;
        c7_ret_no_deadline = 0;
        c7_sleep_off = 0;
        c7_report_ns = now;
        do_report = true;
    }
    qemu_spin_unlock(&c7_gap_lock);

    if (do_report) {
        c7_gap_report(report_ns, n_not_idle, n_no_deadline, n_sleep_off);
    }
}

void icount_classic7_gap_idle_wait(void)
{
    c7_gap_sample(C7_EV_NONE);
}

/*
 * Classic7 warp-efficiency diagnostic for H-R124-WARP-UNDERADVANCE.
 *
 * Opt-in: CLASSIC7_ICOUNT_WARP_EFF=1. Unset or "0" returns immediately.
 * Does not change shift, sleep, warp_start, or bias. K1's
 * CLASSIC7_ICOUNT_GAP sampler is untouched.
 *
 * Each sleep=on warp that records a start timestamp is paired with the
 * later icount_warp_rt credit:
 *   deadline_ns     - virtual deadline used when that warp was opened
 *   slept_wall_ns   - host monotonic time from that open until credit
 *   bias_advance_ns - amount actually added to qemu_icount_bias
 *   rt_elapsed_ns   - VIRTUAL_RT advance over the same host window
 * Positive short_sleep (slept_wall - bias) is under-advance versus the
 * host. bias_per_rt_x1000 near 1000 with bias_per_sleep_x1000 below that
 * means VIRTUAL_RT itself lagged the host clock.
 */
#define C7_WEFF_REPORT_NS (5 * NANOSECONDS_PER_SECOND)
#define C7_WEFF_CAP 256

enum {
    C7W_EARLY_STOPPED = 0,
    C7W_EARLY_NOT_IDLE,
    C7W_EARLY_QTEST,
    C7W_EARLY_REPLAY,
    C7W_EARLY_NO_DEADLINE,
    C7W_N_EARLY
};

typedef struct C7WeffSnap {
    uint64_t done;
    int64_t deadline_ns;
    int64_t slept_wall_ns;
    int64_t bias_advance_ns;
    int64_t rt_elapsed_ns;
    uint64_t n_deadline0;
    uint64_t n_sleep_off;
    int64_t sleep_off_bias_ns;
    uint64_t n_arm;
    uint64_t n_arm_set;
    uint64_t n_arm_kept;
    uint64_t n_arm_lost;
    uint64_t n_early[C7W_N_EARLY];
    uint64_t n_account_unpaired;
    int64_t bias_unpaired_ns;
    uint64_t n_bias_from_zero;
    int64_t bias_from_zero_ns;
    uint64_t n_neg_bias;
    uint64_t n_runstate_skip;
    uint64_t n_account_replay_skip;
    uint64_t n_account_stopped;
    uint64_t n_rt_inactive;
    uint64_t n_arm_orphaned;
    int have_short;
    int short_n;
    int64_t dl_min, dl_max, sl_min, sl_max;
    int64_t dl_samples[C7_WEFF_CAP];
    int64_t sl_samples[C7_WEFF_CAP];
} C7WeffSnap;

typedef struct C7Weff {
    QemuSpin lock;
    int on;
    int have_sample;
    int open;
    int have_short;
    int short_n;
    uint32_t rng;
    int64_t report_ns;
    int64_t host0;
    int64_t arm_rt;
    int64_t deadline_pending;
    int64_t deadline_ns;
    int64_t slept_wall_ns;
    int64_t bias_advance_ns;
    int64_t rt_elapsed_ns;
    int64_t sleep_off_bias_ns;
    int64_t bias_unpaired_ns;
    int64_t bias_from_zero_ns;
    int64_t dl_min, dl_max, sl_min, sl_max;
    uint64_t done;
    uint64_t short_seen;
    uint64_t n_deadline0;
    uint64_t n_sleep_off;
    uint64_t n_arm;
    uint64_t n_arm_set;
    uint64_t n_arm_kept;
    uint64_t n_arm_lost;
    uint64_t n_early[C7W_N_EARLY];
    uint64_t n_account_unpaired;
    uint64_t n_bias_from_zero;
    uint64_t n_neg_bias;
    uint64_t n_runstate_skip;
    uint64_t n_account_replay_skip;
    uint64_t n_account_stopped;
    uint64_t n_rt_inactive;
    uint64_t n_arm_orphaned;
    int64_t dl_samples[C7_WEFF_CAP];
    int64_t sl_samples[C7_WEFF_CAP];
} C7Weff;

/* Spin value 0 is unlocked. .on == -1 means the env var is not cached. */
static C7Weff c7_weff = {
    .on = -1,
    .rng = 1,
};

static bool c7_weff_enabled(void)
{
    int v = qatomic_read(&c7_weff.on);

    if (unlikely(v < 0)) {
        const char *e = getenv("CLASSIC7_ICOUNT_WARP_EFF");

        v = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
        qatomic_set(&c7_weff.on, v);
    }
    return v == 1;
}

static int64_t c7_weff_x1000(int64_t num, int64_t den)
{
    if (den <= 0) {
        return -1;
    }
    if (num > 0 && num > INT64_MAX / 1000) {
        return INT64_MAX;
    }
    if (num < 0 && num < INT64_MIN / 1000) {
        return INT64_MIN;
    }
    return (num * 1000 + (num >= 0 ? den / 2 : -den / 2)) / den;
}

static int c7_weff_cmp(const void *a, const void *b)
{
    int64_t da = *(const int64_t *)a;
    int64_t db = *(const int64_t *)b;

    if (da < db) {
        return -1;
    }
    if (da > db) {
        return 1;
    }
    return 0;
}

static int64_t c7_weff_p50(int64_t *v, int n)
{
    if (n <= 0) {
        return 0;
    }
    qsort(v, n, sizeof(int64_t), c7_weff_cmp);
    return v[n / 2];
}

static uint32_t c7_weff_rand(void)
{
    c7_weff.rng = c7_weff.rng * 1103515245u + 12345u;
    return c7_weff.rng >> 1;
}

/* Min/max are exact. p50 is exact up to C7_WEFF_CAP, then a reservoir. */
static void c7_weff_note_short(int64_t short_deadline, int64_t short_sleep)
{
    uint64_t seen;

    if (!c7_weff.have_short) {
        c7_weff.dl_min = c7_weff.dl_max = short_deadline;
        c7_weff.sl_min = c7_weff.sl_max = short_sleep;
        c7_weff.have_short = 1;
    } else {
        if (short_deadline < c7_weff.dl_min) {
            c7_weff.dl_min = short_deadline;
        }
        if (short_deadline > c7_weff.dl_max) {
            c7_weff.dl_max = short_deadline;
        }
        if (short_sleep < c7_weff.sl_min) {
            c7_weff.sl_min = short_sleep;
        }
        if (short_sleep > c7_weff.sl_max) {
            c7_weff.sl_max = short_sleep;
        }
    }
    c7_weff.short_seen++;
    seen = c7_weff.short_seen;
    if (c7_weff.short_n < C7_WEFF_CAP) {
        c7_weff.dl_samples[c7_weff.short_n] = short_deadline;
        c7_weff.sl_samples[c7_weff.short_n] = short_sleep;
        c7_weff.short_n++;
        return;
    }
    if ((c7_weff_rand() % seen) < C7_WEFF_CAP) {
        int idx = (int)(c7_weff_rand() % C7_WEFF_CAP);

        c7_weff.dl_samples[idx] = short_deadline;
        c7_weff.sl_samples[idx] = short_sleep;
    }
}

static bool c7_weff_take_report(int64_t now, C7WeffSnap *snap)
{
    if (!c7_weff.have_sample) {
        c7_weff.have_sample = 1;
        c7_weff.report_ns = now;
        return false;
    }
    if (now - c7_weff.report_ns < C7_WEFF_REPORT_NS) {
        return false;
    }

    snap->done = c7_weff.done;
    snap->deadline_ns = c7_weff.deadline_ns;
    snap->slept_wall_ns = c7_weff.slept_wall_ns;
    snap->bias_advance_ns = c7_weff.bias_advance_ns;
    snap->rt_elapsed_ns = c7_weff.rt_elapsed_ns;
    snap->n_deadline0 = c7_weff.n_deadline0;
    snap->n_sleep_off = c7_weff.n_sleep_off;
    snap->sleep_off_bias_ns = c7_weff.sleep_off_bias_ns;
    snap->n_arm = c7_weff.n_arm;
    snap->n_arm_set = c7_weff.n_arm_set;
    snap->n_arm_kept = c7_weff.n_arm_kept;
    snap->n_arm_lost = c7_weff.n_arm_lost;
    memcpy(snap->n_early, c7_weff.n_early, sizeof(snap->n_early));
    snap->n_account_unpaired = c7_weff.n_account_unpaired;
    snap->bias_unpaired_ns = c7_weff.bias_unpaired_ns;
    snap->n_bias_from_zero = c7_weff.n_bias_from_zero;
    snap->bias_from_zero_ns = c7_weff.bias_from_zero_ns;
    snap->n_neg_bias = c7_weff.n_neg_bias;
    snap->n_runstate_skip = c7_weff.n_runstate_skip;
    snap->n_account_replay_skip = c7_weff.n_account_replay_skip;
    snap->n_account_stopped = c7_weff.n_account_stopped;
    snap->n_rt_inactive = c7_weff.n_rt_inactive;
    snap->n_arm_orphaned = c7_weff.n_arm_orphaned;
    snap->have_short = c7_weff.have_short;
    snap->short_n = c7_weff.short_n;
    snap->dl_min = c7_weff.dl_min;
    snap->dl_max = c7_weff.dl_max;
    snap->sl_min = c7_weff.sl_min;
    snap->sl_max = c7_weff.sl_max;
    if (c7_weff.short_n > 0) {
        memcpy(snap->dl_samples, c7_weff.dl_samples,
               c7_weff.short_n * sizeof(int64_t));
        memcpy(snap->sl_samples, c7_weff.sl_samples,
               c7_weff.short_n * sizeof(int64_t));
    }

    c7_weff.done = 0;
    c7_weff.deadline_ns = 0;
    c7_weff.slept_wall_ns = 0;
    c7_weff.bias_advance_ns = 0;
    c7_weff.rt_elapsed_ns = 0;
    c7_weff.n_deadline0 = 0;
    c7_weff.n_sleep_off = 0;
    c7_weff.sleep_off_bias_ns = 0;
    c7_weff.n_arm = 0;
    c7_weff.n_arm_set = 0;
    c7_weff.n_arm_kept = 0;
    c7_weff.n_arm_lost = 0;
    memset(c7_weff.n_early, 0, sizeof(c7_weff.n_early));
    c7_weff.n_account_unpaired = 0;
    c7_weff.bias_unpaired_ns = 0;
    c7_weff.n_bias_from_zero = 0;
    c7_weff.bias_from_zero_ns = 0;
    c7_weff.n_neg_bias = 0;
    c7_weff.n_runstate_skip = 0;
    c7_weff.n_account_replay_skip = 0;
    c7_weff.n_account_stopped = 0;
    c7_weff.n_rt_inactive = 0;
    c7_weff.n_arm_orphaned = 0;
    c7_weff.have_short = 0;
    c7_weff.short_n = 0;
    c7_weff.short_seen = 0;
    c7_weff.report_ns = now;
    return true;
}

static void c7_weff_report(C7WeffSnap *snap)
{
    int64_t dl_p50 = 0;
    int64_t sl_p50 = 0;

    if (snap->have_short && snap->short_n > 0) {
        dl_p50 = c7_weff_p50(snap->dl_samples, snap->short_n);
        sl_p50 = c7_weff_p50(snap->sl_samples, snap->short_n);
    } else {
        snap->dl_min = snap->dl_max = 0;
        snap->sl_min = snap->sl_max = 0;
    }

    fprintf(stderr,
            "classic7-icount-warp-eff: done=%" PRIu64
            " deadline_ns=%" PRId64
            " slept_wall_ns=%" PRId64
            " bias_advance_ns=%" PRId64
            " rt_elapsed_ns=%" PRId64
            " bias_per_sleep_x1000=%" PRId64
            " bias_per_deadline_x1000=%" PRId64
            " sleep_per_deadline_x1000=%" PRId64
            " bias_per_rt_x1000=%" PRId64
            " n_deadline0=%" PRIu64
            " n_sleep_off=%" PRIu64
            " sleep_off_bias_ns=%" PRId64
            " n_arm=%" PRIu64
            " n_arm_set=%" PRIu64
            " n_arm_kept=%" PRIu64
            " n_arm_lost=%" PRIu64
            " n_early_stopped=%" PRIu64
            " n_early_not_idle=%" PRIu64
            " n_early_qtest=%" PRIu64
            " n_early_replay=%" PRIu64
            " n_early_no_deadline=%" PRIu64
            " n_account_unpaired=%" PRIu64
            " bias_unpaired_ns=%" PRId64
            " n_bias_from_zero=%" PRIu64
            " bias_from_zero_ns=%" PRId64
            " n_neg_bias=%" PRIu64
            " n_runstate_skip=%" PRIu64
            " n_account_replay_skip=%" PRIu64
            " n_account_stopped=%" PRIu64
            " n_rt_inactive=%" PRIu64
            " n_arm_orphaned=%" PRIu64
            " short_deadline_min=%" PRId64
            " short_deadline_p50=%" PRId64
            " short_deadline_max=%" PRId64
            " short_sleep_min=%" PRId64
            " short_sleep_p50=%" PRId64
            " short_sleep_max=%" PRId64
            " p50_n=%d"
            " shift=%d sleep=%d\n",
            snap->done,
            snap->deadline_ns,
            snap->slept_wall_ns,
            snap->bias_advance_ns,
            snap->rt_elapsed_ns,
            c7_weff_x1000(snap->bias_advance_ns, snap->slept_wall_ns),
            c7_weff_x1000(snap->bias_advance_ns, snap->deadline_ns),
            c7_weff_x1000(snap->slept_wall_ns, snap->deadline_ns),
            c7_weff_x1000(snap->bias_advance_ns, snap->rt_elapsed_ns),
            snap->n_deadline0,
            snap->n_sleep_off,
            snap->sleep_off_bias_ns,
            snap->n_arm,
            snap->n_arm_set,
            snap->n_arm_kept,
            snap->n_arm_lost,
            snap->n_early[C7W_EARLY_STOPPED],
            snap->n_early[C7W_EARLY_NOT_IDLE],
            snap->n_early[C7W_EARLY_QTEST],
            snap->n_early[C7W_EARLY_REPLAY],
            snap->n_early[C7W_EARLY_NO_DEADLINE],
            snap->n_account_unpaired,
            snap->bias_unpaired_ns,
            snap->n_bias_from_zero,
            snap->bias_from_zero_ns,
            snap->n_neg_bias,
            snap->n_runstate_skip,
            snap->n_account_replay_skip,
            snap->n_account_stopped,
            snap->n_rt_inactive,
            snap->n_arm_orphaned,
            snap->dl_min,
            dl_p50,
            snap->dl_max,
            snap->sl_min,
            sl_p50,
            snap->sl_max,
            snap->short_n,
            (int)qatomic_read(&timers_state.icount_time_shift),
            icount_sleep ? 1 : 0);
    fflush(stderr);
}

/* Caller holds c7_weff.lock. May release it to print. */
static void c7_weff_maybe_report(int64_t now)
{
    C7WeffSnap snap;
    bool do_report;

    do_report = c7_weff_take_report(now, &snap);
    qemu_spin_unlock(&c7_weff.lock);
    if (do_report) {
        c7_weff_report(&snap);
    }
}

static void c7_weff_event(int which)
{
    int64_t now;

    if (!c7_weff_enabled()) {
        return;
    }
    now = get_clock();
    qemu_spin_lock(&c7_weff.lock);
    if (which >= 0 && which < C7W_N_EARLY) {
        c7_weff.n_early[which]++;
    }
    c7_weff_maybe_report(now);
}

static void c7_weff_on_deadline0(void)
{
    int64_t now;

    if (!c7_weff_enabled()) {
        return;
    }
    now = get_clock();
    qemu_spin_lock(&c7_weff.lock);
    c7_weff.n_deadline0++;
    c7_weff_maybe_report(now);
}

static void c7_weff_on_sleep_off(int64_t deadline)
{
    int64_t now;

    if (!c7_weff_enabled()) {
        return;
    }
    now = get_clock();
    qemu_spin_lock(&c7_weff.lock);
    c7_weff.n_sleep_off++;
    c7_weff.sleep_off_bias_ns += deadline;
    c7_weff_maybe_report(now);
}

static void c7_weff_on_arm(int64_t rt_clock, int64_t deadline, bool refreshed)
{
    int64_t now;

    if (!c7_weff_enabled()) {
        return;
    }
    now = get_clock();
    qemu_spin_lock(&c7_weff.lock);
    c7_weff.n_arm++;
    if (!c7_weff.open || refreshed) {
        if (c7_weff.open && refreshed) {
            /* warp_start was replaced without an account. */
            c7_weff.n_arm_lost++;
        }
        if (refreshed) {
            c7_weff.n_arm_set++;
        } else {
            c7_weff.n_arm_kept++;
        }
        c7_weff.open = 1;
        c7_weff.host0 = now;
        c7_weff.arm_rt = rt_clock;
        c7_weff.deadline_pending = deadline;
    } else {
        c7_weff.n_arm_kept++;
    }
    c7_weff_maybe_report(now);
}

static void c7_weff_on_account(int64_t rt_now, int64_t warp_start_used,
                               int64_t bias_applied, bool applied)
{
    int64_t now;
    int64_t slept;
    int64_t rt_elapsed;

    if (!c7_weff_enabled()) {
        return;
    }
    now = get_clock();
    qemu_spin_lock(&c7_weff.lock);

    /*
     * Fixed shift leaves vm_clock_warp_start at 0 until the first
     * account. That credit is clock-0, not a paired sleep.
     */
    if (warp_start_used == 0) {
        c7_weff.n_bias_from_zero++;
        c7_weff.bias_from_zero_ns += bias_applied;
        c7_weff.open = 0;
    } else if (!c7_weff.open) {
        c7_weff.n_account_unpaired++;
        c7_weff.bias_unpaired_ns += bias_applied;
    } else {
        slept = now - c7_weff.host0;
        if (slept < 0) {
            slept = 0;
        }
        rt_elapsed = 0;
        if (applied) {
            rt_elapsed = rt_now - c7_weff.arm_rt;
        }
        c7_weff.done++;
        c7_weff.deadline_ns += c7_weff.deadline_pending;
        c7_weff.slept_wall_ns += slept;
        c7_weff.bias_advance_ns += bias_applied;
        c7_weff.rt_elapsed_ns += rt_elapsed;
        if (!applied) {
            c7_weff.n_runstate_skip++;
        }
        if (bias_applied < 0) {
            c7_weff.n_neg_bias++;
        }
        c7_weff_note_short(c7_weff.deadline_pending - bias_applied,
                           slept - bias_applied);
        c7_weff.open = 0;
    }
    c7_weff_maybe_report(now);
}

static void c7_weff_on_rt_inactive(void)
{
    int64_t now;

    if (!c7_weff_enabled()) {
        return;
    }
    now = get_clock();
    qemu_spin_lock(&c7_weff.lock);
    c7_weff.n_rt_inactive++;
    if (c7_weff.open) {
        c7_weff.n_arm_orphaned++;
        c7_weff.open = 0;
    }
    c7_weff_maybe_report(now);
}

static void c7_weff_on_account_stopped(void)
{
    int64_t now;

    if (!c7_weff_enabled()) {
        return;
    }
    now = get_clock();
    qemu_spin_lock(&c7_weff.lock);
    c7_weff.n_account_stopped++;
    c7_weff_maybe_report(now);
}

static void c7_weff_on_account_replay_skip(void)
{
    int64_t now;

    if (!c7_weff_enabled()) {
        return;
    }
    now = get_clock();
    qemu_spin_lock(&c7_weff.lock);
    c7_weff.n_account_replay_skip++;
    c7_weff_maybe_report(now);
}
