/* audio_out.inc.c — SceAudio: ports, volume, blocking output, software mixer -> one 48 kHz stereo platform stream.
 *
 * Each port queues whole grains (len frames). Audio output is paced by the device, with enough queued PCM
 * to cover its callback even when it requests more frames than a guest grain.
 * Ports with freq != 48000 are linearly resampled in the mixer. If the platform has no audio device a timer thread
 * drains the ports in real time so the game never stalls.
 */
#define AO_MAX_PORTS 8
#define AO_RATE 48000
/* Grains the guest keeps queued ahead of the device (each 256 frames, ~5.3 ms). Two or three left the
 * device's uneven callbacks no slack and clicked; four covers them, at about 10 ms of extra latency. */
#define AO_QUEUE_GRAINS 4

typedef struct {
    int used, type, len, freq, mode;
    int16_t *ring; int cap;          /* ring of stereo frames (L,R interleaved) */
    int r, count;                    /* read index, frames queued */
    double frac;                     /* resampler phase 0..1 between ring[r] and ring[r+1] */
    int vol_l, vol_r;                /* 0..32768 */
} AoPort;

static AoPort g_ao[AO_MAX_PORTS];
static pthread_mutex_t g_ao_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ao_cv = PTHREAD_COND_INITIALIZER;
static int g_ao_max_pull;             /* largest callback for the current stream, under g_ao_lock */
static int g_ao_started, g_ao_dev_ok;
static float g_ao_master = 1.0f;
static void (*g_ao_test_sink)(const int16_t *pcm, int frames);   /* test hook */

void media_audio_set_master_volume(float v) { g_ao_master = v < 0 ? 0 : v > 2 ? 2 : v; }
void media_audio_set_test_sink(void (*fn)(const int16_t *, int)) { g_ao_test_sink = fn; }

static void ao_stream_start(void *user) {
    (void)user;
    pthread_mutex_lock(&g_ao_lock);
    g_ao_max_pull = 0;
    pthread_mutex_unlock(&g_ao_lock);
}

