/* revB 2.0.4 SM1 mailbox. One kick selects the final input record and
 * publishes at most one complete PCM packet. These routines run under BQL.
 * The offline harness supplies a checked memory bus and decoder stubs. */
#define SM1_ENGINE_DESC 0x2203ff28ull
#define SM1_ENGINE_ARRAY 0x22038000ull
#define SM1_ENGINE_PCM 0x22038100ull
#define SM1_ENGINE_SLOT_SAMPLES                                                                    \
    2304                                                    /* 1152 stereo frames = one MP3        \
                                                             * frame; 2 slots span exactly         \
                                                             * 0x22038100..0x2203a500 */
#define SM1_ENGINE_SLOT_BYTES (SM1_ENGINE_SLOT_SAMPLES * 2) /* 4608 B */
#define SM1_ENGINE_MAX_SLOTS 2
#define SM1_ENGINE_REC_MAX 16
#define SM1_ALAC_SLOT_SAMPLES (C7_ALAC_FRAMES * 2)
_Static_assert(SM1_ENGINE_PCM + SM1_ALAC_SLOT_SAMPLES * 2 <= 0x2203c100ull,
               "ALAC mailbox exceeds program workspace");

static void sm1_engine_w16(uint64_t addr, uint16_t v)
{
    uint16_t le = cpu_to_le16(v);
    cpu_physical_memory_write(addr, &le, 2);
}

static uint16_t sm1_engine_r16(uint64_t addr)
{
    uint16_t le = 0;
    cpu_physical_memory_read(addr, &le, 2);
    return le16_to_cpu(le);
}

/* One SM1 on this board. The device and its callbacks run under BQL.
 * An upload, including an upload of the same program after a seek, starts
 * a separate stream. Keep the old clock through the last DMA burst. */
typedef enum Sm1Program {
    SM1_PROGRAM_NONE,
    SM1_PROGRAM_MP3,
    SM1_PROGRAM_AAC,
    SM1_PROGRAM_ALAC
} Sm1Program;

static Sm1Program sm1_current_program;

static Sm1Program sm1_loaded_program(void)
{
    /* The shorter ALAC program leaves old code at +0xc00. Match both
     * banks at the program starts first. Parameter words can also outlive
     * the program, so neither a packet prefix nor the config selects it. */
    if (sm1_exec_fnv1a(0x22020000, 512) == 0x52757316 &&
        sm1_exec_fnv1a(0x22024000, 512) == 0xd13b6f13) {
        return SM1_PROGRAM_ALAC;
    }
    if (sm1_exec_fnv1a(0x22020c00, 64) == 0x9ba04eb8 &&
        sm1_exec_fnv1a(0x22024c00, 64) == 0x02f2bdbd) {
        return SM1_PROGRAM_AAC;
    }
    return SM1_PROGRAM_MP3;
}

static void sm1_stream_reset(void)
{
    c7_aac_reset();
    c7_alac_reset();
    sm1_current_program = SM1_PROGRAM_NONE;
}

/*
 * desc+2 (0x2203ff2a) is the acquire's RETURN CODE (0x080bdd04 tail) and the
 * task needs exactly 2 to keep the submit chain alive, while a 0 lets the
 * acquire check slot readiness and hand the buffer out. So it is a live STATE
 * the engine owns: 0 while the slot the guest's own index points at is still
 * ready for pickup, 2 once it has been consumed. The acquire's control block
 * IS the output object (its literal is 0x08a0ec5c): +0xc = slot array, +0x14 =
 * the guest's ring index -- both readable right out of guest RAM.
 */
static void sm1_engine_desc_update(IPodClassicSM1State *s)
{
    static int last_code = -1;
    static uint64_t desc_changes;
    uint32_t idx = sm1_exec_ld(0x08a0ec5c + 0x14);
    uint32_t array = sm1_exec_ld(0x08a0ec5c + 0xc);
    int code = 2;
    if (array == 0x22038000u && idx < 16u) {
        uint16_t ready = sm1_engine_r16(0x22038000ull + 10 + idx * 4);
        code = (ready == 1) ? 0 : 2;
    }
    if (code != last_code) {
        if (sm1_engine_verbose_frame(++desc_changes)) {
            fprintf(stderr, "SM1ENGINE desc+2 -> %d (idx=%u)\n", code, idx);
        }
        last_code = code;
    }
    sm1_engine_w16(SM1_ENGINE_DESC + 2, (uint16_t)code);
}

