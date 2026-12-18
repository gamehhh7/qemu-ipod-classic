/* Diagnostic observers only. The mailbox and completion logic are shared
 * with the offline harness in test_sm1.c. */
static int sm1trace = -1;

static bool sm1_trace_on(void)
{
    if (sm1trace < 0) {
        const char *e = getenv("SM1TRACE");
        sm1trace = (e && *e && *e != '0') ? 1 : 0;
    }
    return sm1trace == 1;
}

static int sm1hi = -1;

static bool sm1_hi_on(void)
{
    if (sm1hi < 0) {
        const char *e = getenv("SM1HI");
        sm1hi = (e && *e && *e != '0') ? 1 : 0;
    }
    return sm1hi == 1;
}

static uint32_t sm1_trace_pc(void)
{
    CPUState *cs = current_cpu;
    return cs ? (uint32_t)CPU_GET_CLASS(cs)->get_pc(cs) : 0;
}

/* Read-only bounded register observer for the current payload. */
static void sm1_count_hit(hwaddr offset, bool write, uint32_t value)
{
    static int enabled = -1;
    static int flow_enabled = -1;
    static uint64_t rd[1029], wr[1029];
    unsigned slot = offset < S5L8702_SM1_REG_BYTES ? offset / 4
                    : offset < S5L8702_SM1_REG_BYTES + 16
                        ? 1024 + (offset - S5L8702_SM1_REG_BYTES) / 4
                        : 1028;
    uint64_t n;

    if (enabled < 0) {
        const char *e = getenv("SM1COUNT");
        enabled = e && *e && *e != '0';
    }
    if (flow_enabled < 0) {
        const char *e = getenv("SM1FLOWTRACE");
        flow_enabled = e && *e && *e != '0';
    }
    if (!enabled && !flow_enabled) {
        return;
    }
    n = ++(write ? wr : rd)[slot];
    if (flow_enabled && n <= 256 &&
        (offset == 0x100 || offset == 0x110 || offset == 0x114 || offset == 0xa90 ||
         offset == 0xa98 || offset == 0xc48 || offset == 0x400 || offset == 0x1008 ||
         offset == 0x100c)) {
        /* RAM-only observer: do not read MMIO and accidentally acknowledge it.
         * This payload's output ring and task state are already independently
         * located. Retain every initial access, not just power-of-two counts. */
        uint8_t idx[4], desc[2], ready0[2], ready1[2], task[4];
        cpu_physical_memory_read(0x08a0ec70ull, idx, sizeof(idx));
        cpu_physical_memory_read(0x2203ff2aull, desc, sizeof(desc));
        cpu_physical_memory_read(0x2203800aull, ready0, sizeof(ready0));
        cpu_physical_memory_read(0x2203800eull, ready1, sizeof(ready1));
        cpu_physical_memory_read(0x22010728ull, task, sizeof(task));
        fprintf(stderr,
                "SM1FLOW %s +0x%03" HWADDR_PRIx " n=%" PRIu64 " value=0x%08x vns=%" PRId64
                " pc=0x%08x idx=%u desc=%u ready=%u,%u task=%u\n",
                write ? "wr" : "rd", offset, n, value, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                sm1_trace_pc(), ldl_le_p(idx), lduw_le_p(desc), lduw_le_p(ready0),
                lduw_le_p(ready1), ldl_le_p(task));
    }
    if (enabled && ((n & (n - 1)) == 0 || n % 1000000 == 0)) {
        fprintf(stderr,
                "SM1COUNT %s +0x%03" HWADDR_PRIx " n=%" PRIu64 " value=0x%08x vns=%" PRId64
                " pc=0x%08x\n",
                write ? "wr" : "rd", offset, n, value, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                sm1_trace_pc());
    }
}

#define SM1_EXEC_G 0x22020c00ull /* bank q at G + q*0x4000 (T38) */
#define SM1_EXEC_DATA(w) (0x22030c00ull + 4ull * (w))
#define SM1_EXEC_BANK_WORDS 1514
#define SM1_EXEC_MAX_RECS 16

static bool sm1_exec_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SM1EXECTRACE");
        on = (e && *e && *e != '0') ? 1 : 0;
        if (on) {
            fprintf(stderr, "SM1EXEC: executor milestone-1 kick trace armed "
                            "(kick +0x100, records, input copy, bank reference trace)\n");
        }
    }
    return on == 1;
}