static void ao_mix(void *user, int16_t *out, int frames) {
    (void)user;
    static int32_t *acc; static int acc_cap;
    if (frames > acc_cap) { acc = (int32_t *)realloc(acc, (size_t)frames * 2 * sizeof(int32_t)); acc_cap = frames; }
    memset(acc, 0, (size_t)frames * 2 * sizeof(int32_t));
    pthread_mutex_lock(&g_ao_lock);
    if (frames > g_ao_max_pull) g_ao_max_pull = frames;
    for (int p = 0; p < AO_MAX_PORTS; p++) {
        AoPort *pt = &g_ao[p];
        if (!pt->used || pt->count == 0) continue;
        const int vl = pt->vol_l, vr = pt->vol_r;
        if (pt->freq == AO_RATE) {
            int n = frames < pt->count ? frames : pt->count;
            for (int i = 0; i < n; i++) {
                int idx = (pt->r + i) % pt->cap;
                acc[2*i]   += (pt->ring[2*idx]   * vl) >> 15;
                acc[2*i+1] += (pt->ring[2*idx+1] * vr) >> 15;
            }
            pt->r = (pt->r + n) % pt->cap; pt->count -= n;
        } else {
            double step = (double)pt->freq / AO_RATE;
            for (int i = 0; i < frames && pt->count > 1; i++) {
                int i0 = pt->r, i1 = (pt->r + 1) % pt->cap;
                double f = pt->frac;
                double l = pt->ring[2*i0]   * (1 - f) + pt->ring[2*i1]   * f;
                double rr = pt->ring[2*i0+1] * (1 - f) + pt->ring[2*i1+1] * f;
                acc[2*i]   += (int32_t)(l * vl) >> 15;
                acc[2*i+1] += (int32_t)(rr * vr) >> 15;
                pt->frac += step;
                while (pt->frac >= 1.0 && pt->count > 1) { pt->frac -= 1.0; pt->r = (pt->r + 1) % pt->cap; pt->count--; }
            }
        }
    }
    pthread_cond_broadcast(&g_ao_cv);
    pthread_mutex_unlock(&g_ao_lock);
    float m = g_ao_master;
    for (int i = 0; i < frames * 2; i++) {
        int32_t v = (int32_t)(acc[i] * m);
        out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    if (g_ao_test_sink) g_ao_test_sink(out, frames);
}

static void *ao_timer_thread(void *arg) {
    (void)arg;
    int16_t buf[480 * 2];
    for (;;) { media_sleep_ms(10); ao_mix(NULL, buf, 480); }
    return NULL;
}

static void ao_ensure_started(void) {
    if (g_ao_started) return;
    g_ao_started = 1;
    if (plat_audio_open(AO_RATE, 2, ao_stream_start, ao_mix, NULL) == 0) { g_ao_dev_ok = 1; MLOGI("audio: platform stream open (48000 Hz stereo)"); }
    else {
        MLOGW("audio: no platform audio device - using a silent real-time drain");
        pthread_t th; if (pthread_create(&th, NULL, ao_timer_thread, NULL) == 0) pthread_detach(th);
    }
}

static int ao_alloc_ring(AoPort *p) {
    free(p->ring); p->cap = p->len * 4 + 64;
    p->ring = (int16_t *)calloc((size_t)p->cap * 2, sizeof(int16_t));
    p->r = p->count = 0; p->frac = 0;
    return p->ring ? 0 : -1;
}

static int ao_pending_limit(AoPort *p) {
    int pull = g_ao_max_pull;
    if (p->freq != AO_RATE && pull > 0)
        pull = (int)(((int64_t)pull * p->freq + AO_RATE - 1) / AO_RATE) + 1;  /* interpolation lookahead */
    if (pull < AO_QUEUE_GRAINS * p->len) pull = AO_QUEUE_GRAINS * p->len;
    if (pull <= p->len) return p->len;

    /* Grow only on the producer, preserving any PCM already queued. */
    int cap = pull + p->len;
    if (cap > p->cap) {
        int16_t *ring = (int16_t *)malloc((size_t)cap * 2 * sizeof(*ring));
        if (!ring) return p->cap - p->len;
        int first = p->count < p->cap - p->r ? p->count : p->cap - p->r;
        memcpy(ring, p->ring + 2 * p->r, (size_t)first * 2 * sizeof(*ring));
        memcpy(ring + 2 * first, p->ring, (size_t)(p->count - first) * 2 * sizeof(*ring));
        free(p->ring);
        p->ring = ring;
        p->cap = cap;
        p->r = 0;
    }
    return pull;
}

static void ao_OpenPort(GuestCtx *c) {
    int type = (int)ARG(0), len = (int)ARG(1), freq = (int)ARG(2), mode = (int)ARG(3);
    if (type < 0 || type > 2) { RET(0x8026000A); return; }
    if (len < 64 || len > 65472 || (len & 63)) { RET(0x80260006); return; }
    if (mode != 0 && mode != 1) { RET(0x80260007); return; }
    if (freq < 8000 || freq > 48000) { RET(0x80260008); return; }
    if (type == 0 && freq != 48000) { RET(0x80260008); return; }
    ao_ensure_started();
    pthread_mutex_lock(&g_ao_lock);
    int port = -1;
    for (int i = 0; i < AO_MAX_PORTS; i++) if (!g_ao[i].used) { port = i; break; }
    if (port < 0) { pthread_mutex_unlock(&g_ao_lock); RET(0x80260005); return; }
    AoPort *p = &g_ao[port];
    p->used = 1; p->type = type; p->len = len; p->freq = freq; p->mode = mode; p->vol_l = p->vol_r = 32768;
    if (ao_alloc_ring(p) < 0) { p->used = 0; pthread_mutex_unlock(&g_ao_lock); RET(0x8026000D); return; }
    pthread_mutex_unlock(&g_ao_lock);
    MLOGI("sceAudioOutOpenPort type %d len %d freq %d mode %d -> port %d", type, len, freq, mode, port);
    RET(port);
}
static void ao_ReleasePort(GuestCtx *c) {
    int port = (int)ARG(0);
    if (port < 0 || port >= AO_MAX_PORTS) { RET(0x80260003); return; }
    pthread_mutex_lock(&g_ao_lock);
    if (!g_ao[port].used) { pthread_mutex_unlock(&g_ao_lock); RET(0x80260001); return; }
    g_ao[port].used = 0; free(g_ao[port].ring); g_ao[port].ring = NULL; g_ao[port].count = 0;
    pthread_cond_broadcast(&g_ao_cv);
    pthread_mutex_unlock(&g_ao_lock);
    RET(0);
}

static void ao_wait_locked(AoPort *p, int max_pending, int timeout_ms) {
    struct timespec ts;
#ifdef _WIN32
    /* winpthreads: absolute CLOCK_REALTIME deadline */
#endif
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000; ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    while (p->used && p->count > max_pending) {
        if (pthread_cond_timedwait(&g_ao_cv, &g_ao_lock, &ts) != 0) break;   /* device stalled: do not hang the game */
    }
}

static void ao_Output(GuestCtx *c) {
    int port = (int)ARG(0); uint32_t buf = ARG(1);
    if (port < 0 || port >= AO_MAX_PORTS) { RET(0x80260003); return; }
    pthread_mutex_lock(&g_ao_lock);
    AoPort *p = &g_ao[port];
    if (!p->used) { pthread_mutex_unlock(&g_ao_lock); RET(0x80260001); return; }
    if (!buf) {                                   /* drain: return when everything queued has been played */
        ao_wait_locked(p, 0, 1000);
        int rest = p->count; pthread_mutex_unlock(&g_ao_lock); RET(rest); return;
    }
    ao_wait_locked(p, ao_pending_limit(p), 500);
    if (!p->used) { pthread_mutex_unlock(&g_ao_lock); RET(0x80260001); return; }
    const int16_t *src = (const int16_t *)G2H(buf);
    int n = p->len;
    if (p->count + n > p->cap) { p->r = (p->r + (p->count + n - p->cap)) % p->cap; p->count = p->cap - n; }   /* overrun: drop oldest */
    int w = (p->r + p->count) % p->cap;
    for (int i = 0; i < n; i++) {
        int16_t l, r;
        if (p->mode == 1) { l = src[2*i]; r = src[2*i+1]; } else { l = r = src[i]; }
        p->ring[2*w] = l; p->ring[2*w+1] = r; w = (w + 1) % p->cap;
    }
    p->count += n;
    int rest = p->count;
    pthread_mutex_unlock(&g_ao_lock);
    RET(rest);
}
static void ao_SetVolume(GuestCtx *c) {
    int port = (int)ARG(0), flags = (int)ARG(1); uint32_t vp = ARG(2);
    if (port < 0 || port >= AO_MAX_PORTS || !g_ao[port].used) { RET(0x80260003); return; }
    if (!vp) { RET(0x80260004); return; }
    int vl = (int)GR32(c, vp), vr = (int)GR32(c, vp + 4);
    if (vl < 0) vl = 0; if (vl > 32768) vl = 32768; if (vr < 0) vr = 0; if (vr > 32768) vr = 32768;
    pthread_mutex_lock(&g_ao_lock);
    if (flags & 1) g_ao[port].vol_l = vl;
    if (flags & 2) g_ao[port].vol_r = vr;
    pthread_mutex_unlock(&g_ao_lock);
    RET(0);
}
static void ao_SetConfig(GuestCtx *c) {
    int port = (int)ARG(0), len = (int)ARG(1), freq = (int)ARG(2), mode = (int)ARG(3);
    if (port < 0 || port >= AO_MAX_PORTS || !g_ao[port].used) { RET(0x80260003); return; }
    pthread_mutex_lock(&g_ao_lock);
    AoPort *p = &g_ao[port];
    if (len > 0) p->len = len;
    if (freq > 0) p->freq = freq;
    if (mode == 0 || mode == 1) p->mode = mode;
    ao_alloc_ring(p);
    pthread_mutex_unlock(&g_ao_lock);
    RET(0);
}
static void ao_GetConfig(GuestCtx *c) {
    int port = (int)ARG(0), type = (int)ARG(1);
    if (port < 0 || port >= AO_MAX_PORTS || !g_ao[port].used) { RET(0x80260003); return; }
    RET(type == 0 ? g_ao[port].len : type == 1 ? g_ao[port].freq : g_ao[port].mode);
}
static void ao_GetRestSample(GuestCtx *c) {
    int port = (int)ARG(0);
    if (port < 0 || port >= AO_MAX_PORTS || !g_ao[port].used) { RET(0x80260003); return; }
    RET(g_ao[port].count);
}
static void ao_GetAdopt(GuestCtx *c) { RET(1); }   /* This process retains audio output; there is no system BGM to take it over. */
static void ao_ret0(GuestCtx *c) { RET(0); }

#define AUDIO_OUT_EXPORTS \
    E(sceAudioOutOpenPort, ao_OpenPort), E(sceAudioOutReleasePort, ao_ReleasePort), E(sceAudioOutOutput, ao_Output), \
    E(sceAudioOutSetVolume, ao_SetVolume), E(sceAudioOutSetConfig, ao_SetConfig), E(sceAudioOutGetConfig, ao_GetConfig), \
    E(sceAudioOutGetRestSample, ao_GetRestSample), E(sceAudioOutGetAdopt, ao_GetAdopt), E(sceAudioOutSetAlcMode, ao_ret0),