/* A compressed frame's playback duration is not its decode latency.
 * Decode is already completed before this report is queued. Keep delivery
 * asynchronous through the existing timer and level/ack path, but do not
 * add a whole playback frame of idle time after every executed command.
 * I2S/DMA remains the sample-clock authority; slots still belong to guest. */
#define SM1_ENGINE_FRAME_NS 0ll
static volatile uint64_t c7_sm1_pcm_bytes;
volatile uint64_t c7_sm1_frames;
static volatile uint64_t c7_sm1_completions;
/* Effective PCM rate for the nominal I2S divider setting. */
uint32_t c7_sm1_clock;
static volatile uint32_t c7_sm1_last_hz;

static QEMUTimer *engine_done_timer;

static void sm1_schedule_completion(void)
{
    if (engine_done_timer) {
        timer_del(engine_done_timer);
        timer_mod(engine_done_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SM1_ENGINE_FRAME_NS);
    }
}

/* A rejected AAC/ALAC packet is still a completed mailbox request.
 * Leave the PCM and its ready flag untouched. */
static void sm1_finish_empty(IPodClassicSM1State *s)
{
    sm1_engine_desc_update(s);
    sm1_schedule_completion();
}

/* Control records can precede the access unit. Copy only the final data
 * record. A bad final length must never fall back to the previous record. */
static uint32_t sm1_read_packet(uint32_t head, uint8_t *out, size_t capacity)
{
    uint64_t address = 0;
    uint32_t length = 0;
    uint64_t rec = head & ~1u;

    for (unsigned i = 0; rec && i < SM1_ENGINE_REC_MAX; i++) {
        uint32_t next = sm1_exec_ld(rec);
        uint32_t size = sm1_exec_ld(rec + 4) >> 16;
        uint32_t data = sm1_exec_ld(rec + 8) & 0x7fffffffu;

        if (size && data) {
            address = data;
            length = size;
        }
        rec = next & ~1u;
    }
    if (rec || !length || length > capacity) {
        return 0;
    }
    cpu_physical_memory_read(address, out, length);
    return length;
}