static void sm1_exec_kick(IPodClassicSM1State *s, uint32_t value)
{
    static unsigned kicks;
    unsigned k = ++kicks;
    uint64_t head = value & ~1ull;

    fprintf(stderr,
            "SM1EXEC === kick #%u value=0x%08x head=0x%08llx "
            "vns=%lld pc=0x%08x ===\n",
            k, value, (unsigned long long)head, (long long)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
            sm1_trace_pc());

    /* 1+2. the record chain, exactly as the firmware linked it. */
    for (uint64_t rec = head; rec && rec >> 32 == 0;) {
        static unsigned recs;
        if (++recs > SM1_EXEC_MAX_RECS) {
            fprintf(stderr, "SM1EXEC rec walk cap hit\n");
            break;
        }
        uint32_t w0 = sm1_exec_ld(rec);
        uint32_t w1 = sm1_exec_ld(rec + 4);
        uint32_t w2 = sm1_exec_ld(rec + 8);
        uint32_t nbytes = w1 >> 16;
        uint32_t ring_off = w1 & 0xffff;
        uint64_t data = w2 & 0x7fffffffull;
        fprintf(stderr,
                "SM1EXEC rec @0x%08llx {next=0x%08x w1=0x%08x "
                "nbytes=%u ring_off=%u ptr=0x%08llx}\n",
                (unsigned long long)rec, w0, w1, nbytes, ring_off, (unsigned long long)data);
        if (nbytes && nbytes <= 4096 && data) {
            static uint8_t buf[4096];
            cpu_physical_memory_read(data, buf, nbytes);
            uint64_t dst = SM1_EXEC_DATA(ring_off);
            cpu_physical_memory_write(dst, buf, nbytes);
            unsigned nz = 0;
            for (uint32_t i = 0; i < nbytes; i++) {
                nz += buf[i] != 0;
            }
            fprintf(stderr,
                    "SM1EXEC input copy %u B 0x%08llx -> 0x%08llx "
                    "fnv=%08x nonzero=%u first=%02x %02x %02x %02x\n",
                    nbytes, (unsigned long long)data, (unsigned long long)dst,
                    sm1_exec_fnv1a(data, nbytes), nz, buf[0], buf[1], buf[2], buf[3]);
            /* read back the first ring words through the guest bus */
            fprintf(stderr, "SM1EXEC ring readback:");
            for (unsigned i = 0; i < 4; i++) {
                fprintf(stderr, " %08x", sm1_exec_ld(dst + 4 * i));
            }
            fprintf(stderr, "\n");
        }
        if (!(w0 & ~1ull)) {
            break;
        }
        rec = w0 & ~1ull;
    }

    /* 3. the configuration rows the guest packed into +0x938..+0x97c. */
    fprintf(stderr, "SM1EXEC cfg +0x938..0x97c:");
    for (unsigned off = 0x938; off <= 0x97c; off += 4) {
        fprintf(stderr, " %08x", s->reg[off / 4]);
    }
    fprintf(stderr, "\n");

    /* 4. the bank program reference trace (ISA-RE-BATCH-11 grammar). */
    for (unsigned q = 0; q < 4; q++) {
        uint64_t base = SM1_EXEC_G + q * 0x4000ull;
        uint32_t first = sm1_exec_ld(base);
        if (!first) {
            fprintf(stderr, "SM1EXEC b%u @0x%08llx NOT LOADED (first word 0)\n", q,
                    (unsigned long long)base);
            continue;
        }
        fprintf(stderr, "SM1EXEC b%u @0x%08llx first=%08x fnv=%08x\n", q, (unsigned long long)base,
                first, sm1_exec_fnv1a(base, SM1_EXEC_BANK_WORDS * 4));
        for (unsigned i = 0; i < SM1_EXEC_BANK_WORDS / 2; i++) {
            uint32_t we = sm1_exec_ld(base + 8ull * i);
            uint32_t wo = sm1_exec_ld(base + 8ull * i + 4);
            uint16_t a = we >> 16, sb = we & 0xffff;
            uint16_t c = wo >> 16, d = wo & 0xffff;
            unsigned tw_s = ((sb >> 13) << 9) | ((sb >> 4) & 0x1ff);
            unsigned tw_d = ((d >> 13) << 9) | ((d >> 4) & 0x1ff);
            uint32_t v_s = tw_s < 4608 ? sm1_exec_ld(SM1_EXEC_DATA(tw_s)) : 0;
            uint32_t v_d = tw_d < 4608 ? sm1_exec_ld(SM1_EXEC_DATA(tw_d)) : 0;
            fprintf(stderr,
                    "SM1EXEC b%u w%04u A=%04x(P%u.w%u.s%u) "
                    "S=%04x(w%u.s%u,v=%08x) C=%04x(P%u.w%u.s%u) "
                    "D=%04x(w%u.s%u,v=%08x)\n",
                    q, 2 * i, a, a >> 13, (a >> 4) & 0x1ff, a & 0xf, sb, tw_s, sb & 0xf, v_s, c,
                    c >> 13, (c >> 4) & 0x1ff, c & 0xf, d, tw_d, d & 0xf, v_d);
        }
    }
}