static void sm1_engine_frame(IPodClassicSM1State *s, uint32_t value)
{
    static mp3dec_t dec;
    static mp3d_sample_t pcm[C7_ALAC_FRAMES * 2];
    static uint8_t framebuf[C7_ALAC_MAX_AU];
    Sm1Program program = sm1_loaded_program();
    bool alac = program == SM1_PROGRAM_ALAC;
    bool aac = program == SM1_PROGRAM_AAC;
    size_t max_input = alac ? sizeof(framebuf) : 4096;
    static unsigned kicks, filled;
    unsigned nslots = SM1_ENGINE_MAX_SLOTS;
    int64_t kick_vns;
    static int playtrace = -1;
    unsigned pcm_nonzero = 0;

    if (playtrace < 0) {
        const char *e = getenv("IPOD_PLAYTRACE");
        playtrace = (e && *e && *e != '0');
    }
    kick_vns = playtrace == 1 ? qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) : 0;

    /* a new kick: the previous frame's bit12 report is consumed */
    s->frame_pending = false;

    if (program != sm1_current_program) {
        if (sm1_current_program != SM1_PROGRAM_NONE) {
            sm1_stream_reset();
        }
        if (program == SM1_PROGRAM_MP3) {
            mp3dec_init(&dec);
        }
        sm1_current_program = program;
    }

    uint32_t nbytes = sm1_read_packet(value, framebuf, max_input);
    if (!nbytes) {
        if (aac || alac) {
            sm1_finish_empty(s);
        }
        if (playtrace == 1) {
            fprintf(stderr, "SM1ENGINE kick #%u: no input record payload vns=%" PRId64 "\n",
                    ++kicks, kick_vns);
        } else {
            fprintf(stderr, "SM1ENGINE kick #%u: no input record payload\n", ++kicks);
        }
        return;
    }

    mp3dec_frame_info_t info = {0};
    sm1_mp3_reservoir_deficit = false;
    sm1_mp3_reservoir_saved = false;
    int nsamples;
    if (alac) {
        /* revB 2.0.4: the audio task at 220106dc holds the active
         * sample rate at +0x50. ALAC packets do not contain the rate.
         * Element 0/1 is a single/pair in this SM1 program. */
        C7AlacConfig cfg = {
            .hz = sm1_exec_ld(0x2201072c),
            .channels = 1 + (framebuf[0] >> 5),
            .bits = sm1_engine_r16(0x2203ff04),
            .multiplier = sm1_engine_r16(0x2203ff06),
            .initial = sm1_engine_r16(0x2203ff0a),
            .limit = sm1_engine_r16(0x2203ff08),
        };
        nsamples = c7_alac_decode(framebuf, nbytes, &cfg, pcm, sizeof(pcm));
        info.hz = cfg.hz;
        info.channels = cfg.channels;
        info.frame_bytes = nbytes;
    } else if (aac) {
        /* AAC-LC rate index programmed at 2203ff06 by 0809b000..0809b0e4. */
        static const int hz[] = {96000, 88200, 64000, 48000, 44100, 32000,
                                 24000, 22050, 16000, 12000, 11025, 8000};
        unsigned idx = sm1_engine_r16(0x2203ff06u);
        int rate = idx < ARRAY_SIZE(hz) ? hz[idx] : 0;
        unsigned div = s->i2s ? s->i2s->clkdiv : 0;
        /* SM1 reports source timing in the AAC configuration. The DAC
         * has its own clock. A slot must hold the entire converted block.
         * Leave the divider, packet sizes and playback cursor intact. */
        int channels = c7_aac_channels(framebuf, nbytes);
        int target = div == 272 && rate > 44100 ? S5L8702_I2S_MCLK_HZ / div : rate;
        int result =
            c7_aac_decode(framebuf, nbytes, rate, target, channels, pcm, SM1_ENGINE_SLOT_BYTES);
        if (result < 0) {
            c7_aac_reset();
        }
        info.channels = channels;
        info.hz = target;
        info.frame_bytes = nbytes;
        nsamples = result > 0 && channels > 0 ? result / (2 * channels) : result;
    } else {
        nsamples = mp3dec_decode_frame(&dec, framebuf, nbytes, pcm, &info);
    }
    ++kicks;
    bool trace = playtrace == 1 || sm1_engine_verbose_frame(kicks);
    uint32_t h = 2166136261u;
    if (trace) {
        for (uint32_t i = 0; i < nbytes; i++) {
            h = (h ^ framebuf[i]) * 16777619u;
        }
    }
    if (playtrace == 1 && nsamples > 0 && info.channels > 0 &&
        nsamples * info.channels <= C7_ALAC_FRAMES * 2) {
        for (int j = 0; j < nsamples * info.channels; j++) {
            pcm_nonzero += pcm[j] != 0;
        }
    }
    if (playtrace == 1) {
        fprintf(stderr,
                "SM1ENGINE kick #%u frame %u B fnv=%08x -> samples=%d "
                "ch=%d frame_bytes=%d vns=%" PRId64 " pcm_nz_trace=%u\n",
                kicks, nbytes, h, nsamples, info.channels, info.frame_bytes, kick_vns, pcm_nonzero);
    } else if (trace) {
        fprintf(stderr,
                "SM1ENGINE kick #%u frame %u B fnv=%08x -> samples=%d "
                "ch=%d frame_bytes=%d\n",
                kicks, nbytes, h, nsamples, info.channels, info.frame_bytes);
    }
    if (nsamples <= 0 || info.channels < 1) {
        if (aac || alac) {
            sm1_finish_empty(s);
            return;
        }
        /* A complete, valid Layer III input was consumed and its reservoir
         * saved. Report this executed operation using the same asynchronous
         * completion as a PCM-producing frame. Publish no PCM slot, ready
         * word or sample length: the guest's existing no-output/state-2 path
         * decides how to continue. Invalid/truncated inputs retain the
         * previous error behavior and do not qualify for this completion. */
        if (nsamples == 0 && sm1_mp3_reservoir_deficit && sm1_mp3_reservoir_saved &&
            info.layer == 3 && info.channels > 0 && info.frame_offset == 0 &&
            info.frame_bytes == (int)nbytes && engine_done_timer) {
            sm1_schedule_completion();
            fprintf(stderr,
                    "SM1ENGINE consumed noPCM frame: bytes=%u need=%d "
                    "reserv_pre=%d reserv_post=%d async_ns=%" PRId64 "\n",
                    nbytes, sm1_mp3_need, sm1_mp3_pre, sm1_mp3_post, (int64_t)SM1_ENGINE_FRAME_NS);
        }
        return;
    }

    /* publish the geometry (idempotent; the firmware reads it back). desc+2
     * is NOT published here: it is a live state (see sm1_engine_desc_update)
     * -- 0 while the guest's next slot is ready for pickup, 2 once consumed,
     * which is what makes the audio task alternate pickup/submit (measured:
     * constant 0 = pickups without submits, constant 2 = submits without
     * pickups, both stall after 2-5 frames). */
    unsigned pitch = alac ? SM1_ALAC_SLOT_SAMPLES : SM1_ENGINE_SLOT_SAMPLES;
    if (alac) {
        /* One kick consumes one packet. Splitting it over multiple
         * kicks would discard the rest of every 4096-frame block. */
        nslots = 1;
    }
    if (info.channels > 2 || (unsigned)nsamples > pitch / info.channels) {
        sm1_finish_empty(s);
        return;
    }
    sm1_engine_w16(SM1_ENGINE_DESC + 0, 0x0003);
    sm1_engine_w16(SM1_ENGINE_DESC + 4, pitch);
    sm1_engine_w16(SM1_ENGINE_ARRAY + 2, nslots);
    /* revB 2.0.4 acquire (080bdd40..080bdd70) reads the stride in
     * 16-bit samples from the array header, not the status descriptor.
     * A zero stride aliases slot 1 to slot 0 even as the ready bits advance.
     * Publish the fixed slot capacity before marking any slot ready. */
    sm1_engine_w16(SM1_ENGINE_ARRAY + 4, pitch);

    /* Publish into the slot currently owned by the guest audio object. */
    size_t out = (size_t)nsamples * info.channels * sizeof(int16_t);
    /* With CLKDIV=272 the firmware uses the same setting for the
     * 44.1 and 48 kHz families. Latch the decoded rate at the handoff
     * to I2S. AAC has already been converted to its target rate. */
    c7_sm1_clock = aac && info.hz >= 44100 ? 0 : info.hz;
    c7_sm1_last_hz = info.hz;
    c7_sm1_pcm_bytes += out;
    c7_sm1_frames++;
    uint32_t want = sm1_exec_ld(0x08a0ec5c + 0x14);
    unsigned i = (want < nslots) ? (unsigned)want : (unsigned)(want % nslots);
    if (want >= nslots) {
        fprintf(stderr, "SM1ENGINE: guest slot index %u >= nslots %u (wrap)\n", want, nslots);
    }
    uint64_t dst = SM1_ENGINE_PCM + (uint64_t)i * pitch * sizeof(*pcm);
    cpu_physical_memory_write(dst, pcm, out);
    sm1_engine_w16(SM1_ENGINE_ARRAY + 12 + i * 4, (uint16_t)(out / 2));
    sm1_engine_w16(SM1_ENGINE_ARRAY + 10 + i * 4, 1);
    if (sm1_engine_verbose_frame(filled + 1)) {
        fprintf(stderr, "SM1ENGINE slot %u (guest idx %u) <- %zu B (%u stereo frames), fill #%u\n",
                i, want, out, (unsigned)(out / 4), filled + 1);
    }
    filled++;
    sm1_engine_desc_update(s);

    /* Report the completed command on the next timer dispatch, never inline
     * in the MMIO write. The existing level IRQ stays asserted until the
     * guest's real callback acknowledges it. */
    sm1_schedule_completion();
}