static bool sm1_engine_verbose_frame(uint64_t frame)
{
    static int full = -1;
    if (full < 0) {
        const char *flow = getenv("SM1FLOWTRACE");
        const char *play = getenv("IPOD_PLAYTRACE");
        full = (flow && *flow && *flow != '0') || (play && *play && *play != '0');
    }
    return full || (frame && (frame <= 4 || frame % 500 == 0));
}

static void sm1_engine_observe(void)
{
    static unsigned ticks;
    static uint32_t last[23];
    static bool have_last;
    uint32_t k[23];
    bool changed;
    uint32_t rp;
    int i;

    /* This RAM walk is diagnostic only; keep it out of ordinary playback. */
    if (!sm1_engine_verbose_frame(0)) {
        return;
    }
    rp = sm1_exec_ld(0x08a09d28);

    k[0] = rp;
    k[1] = k[2] = k[3] = k[4] = k[5] = 0;
    if (rp >= 0x08000000u && rp < 0x09000000u) {
        k[1] = sm1_exec_ld(rp + 0x1c0);
        k[2] = sm1_exec_ld(rp + 0x1c4);
        k[3] = sm1_exec_ld(rp + 0x1c8);
        k[4] = sm1_exec_ld(rp + 0x1bc);
        k[5] = sm1_exec_ld(rp + 0x1d0);
    }
    for (i = 0; i < 5; i++) {
        k[6 + i] = sm1_exec_ld(0x08a09d2c + i * 4);
    }
    /* batch-16 wake chain: sink state obj 0x22008ca0, kernel events
     * 0x22008cb0/0x22008cb4, DMAC0 per-channel TC handler table 0x2200ae7c
     * (ch0/ch1/ch2; the ISR at 0x220027cc dispatches through it) */
    k[11] = sm1_exec_ld(0x22008ca0);
    k[12] = sm1_exec_ld(0x22008cac);
    k[13] = sm1_exec_ld(0x22008cb0);
    /* the audio task object (runtime-confirmed 0x220106dc): +0x4c = kernel
     * task state, +0x44.. flag bytes */
    k[14] = sm1_exec_ld(0x220106dc + 0x4c);
    k[15] = sm1_exec_ld(0x220106dc + 0x44);
    k[16] = sm1_exec_ld(0x2200ae7c);
    k[17] = sm1_exec_ld(0x2200ae80);
    /* batch-17: the wake event is a SEMAPHORE whose live count sits INSIDE
     * the inner object ([0x22008cb0]) -- deref it, this is the measurement
     * batches 15/16 missed */
    k[18] = k[19] = k[20] = 0;
    if (k[13] >= 0x08000000u && k[13] < 0x10000000u) {
        k[18] = sm1_exec_ld(k[13]);
        k[19] = sm1_exec_ld(k[13] + 4);
        k[20] = sm1_exec_ld(k[13] + 8);
    }
    /* batch-18: the pump's completion event 0x22008ce8 -- same treatment.
     * Its inner count tells whether the completion handler's signal lands
     * while the pump is blocked (0x804b8f8 is the V/signal op: the handler
     * 0x0802eb20 signals it via 0x080bba50 when the object flags bit2 is
     * set; 0x804baa4 is the blocking P, NOT the signal). */
    k[21] = k[22] = 0;
    uint32_t ev = sm1_exec_ld(0x22008ce8);
    if (ev >= 0x08000000u && ev < 0x10000000u) {
        k[21] = sm1_exec_ld(ev);
        k[22] = sm1_exec_ld(ev + 4);
    }

    changed = !have_last;
    for (i = 0; i < 23; i++) {
        changed = changed || (k[i] != last[i]);
    }
    ticks++;
    if (!changed && (ticks % 400) != 0) {
        return;
    }
    memcpy(last, k, sizeof(last));
    have_last = true;
    fprintf(stderr,
            "SM1OBS t=%u reader=0x%08x pos1c0=0x%08x pos1c4=0x%08x "
            "gates1c8=0x%08x flg1bc=0x%08x flg1d0=0x%08x "
            "msgq=%08x %08x %08x %08x %08x "
            "sink=%08x/%08x task=%08x/%08x sem=%08x,%08x,%08x "
            "pev=%08x,%08x tcH=%08x,%08x\n",
            ticks, k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8], k[9], k[10], k[11], k[12],
            k[14], k[15], k[18], k[19], k[20], k[21], k[22], k[16], k[17]);
}
