/*
 * Clean-room XAudio2 2.7 COM runtime and multi-voice software audio mixer.
 * Original implementation for lb3-clean.
 */
#include "win32_internal.h"

#include <SDL.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- XAudio2 2.7 constants ---- */
#define XA2_E_INVALID_CALL          0x88960001u
#define XA2_E_XMA_DECODER_ERROR     0x88960002u
#define XA2_E_XAPO_CREATION_FAILED  0x88960003u
#define XA2_E_DEVICE_INVALIDATED    0x88960004u

#define XA2_COMMIT_NOW              0u
#define XA2_COMMIT_ALL              0u
#define XA2_END_OF_STREAM           0x0040u
#define XA2_LOOP_INFINITE           255u
#define XA2_DEFAULT_FREQ_RATIO      2.0f
#define XA2_MIN_FREQ_RATIO          (1.0f / 1024.0f)
#define XA2_MAX_FREQ_RATIO          1024.0f
#define XA2_MAX_BUFFER_COUNT        64u
#define XA2_GLOBAL_DEFAULT_DEVICE   0x0000000Fu

#define WAVE_FMT_PCM                0x0001u
#define WAVE_FMT_ADPCM              0x0002u
#define WAVE_FMT_IEEE_FLOAT         0x0003u
#define WAVE_FMT_EXTENSIBLE         0xFFFEu

/* ---- Mixer configuration ---- */
#define XA2_SAMPLE_RATE             48000u
#define XA2_OUTPUT_CHANNELS         2u
#define XA2_QUANTUM_FRAMES          480u   /* 10 ms at 48 kHz */
#define XA2_QUANTUM_BYTES           (XA2_QUANTUM_FRAMES * XA2_OUTPUT_CHANNELS * sizeof(int16_t)) /* 1920 */
#define XA2_LOW_WATER_BYTES         (XA2_QUANTUM_BYTES * 2u) /* 20 ms = 3840 */
#define XA2_TARGET_QUEUE_BYTES      (XA2_QUANTUM_BYTES * 5u) /* 50 ms = 9600 */
#define XA2_QUANTUM_NS              10000000LL               /* 10 ms */
#define XA2_STALL_SNAP_NS           50000000LL               /* 50 ms */

#define XA2_MAX_CHANNELS            8u
#define XA2_MAX_SENDS               8u
#define XA2_MAX_SOURCE_VOICES       256u
#define XA2_MAX_SUBMIX_VOICES       32u
#define XA2_MAX_MASTER_VOICES       4u
#define XA2_MAX_ENGINE_CBS          16u
#define XA2_MAX_ADPCM_COEFS         32u
#define XA2_MAX_DEFERRED_OPS        2048u
#define XA2_MAX_PENDING_CBS         4096u

/* ---- Voice COM object layout ---- */
enum VoiceKind {
    VK_NONE   = 0,
    VK_MASTER = 1,
    VK_SUBMIX = 2,
    VK_SOURCE = 3
};

/* ---- Output send descriptor ---- */
typedef struct VoiceSend {
    uint32_t dest_va;     /* guest IXAudio2Voice* VA (0 = default master) */
    uint32_t dest_gen;    /* target voice generation (prevents ghost routing on VA recycle) */
    uint32_t flags;
    uint32_t src_ch;
    uint32_t dst_ch;
    float    matrix[XA2_MAX_CHANNELS * XA2_MAX_CHANNELS]; /* [dst * src_ch + src] */
} VoiceSend;

/* ---- Decoded queued buffer ---- */
typedef struct SourceBuf {
    float    *samples;      /* interleaved float samples [total_frames * channels] */
    uint32_t  alloc_bytes;  /* tracked for performance stats */
    uint32_t  total_frames;
    uint32_t  flags;
    uint32_t  play_begin;
    uint32_t  play_end;
    uint32_t  loop_begin;
    uint32_t  loop_end;
    uint32_t  loops_remaining; /* 0 = no loop, 255 = infinite */
    uint32_t  context_va;
    bool      started;
} SourceBuf;

/* ---- Source format descriptor ---- */
typedef struct SourceFormat {
    uint16_t format_tag;      /* resolved: PCM, ADPCM, or IEEE_FLOAT */
    uint16_t channels;
    uint32_t sample_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    uint16_t samples_per_block;
    uint16_t num_coef;
    int16_t  coef[XA2_MAX_ADPCM_COEFS][2];
} SourceFormat;

/* ---- Voice state (shared base for master/submix/source) ---- */
typedef struct VoiceSlot {
    bool         active;
    uint32_t     generation;
    uint32_t     kind;
    uint32_t     slot_idx;
    uint32_t     com_va;           /* recycled across DestroyVoice/Create*Voice */

    uint32_t     creation_flags;
    uint32_t     channels;
    uint32_t     sample_rate;
    uint32_t     processing_stage; /* submix only */

    float        volume;
    float        channel_volumes[XA2_MAX_CHANNELS];

    bool         use_default_master;
    uint32_t     num_sends;
    VoiceSend    sends[XA2_MAX_SENDS];
    VoiceSend    default_send;

    /* Filter parameters (stored for GetFilterParameters) */
    uint32_t     filter_type;
    float        filter_freq;
    float        filter_one_over_q;

    /* Source voice specific state */
    bool         started;
    float        freq_ratio;
    float        max_freq_ratio;
    uint32_t     callback_va;
    SourceFormat fmt;

    SourceBuf    queue[XA2_MAX_BUFFER_COUNT];
    uint32_t     q_head;
    uint32_t     q_count;
    double       play_pos;             /* fractional source frame index in current buffer */
    double       carry_frac;           /* fractional phase carry across chained buffers */
    double       samples_played_exact; /* exact floating-point source sample accumulator */
    uint64_t     samples_played;       /* cumulative source samples played */

    /* Submix / master scratch mix buffer (480 frames * up to 8 channels) */
    float        mix_buf[XA2_QUANTUM_FRAMES * XA2_MAX_CHANNELS];
} VoiceSlot;

/* ---- Deferred OperationSet queue ---- */
enum DeferredOpType {
    DOP_SET_VOLUME = 1,
    DOP_SET_CHANNEL_VOLUMES,
    DOP_SET_OUTPUT_MATRIX,
    DOP_START,
    DOP_STOP,
    DOP_EXIT_LOOP,
    DOP_SET_FREQ_RATIO
};

typedef struct DeferredOp {
    uint32_t op_set;
    uint32_t op_type;
    uint32_t voice_kind;
    uint32_t voice_idx;
    uint32_t voice_gen;
    float    fval;
    uint32_t uval;
    uint32_t dest_va;
    uint32_t src_ch;
    uint32_t dst_ch;
    float    arr[XA2_MAX_CHANNELS * XA2_MAX_CHANNELS];
} DeferredOp;

/* ---- Queued guest callback events ---- */
enum CallbackEventType {
    CB_ENGINE_PASS_START = 1,
    CB_ENGINE_PASS_END,
    CB_VOICE_PASS_START,
    CB_VOICE_PASS_END,
    CB_VOICE_STREAM_END,
    CB_VOICE_BUFFER_START,
    CB_VOICE_BUFFER_END,
    CB_VOICE_LOOP_END
};

typedef struct CallbackEvent {
    uint32_t type;
    uint32_t cb_va;
    uint32_t arg1;
    uint32_t voice_idx;  /* for voice validity check, 0xFFFFFFFF for engine */
    uint32_t voice_gen;
} CallbackEvent;

/* ---- Global XAudio2 engine state ---- */
typedef struct XAudioEngine {
    pthread_mutex_t lock;
    pthread_cond_t  cond;

    bool            vtables_ready;
    uint32_t        vtbl_xaudio2;
    uint32_t        vtbl_master;
    uint32_t        vtbl_submix;
    uint32_t        vtbl_source;

    uint32_t        engine_com_va;
    int32_t         ref_count;
    bool            engine_running;
    bool            paused;
    bool            thread_started;
    bool            thread_stop;
    pthread_t       mixer_thread;

    SDL_AudioDeviceID sdl_dev;
    bool              sdl_attempted;

    uint32_t        engine_cbs[XA2_MAX_ENGINE_CBS];
    uint32_t        engine_cb_count;

    VoiceSlot       masters[XA2_MAX_MASTER_VOICES];
    VoiceSlot       submixes[XA2_MAX_SUBMIX_VOICES];
    VoiceSlot       sources[XA2_MAX_SOURCE_VOICES];
    bool            has_active_master;
    uint32_t        active_master_idx;

    DeferredOp      deferred_ops[XA2_MAX_DEFERRED_OPS];
    uint32_t        deferred_count;

    CallbackEvent   flushed_cbs[XA2_MAX_PENDING_CBS];
    uint32_t        flushed_cb_head;
    uint32_t        flushed_cb_count;

    /* Performance counters */
    uint64_t        audio_ns_accum;
    uint64_t        total_ns_accum;
    bool            has_quantum_stats;
    uint32_t        min_quantum_us;
    uint32_t        max_quantum_us;
    uint32_t        glitches;
    uint32_t        mem_usage_bytes;
} XAudioEngine;

static XAudioEngine g_xa = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER
};

/* ---- Standard MS-ADPCM tables ---- */
static const int16_t k_adpcm_default_coef[7][2] = {
    { 256,    0 },
    { 512, -256 },
    {   0,    0 },
    { 192,   64 },
    { 240,    0 },
    { 460, -208 },
    { 392, -232 }
};

static const int32_t k_adpcm_adapt_table[16] = {
    230, 230, 230, 230, 307, 409, 512, 614,
    768, 614, 512, 409, 307, 230, 230, 230
};

/* ---- Time helpers ---- */
static inline int64_t ts_to_ns(const struct timespec *ts) {
    return (int64_t)ts->tv_sec * 1000000000LL + (int64_t)ts->tv_nsec;
}

static inline struct timespec ns_to_ts(int64_t ns) {
    struct timespec ts;
    ts.tv_sec  = (time_t)(ns / 1000000000LL);
    ts.tv_nsec = (long)(ns % 1000000000LL);
    if (ts.tv_nsec < 0) {
        ts.tv_sec -= 1;
        ts.tv_nsec += 1000000000L;
    }
    return ts;
}

static inline int64_t mono_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts_to_ns(&ts);
}

static inline bool is_finite_f(float v) {
    return isfinite(v) != 0;
}

/* ---- Default channel-routing matrix builder ---- */
static void init_default_matrix(float *mat, uint32_t src_ch, uint32_t dst_ch) {
    if (src_ch == 0) src_ch = 1;
    if (dst_ch == 0) dst_ch = 1;
    if (src_ch > XA2_MAX_CHANNELS) src_ch = XA2_MAX_CHANNELS;
    if (dst_ch > XA2_MAX_CHANNELS) dst_ch = XA2_MAX_CHANNELS;
    memset(mat, 0, sizeof(float) * XA2_MAX_CHANNELS * XA2_MAX_CHANNELS);

    if (src_ch == dst_ch) {
        for (uint32_t c = 0; c < src_ch; c++) {
            mat[c * src_ch + c] = 1.0f;
        }
        return;
    }
    if (src_ch == 1u && dst_ch >= 2u) {
        /* Mono -> stereo/multi: equal-power front L/R */
        mat[0u * src_ch + 0u] = 0.70710678f;
        mat[1u * src_ch + 0u] = 0.70710678f;
        return;
    }
    if (dst_ch == 1u) {
        /* Multi -> mono downmix */
        float g = 1.0f / (float)src_ch;
        for (uint32_t sc = 0; sc < src_ch; sc++) {
            mat[0u * src_ch + sc] = g;
        }
        return;
    }
    if (dst_ch == 2u) {
        /* Multi -> stereo downmix (FL, FR, FC, LFE, BL, BR, SL, SR) */
        mat[0u * src_ch + 0u] = 1.0f; /* FL -> L */
        mat[1u * src_ch + 1u] = 1.0f; /* FR -> R */
        if (src_ch == 4u) {
            /* Quad: FL, FR, BL, BR */
            mat[0u * src_ch + 2u] = 0.70710678f;
            mat[1u * src_ch + 3u] = 0.70710678f;
        } else {
            if (src_ch >= 3u) { /* FC -> L+R */
                mat[0u * src_ch + 2u] = 0.70710678f;
                mat[1u * src_ch + 2u] = 0.70710678f;
            }
            if (src_ch >= 4u) { /* LFE -> L+R */
                mat[0u * src_ch + 3u] = 0.5f;
                mat[1u * src_ch + 3u] = 0.5f;
            }
            if (src_ch >= 5u) mat[0u * src_ch + 4u] = 0.70710678f; /* BL/SL -> L */
            if (src_ch >= 6u) mat[1u * src_ch + 5u] = 0.70710678f; /* BR/SR -> R */
            if (src_ch >= 7u) mat[0u * src_ch + 6u] = 0.70710678f; /* SL -> L */
            if (src_ch >= 8u) mat[1u * src_ch + 7u] = 0.70710678f; /* SR -> R */
        }
        return;
    }

    uint32_t m = (src_ch < dst_ch) ? src_ch : dst_ch;
    for (uint32_t c = 0; c < m; c++) {
        mat[c * src_ch + c] = 1.0f;
    }
}

/* ---- Voice lookup helpers (call with g_xa.lock held) ---- */
static VoiceSlot *voice_from_va_locked(uint32_t va) {
    if (va < VM_GUARD_END) return NULL;
    uint32_t kind = vm_r32(va + 4u);
    uint32_t idx  = vm_r32(va + 8u);
    VoiceSlot *v = NULL;
    if (kind == VK_MASTER && idx < XA2_MAX_MASTER_VOICES) {
        v = &g_xa.masters[idx];
    } else if (kind == VK_SUBMIX && idx < XA2_MAX_SUBMIX_VOICES) {
        v = &g_xa.submixes[idx];
    } else if (kind == VK_SOURCE && idx < XA2_MAX_SOURCE_VOICES) {
        v = &g_xa.sources[idx];
    }
    if (!v || !v->active || v->com_va != va) return NULL;
    return v;
}

static VoiceSlot *voice_by_id_locked(uint32_t kind, uint32_t idx, uint32_t gen) {
    VoiceSlot *v = NULL;
    if (kind == VK_MASTER && idx < XA2_MAX_MASTER_VOICES) {
        v = &g_xa.masters[idx];
    } else if (kind == VK_SUBMIX && idx < XA2_MAX_SUBMIX_VOICES) {
        v = &g_xa.submixes[idx];
    } else if (kind == VK_SOURCE && idx < XA2_MAX_SOURCE_VOICES) {
        v = &g_xa.sources[idx];
    }
    if (!v || !v->active || v->generation != gen) return NULL;
    return v;
}

static VoiceSlot *active_master_locked(void) {
    if (g_xa.has_active_master &&
        g_xa.active_master_idx < XA2_MAX_MASTER_VOICES &&
        g_xa.masters[g_xa.active_master_idx].active) {
        return &g_xa.masters[g_xa.active_master_idx];
    }
    return NULL;
}

static uint32_t master_channels_locked(void) {
    VoiceSlot *m = active_master_locked();
    return m ? m->channels : XA2_OUTPUT_CHANNELS;
}

/* ---- Free one SourceBuf ---- */
static void free_source_buf_locked(SourceBuf *b) {
    if (b->samples) {
        free(b->samples);
        b->samples = NULL;
    }
    if (g_xa.mem_usage_bytes >= b->alloc_bytes) {
        g_xa.mem_usage_bytes -= b->alloc_bytes;
    } else {
        g_xa.mem_usage_bytes = 0;
    }
    b->alloc_bytes = 0;
}

/* ---- Pending flushed callback ring helper (call with g_xa.lock held) ---- */
static void push_flushed_cb_locked(uint32_t type, uint32_t cb_va, uint32_t arg1,
                                   uint32_t voice_idx, uint32_t voice_gen) {
    if (cb_va < VM_GUARD_END) return;
    if (g_xa.flushed_cb_count >= XA2_MAX_PENDING_CBS) return;
    uint32_t tail = (g_xa.flushed_cb_head + g_xa.flushed_cb_count) % XA2_MAX_PENDING_CBS;
    CallbackEvent *ev = &g_xa.flushed_cbs[tail];
    ev->type      = type;
    ev->cb_va     = cb_va;
    ev->arg1      = arg1;
    ev->voice_idx = voice_idx;
    ev->voice_gen = voice_gen;
    g_xa.flushed_cb_count++;
}

/* ---- Send list setup helper (call with g_xa.lock held) ---- */
static uint32_t set_output_voices_locked(VoiceSlot *v, uint32_t send_list_va) {
    if (v->kind == VK_MASTER) {
        return XA2_E_INVALID_CALL;
    }
    uint32_t master_ch = master_channels_locked();
    if (send_list_va == 0u) {
        v->use_default_master = true;
        v->num_sends = 0;
        v->default_send.dest_va = 0;
        v->default_send.flags   = 0;
        v->default_send.src_ch  = v->channels;
        v->default_send.dst_ch  = master_ch;
        init_default_matrix(v->default_send.matrix, v->channels, master_ch);
        return W32_S_OK;
    }

    uint32_t count    = vm_r32(send_list_va + 0u);
    uint32_t sends_va = vm_r32(send_list_va + 4u);
    if (count > 0 && sends_va < VM_GUARD_END) {
        return XA2_E_INVALID_CALL;
    }

    v->use_default_master = false;
    v->num_sends = 0;
    for (uint32_t i = 0; i < count && v->num_sends < XA2_MAX_SENDS; i++) {
        uint32_t desc_va = sends_va + i * 8u;
        uint32_t flags   = vm_r32(desc_va + 0u);
        uint32_t dest_va = vm_r32(desc_va + 4u);
        VoiceSlot *dst   = voice_from_va_locked(dest_va);
        if (!dst || dst == v) continue;
        VoiceSend *s = &v->sends[v->num_sends++];
        s->dest_va  = dest_va;
        s->dest_gen = dst->generation;
        s->flags    = flags;
        s->src_ch   = v->channels;
        s->dst_ch   = dst->channels;
        init_default_matrix(s->matrix, s->src_ch, s->dst_ch);
    }
    return W32_S_OK;
}

/* ---- Resolve target VoiceSend for Set/GetOutputMatrix (call with g_xa.lock held) ---- */
static VoiceSend *find_send_for_matrix_locked(VoiceSlot *v, uint32_t dest_va) {
    if (v->use_default_master) {
        VoiceSlot *m = active_master_locked();
        if (dest_va == 0u || (m && dest_va == m->com_va)) {
            return &v->default_send;
        }
        return NULL;
    }
    if (dest_va == 0u) {
        if (v->num_sends == 1u) {
            return &v->sends[0];
        }
        return NULL;
    }
    for (uint32_t i = 0; i < v->num_sends; i++) {
        if (v->sends[i].dest_va == dest_va) {
            return &v->sends[i];
        }
    }
    return NULL;
}

/* ---- Apply mutable voice operations immediately (call with g_xa.lock held) ---- */
static void apply_set_volume_locked(VoiceSlot *v, float vol) {
    if (is_finite_f(vol)) {
        v->volume = vol;
    }
}

static void apply_set_channel_volumes_locked(VoiceSlot *v, uint32_t ch, const float *vols) {
    uint32_t n = (ch < XA2_MAX_CHANNELS) ? ch : XA2_MAX_CHANNELS;
    for (uint32_t i = 0; i < n; i++) {
        if (is_finite_f(vols[i])) {
            v->channel_volumes[i] = vols[i];
        }
    }
}

static void apply_set_output_matrix_locked(VoiceSlot *v, uint32_t dest_va,
                                           uint32_t src_ch, uint32_t dst_ch,
                                           const float *mat) {
    VoiceSend *s = find_send_for_matrix_locked(v, dest_va);
    if (!s) return;
    if (src_ch == 0 || dst_ch == 0 || src_ch > XA2_MAX_CHANNELS || dst_ch > XA2_MAX_CHANNELS) {
        return;
    }
    s->src_ch = src_ch;
    s->dst_ch = dst_ch;
    uint32_t total = src_ch * dst_ch;
    for (uint32_t i = 0; i < total; i++) {
        s->matrix[i] = is_finite_f(mat[i]) ? mat[i] : 0.0f;
    }
}

static void apply_start_locked(VoiceSlot *v) {
    if (v->kind == VK_SOURCE) {
        v->started = true;
    }
}

static void apply_stop_locked(VoiceSlot *v) {
    if (v->kind == VK_SOURCE) {
        v->started = false;
    }
}

static void apply_exit_loop_locked(VoiceSlot *v) {
    if (v->kind == VK_SOURCE && v->q_count > 0) {
        v->queue[v->q_head].loops_remaining = 0u;
    }
}

static void apply_set_freq_ratio_locked(VoiceSlot *v, float ratio) {
    if (v->kind != VK_SOURCE || !is_finite_f(ratio)) return;
    if (ratio < XA2_MIN_FREQ_RATIO) ratio = XA2_MIN_FREQ_RATIO;
    if (ratio > v->max_freq_ratio)  ratio = v->max_freq_ratio;
    v->freq_ratio = ratio;
}

static void queue_deferred_op_locked(const DeferredOp *op) {
    if (g_xa.deferred_count < XA2_MAX_DEFERRED_OPS) {
        g_xa.deferred_ops[g_xa.deferred_count++] = *op;
    }
}

static void commit_deferred_ops_locked(uint32_t op_set) {
    uint32_t write_idx = 0;
    for (uint32_t i = 0; i < g_xa.deferred_count; i++) {
        DeferredOp *op = &g_xa.deferred_ops[i];
        if (op_set != XA2_COMMIT_ALL && op->op_set != op_set) {
            if (write_idx != i) {
                g_xa.deferred_ops[write_idx] = *op;
            }
            write_idx++;
            continue;
        }
        VoiceSlot *v = voice_by_id_locked(op->voice_kind, op->voice_idx, op->voice_gen);
        if (!v) continue;
        switch (op->op_type) {
            case DOP_SET_VOLUME:
                apply_set_volume_locked(v, op->fval);
                break;
            case DOP_SET_CHANNEL_VOLUMES:
                apply_set_channel_volumes_locked(v, op->uval, op->arr);
                break;
            case DOP_SET_OUTPUT_MATRIX:
                apply_set_output_matrix_locked(v, op->dest_va, op->src_ch, op->dst_ch, op->arr);
                break;
            case DOP_START:
                apply_start_locked(v);
                break;
            case DOP_STOP:
                apply_stop_locked(v);
                break;
            case DOP_EXIT_LOOP:
                apply_exit_loop_locked(v);
                break;
            case DOP_SET_FREQ_RATIO:
                apply_set_freq_ratio_locked(v, op->fval);
                break;
            default:
                break;
        }
    }
    g_xa.deferred_count = write_idx;
}

/* ---- WAVEFORMATEX parsing ---- */
static bool parse_wave_format(uint32_t fmt_va, SourceFormat *out) {
    if (fmt_va < VM_GUARD_END) return false;
    memset(out, 0, sizeof(*out));

    uint16_t tag        = vm_r16(fmt_va + 0u);
    uint16_t channels   = vm_r16(fmt_va + 2u);
    uint32_t rate       = vm_r32(fmt_va + 4u);
    uint16_t block_aln  = vm_r16(fmt_va + 12u);
    uint16_t bits       = vm_r16(fmt_va + 14u);
    uint16_t cb_size    = vm_r16(fmt_va + 16u);

    if (channels == 0 || channels > XA2_MAX_CHANNELS || rate == 0) {
        return false;
    }

    out->channels        = channels;
    out->sample_rate     = rate;
    out->block_align     = block_aln;
    out->bits_per_sample = bits;

    if (tag == WAVE_FMT_EXTENSIBLE) {
        if (cb_size < 22u) return false;
        uint16_t sub_tag = vm_r16(fmt_va + 24u);
        if (sub_tag == WAVE_FMT_PCM || sub_tag == WAVE_FMT_IEEE_FLOAT || sub_tag == WAVE_FMT_ADPCM) {
            tag = sub_tag;
        } else {
            return false;
        }
    }

    if (tag == WAVE_FMT_PCM) {
        if (bits != 8u && bits != 16u && bits != 24u && bits != 32u) {
            return false;
        }
        out->format_tag = WAVE_FMT_PCM;
        return true;
    }

    if (tag == WAVE_FMT_IEEE_FLOAT) {
        if (bits != 32u) return false;
        out->format_tag = WAVE_FMT_IEEE_FLOAT;
        return true;
    }

    if (tag == WAVE_FMT_ADPCM) {
        if (channels != 1u && channels != 2u) return false;
        if (block_aln < (uint16_t)(7u * channels)) return false;
        out->format_tag = WAVE_FMT_ADPCM;

        /* Default Microsoft 7 coefficient pairs */
        out->num_coef = 7u;
        for (uint32_t i = 0; i < 7u; i++) {
            out->coef[i][0] = k_adpcm_default_coef[i][0];
            out->coef[i][1] = k_adpcm_default_coef[i][1];
        }

        if (cb_size >= 4u) {
            out->samples_per_block = vm_r16(fmt_va + 18u);
            uint16_t ncoef = vm_r16(fmt_va + 20u);
            if (ncoef > 0 && cb_size >= (uint16_t)(4u + ncoef * 4u)) {
                if (ncoef > XA2_MAX_ADPCM_COEFS) ncoef = XA2_MAX_ADPCM_COEFS;
                out->num_coef = ncoef;
                for (uint32_t i = 0; i < ncoef; i++) {
                    out->coef[i][0] = (int16_t)vm_r16(fmt_va + 22u + i * 4u);
                    out->coef[i][1] = (int16_t)vm_r16(fmt_va + 24u + i * 4u);
                }
            }
        }
        if (out->samples_per_block == 0u) {
            uint32_t data_bytes = (uint32_t)block_aln - 7u * (uint32_t)channels;
            out->samples_per_block = (uint16_t)(2u + (channels == 1u ? data_bytes * 2u : data_bytes));
        }
        return true;
    }

    return false;
}

/* ---- Audio buffer decoders (into interleaved float [-1, 1]) ---- */
static inline int16_t read_le_i16(const uint8_t *p) {
    return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline int32_t read_le_i24(const uint8_t *p) {
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
    if (v & 0x00800000u) v |= 0xFF000000u;
    return (int32_t)v;
}

static inline int32_t read_le_i32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return (int32_t)v;
}

static inline int16_t adpcm_step(uint8_t nibble, int32_t coef1, int32_t coef2,
                                 int32_t *delta, int32_t *samp1, int32_t *samp2) {
    int32_t snib = (nibble >= 8u) ? ((int32_t)nibble - 16) : (int32_t)nibble;
    int32_t pred = ((*samp1) * coef1 + (*samp2) * coef2) / 256;
    pred += snib * (*delta);
    if (pred > 32767) pred = 32767;
    else if (pred < -32768) pred = -32768;

    *samp2 = *samp1;
    *samp1 = pred;

    int32_t next_delta = (k_adpcm_adapt_table[nibble & 0x0Fu] * (*delta)) / 256;
    if (next_delta < 16) next_delta = 16;
    *delta = next_delta;

    return (int16_t)pred;
}

static bool decode_ms_adpcm(const SourceFormat *fmt, const uint8_t *src, uint32_t src_bytes,
                            float **out_samples, uint32_t *out_frames, uint32_t *out_alloc_bytes) {
    uint32_t ch          = fmt->channels;
    uint32_t blk_align   = fmt->block_align;
    uint32_t hdr_bytes   = 7u * ch;
    uint32_t max_blk_frm = fmt->samples_per_block;

    if (blk_align < hdr_bytes || src_bytes < hdr_bytes) {
        *out_samples     = NULL;
        *out_frames      = 0;
        *out_alloc_bytes = 0;
        return true;
    }

    /* Compute exact total frames across full + partial trailing block */
    uint32_t total_frames = 0;
    for (uint32_t off = 0; off < src_bytes; off += blk_align) {
        uint32_t rem = src_bytes - off;
        uint32_t bsz = (rem < blk_align) ? rem : blk_align;
        if (bsz < hdr_bytes) break;
        uint32_t data_bytes = bsz - hdr_bytes;
        uint32_t f = 2u + (ch == 1u ? data_bytes * 2u : data_bytes);
        if (max_blk_frm > 0 && f > max_blk_frm) f = max_blk_frm;
        total_frames += f;
    }

    if (total_frames == 0 || total_frames > (64u * 1024u * 1024u)) {
        *out_samples     = NULL;
        *out_frames      = 0;
        *out_alloc_bytes = 0;
        return total_frames == 0;
    }

    size_t alloc_bytes = (size_t)total_frames * (size_t)ch * sizeof(float);
    float *dst = (float *)malloc(alloc_bytes);
    if (!dst) return false;

    const float scale = 1.0f / 32768.0f;
    uint32_t out_f = 0;
    uint32_t ncoef = fmt->num_coef ? fmt->num_coef : 7u;

    for (uint32_t off = 0; off < src_bytes; off += blk_align) {
        uint32_t rem = src_bytes - off;
        uint32_t bsz = (rem < blk_align) ? rem : blk_align;
        if (bsz < hdr_bytes) break;

        const uint8_t *blk = src + off;
        uint32_t data_bytes = bsz - hdr_bytes;
        uint32_t blk_frames = 2u + (ch == 1u ? data_bytes * 2u : data_bytes);
        if (max_blk_frm > 0 && blk_frames > max_blk_frm) blk_frames = max_blk_frm;

        if (ch == 1u) {
            uint8_t pred_idx = blk[0];
            if (pred_idx >= ncoef) pred_idx = 0;
            int32_t c1    = fmt->coef[pred_idx][0];
            int32_t c2    = fmt->coef[pred_idx][1];
            int32_t delta = read_le_i16(blk + 1);
            int32_t samp1 = read_le_i16(blk + 3);
            int32_t samp2 = read_le_i16(blk + 5);

            uint32_t produced = 0;
            if (produced < blk_frames) {
                dst[out_f++] = (float)samp2 * scale;
                produced++;
            }
            if (produced < blk_frames) {
                dst[out_f++] = (float)samp1 * scale;
                produced++;
            }

            const uint8_t *dp = blk + 7;
            for (uint32_t bi = 0; bi < data_bytes && produced < blk_frames; bi++) {
                uint8_t byte = dp[bi];
                int16_t s0 = adpcm_step((uint8_t)((byte >> 4) & 0x0Fu), c1, c2, &delta, &samp1, &samp2);
                dst[out_f++] = (float)s0 * scale;
                produced++;
                if (produced < blk_frames) {
                    int16_t s1 = adpcm_step((uint8_t)(byte & 0x0Fu), c1, c2, &delta, &samp1, &samp2);
                    dst[out_f++] = (float)s1 * scale;
                    produced++;
                }
            }
        } else {
            /* Stereo MS-ADPCM: 14-byte header */
            uint8_t p0 = blk[0];
            uint8_t p1 = blk[1];
            if (p0 >= ncoef) p0 = 0;
            if (p1 >= ncoef) p1 = 0;
            int32_t c1_l = fmt->coef[p0][0], c2_l = fmt->coef[p0][1];
            int32_t c1_r = fmt->coef[p1][0], c2_r = fmt->coef[p1][1];

            int32_t delta_l = read_le_i16(blk + 2);
            int32_t delta_r = read_le_i16(blk + 4);
            int32_t samp1_l = read_le_i16(blk + 6);
            int32_t samp1_r = read_le_i16(blk + 8);
            int32_t samp2_l = read_le_i16(blk + 10);
            int32_t samp2_r = read_le_i16(blk + 12);

            uint32_t produced = 0;
            if (produced < blk_frames) {
                dst[out_f * 2u + 0u] = (float)samp2_l * scale;
                dst[out_f * 2u + 1u] = (float)samp2_r * scale;
                out_f++;
                produced++;
            }
            if (produced < blk_frames) {
                dst[out_f * 2u + 0u] = (float)samp1_l * scale;
                dst[out_f * 2u + 1u] = (float)samp1_r * scale;
                out_f++;
                produced++;
            }

            const uint8_t *dp = blk + 14;
            for (uint32_t bi = 0; bi < data_bytes && produced < blk_frames; bi++) {
                uint8_t byte = dp[bi];
                int16_t sl = adpcm_step((uint8_t)((byte >> 4) & 0x0Fu), c1_l, c2_l, &delta_l, &samp1_l, &samp2_l);
                int16_t sr = adpcm_step((uint8_t)(byte & 0x0Fu), c1_r, c2_r, &delta_r, &samp1_r, &samp2_r);
                dst[out_f * 2u + 0u] = (float)sl * scale;
                dst[out_f * 2u + 1u] = (float)sr * scale;
                out_f++;
                produced++;
            }
        }
    }

    *out_samples     = dst;
    *out_frames      = out_f;
    *out_alloc_bytes = (uint32_t)alloc_bytes;
    return true;
}

static bool decode_audio_buffer(const SourceFormat *fmt, uint32_t data_va, uint32_t audio_bytes,
                                float **out_samples, uint32_t *out_frames, uint32_t *out_alloc_bytes) {
    *out_samples     = NULL;
    *out_frames      = 0;
    *out_alloc_bytes = 0;

    if (audio_bytes == 0u || data_va < VM_GUARD_END) {
        return true;
    }
    const uint8_t *src = (const uint8_t *)vm_ptr(data_va);

    if (fmt->format_tag == WAVE_FMT_ADPCM) {
        return decode_ms_adpcm(fmt, src, audio_bytes, out_samples, out_frames, out_alloc_bytes);
    }

    uint32_t ch = fmt->channels;
    uint32_t bytes_per_sample = (uint32_t)fmt->bits_per_sample / 8u;
    if (bytes_per_sample == 0 || ch == 0) return false;
    uint32_t frame_bytes = bytes_per_sample * ch;
    uint32_t frames = audio_bytes / frame_bytes;
    if (frames == 0) return true;
    if (frames > (64u * 1024u * 1024u)) return false;

    uint32_t total_samples = frames * ch;
    size_t alloc_bytes = (size_t)total_samples * sizeof(float);
    float *dst = (float *)malloc(alloc_bytes);
    if (!dst) return false;

    if (fmt->format_tag == WAVE_FMT_IEEE_FLOAT) {
        memcpy(dst, src, alloc_bytes);
    } else if (fmt->bits_per_sample == 8u) {
        const float scale = 1.0f / 128.0f;
        for (uint32_t i = 0; i < total_samples; i++) {
            dst[i] = ((float)src[i] - 128.0f) * scale;
        }
    } else if (fmt->bits_per_sample == 16u) {
        const float scale = 1.0f / 32768.0f;
        for (uint32_t i = 0; i < total_samples; i++) {
            dst[i] = (float)read_le_i16(src + i * 2u) * scale;
        }
    } else if (fmt->bits_per_sample == 24u) {
        const float scale = 1.0f / 8388608.0f;
        for (uint32_t i = 0; i < total_samples; i++) {
            dst[i] = (float)read_le_i24(src + i * 3u) * scale;
        }
    } else if (fmt->bits_per_sample == 32u) {
        const float scale = 1.0f / 2147483648.0f;
        for (uint32_t i = 0; i < total_samples; i++) {
            dst[i] = (float)read_le_i32(src + i * 4u) * scale;
        }
    } else {
        free(dst);
        return false;
    }

    *out_samples     = dst;
    *out_frames      = frames;
    *out_alloc_bytes = (uint32_t)alloc_bytes;
    return true;
}

/* ---- Local callback batch for lock-free dispatch ---- */
typedef struct CbBatch {
    CallbackEvent *items;
    uint32_t       count;
    uint32_t       cap;
} CbBatch;

static void cb_batch_push(CbBatch *b, uint32_t type, uint32_t cb_va, uint32_t arg1,
                          uint32_t voice_idx, uint32_t voice_gen) {
    if (cb_va < VM_GUARD_END) return;
    if (b->count >= b->cap) {
        uint32_t new_cap = b->cap ? b->cap * 2u : 256u;
        CallbackEvent *ni = (CallbackEvent *)realloc(b->items, (size_t)new_cap * sizeof(CallbackEvent));
        if (!ni) return;
        b->items = ni;
        b->cap   = new_cap;
    }
    CallbackEvent *ev = &b->items[b->count++];
    ev->type      = type;
    ev->cb_va     = cb_va;
    ev->arg1      = arg1;
    ev->voice_idx = voice_idx;
    ev->voice_gen = voice_gen;
}

/* Drain any callbacks queued by FlushSourceBuffers into a batch (call with g_xa.lock held) */
static void drain_flushed_cbs_locked(CbBatch *b) {
    while (g_xa.flushed_cb_count > 0) {
        CallbackEvent *ev = &g_xa.flushed_cbs[g_xa.flushed_cb_head];
        cb_batch_push(b, ev->type, ev->cb_va, ev->arg1, ev->voice_idx, ev->voice_gen);
        g_xa.flushed_cb_head = (g_xa.flushed_cb_head + 1u) % XA2_MAX_PENDING_CBS;
        g_xa.flushed_cb_count--;
    }
}

/* Dispatch collected callbacks on mixer thread VM context (MUST NOT hold g_xa.lock!) */
static void dispatch_callbacks(X86Ctx *cb_ctx, const CbBatch *b) {
    if (!cb_ctx || b->count == 0) return;

    for (uint32_t i = 0; i < b->count; i++) {
        const CallbackEvent *ev = &b->items[i];
        if (ev->cb_va < VM_GUARD_END) continue;

        /* Verify voice is still alive with same generation before firing voice callbacks */
        if (ev->voice_idx != 0xFFFFFFFFu) {
            pthread_mutex_lock(&g_xa.lock);
            bool alive = (ev->voice_idx < XA2_MAX_SOURCE_VOICES &&
                          g_xa.sources[ev->voice_idx].active &&
                          g_xa.sources[ev->voice_idx].generation == ev->voice_gen);
            pthread_mutex_unlock(&g_xa.lock);
            if (!alive) continue;
        }

        uint32_t vtbl_va = vm_r32(ev->cb_va);
        if (vtbl_va < VM_GUARD_END) continue;

        uint32_t slot = 0;
        int nargs = 1;
        uint32_t args[3] = { ev->cb_va, ev->arg1, 0u };

        switch (ev->type) {
            case CB_ENGINE_PASS_START:  slot = 0u; nargs = 1; break;
            case CB_ENGINE_PASS_END:    slot = 1u; nargs = 1; break;
            case CB_VOICE_PASS_START:   slot = 0u; nargs = 2; break;
            case CB_VOICE_PASS_END:     slot = 1u; nargs = 1; break;
            case CB_VOICE_STREAM_END:   slot = 2u; nargs = 1; break;
            case CB_VOICE_BUFFER_START: slot = 3u; nargs = 2; break;
            case CB_VOICE_BUFFER_END:   slot = 4u; nargs = 2; break;
            case CB_VOICE_LOOP_END:     slot = 5u; nargs = 2; break;
            default: continue;
        }

        uint32_t fn_va = vm_r32(vtbl_va + slot * 4u);
        if (fn_va < VM_GUARD_END) continue;

        vm_call_guest(cb_ctx, fn_va, nargs, args);
    }
}

/* ---- Software mixer core (call with g_xa.lock held) ---- */
static void mix_buffer_into_send_locked(const float *src_buf, uint32_t src_ch,
                                        float voice_vol, const float *ch_vols,
                                        const VoiceSend *send, VoiceSlot *dst_voice) {
    if (!dst_voice || !dst_voice->active) return;

    uint32_t dst_ch = dst_voice->channels;
    uint32_t mat_sc = send->src_ch ? send->src_ch : src_ch;
    uint32_t mat_dc = send->dst_ch ? send->dst_ch : dst_ch;
    uint32_t eff_sc = (src_ch < mat_sc) ? src_ch : mat_sc;
    uint32_t eff_dc = (dst_ch < mat_dc) ? dst_ch : mat_dc;
    if (eff_sc > XA2_MAX_CHANNELS) eff_sc = XA2_MAX_CHANNELS;
    if (eff_dc > XA2_MAX_CHANNELS) eff_dc = XA2_MAX_CHANNELS;

    /* Pre-bake combined gain matrix[dc][sc] = voice_vol * ch_vols[sc] * send->matrix[dc * mat_sc + sc] */
    float gain[XA2_MAX_CHANNELS][XA2_MAX_CHANNELS];
    bool any_nonzero = false;
    for (uint32_t dc = 0; dc < eff_dc; dc++) {
        for (uint32_t sc = 0; sc < eff_sc; sc++) {
            float g = voice_vol * ch_vols[sc] * send->matrix[dc * mat_sc + sc];
            gain[dc][sc] = g;
            if (g != 0.0f) any_nonzero = true;
        }
    }
    if (!any_nonzero) return;

    float *dst_buf = dst_voice->mix_buf;
    for (uint32_t f = 0; f < XA2_QUANTUM_FRAMES; f++) {
        const float *sp = src_buf + f * src_ch;
        float       *dp = dst_buf + f * dst_ch;
        for (uint32_t dc = 0; dc < eff_dc; dc++) {
            float acc = dp[dc];
            for (uint32_t sc = 0; sc < eff_sc; sc++) {
                acc += sp[sc] * gain[dc][sc];
            }
            dp[dc] = acc;
        }
    }
}

static void mix_voice_to_outputs_locked(VoiceSlot *v, const float *buf) {
    if (v->use_default_master) {
        VoiceSlot *m = active_master_locked();
        if (m) {
            if (v->default_send.dst_ch != m->channels) {
                v->default_send.src_ch = v->channels;
                v->default_send.dst_ch = m->channels;
                init_default_matrix(v->default_send.matrix, v->channels, m->channels);
            }
            mix_buffer_into_send_locked(buf, v->channels, v->volume, v->channel_volumes,
                                        &v->default_send, m);
        }
        return;
    }

    for (uint32_t i = 0; i < v->num_sends; i++) {
        VoiceSend *s = &v->sends[i];
        VoiceSlot *dst = voice_from_va_locked(s->dest_va);
        if (!dst || dst == v || dst->generation != s->dest_gen) continue;
        mix_buffer_into_send_locked(buf, v->channels, v->volume, v->channel_volumes, s, dst);
    }
}

static inline float soft_clamp(float x) {
    if (x > 0.9f) {
        float excess = x - 0.9f;
        x = 0.9f + 0.1f * (excess / (0.1f + excess));
        if (x > 1.0f) x = 1.0f;
    } else if (x < -0.9f) {
        float excess = -0.9f - x;
        x = -0.9f - 0.1f * (excess / (0.1f + excess));
        if (x < -1.0f) x = -1.0f;
    }
    return x;
}

static void render_source_voice_locked(VoiceSlot *v, CbBatch *post_cbs, float *src_scratch) {
    uint32_t ch = v->channels;
    memset(src_scratch, 0, sizeof(float) * XA2_QUANTUM_FRAMES * ch);

    double step = ((double)v->sample_rate * (double)v->freq_ratio) / (double)XA2_SAMPLE_RATE;
    if (step <= 0.0 || !isfinite(step)) step = 1.0;

    bool rendered_any = false;
    double samples_consumed = 0.0;

    for (uint32_t f = 0; f < XA2_QUANTUM_FRAMES; f++) {
        /* Advance past empty/completed buffers */
        while (v->q_count > 0) {
            SourceBuf *b = &v->queue[v->q_head];
            if (!b->started) {
                b->started  = true;
                v->play_pos = (double)b->play_begin + v->carry_frac;
                v->carry_frac = 0.0;
                if (b->play_end > b->play_begin && v->play_pos >= (double)b->play_end) {
                    v->play_pos = (double)b->play_begin;
                }
                if (v->callback_va >= VM_GUARD_END) {
                    cb_batch_push(post_cbs, CB_VOICE_BUFFER_START, v->callback_va,
                                  b->context_va, v->slot_idx, v->generation);
                }
            }
            if (b->play_end <= b->play_begin || b->samples == NULL) {
                uint32_t ctx_va = b->context_va;
                uint32_t bflags = b->flags;
                free_source_buf_locked(b);
                v->q_head = (v->q_head + 1u) % XA2_MAX_BUFFER_COUNT;
                v->q_count--;
                if (v->callback_va >= VM_GUARD_END) {
                    cb_batch_push(post_cbs, CB_VOICE_BUFFER_END, v->callback_va,
                                  ctx_va, v->slot_idx, v->generation);
                    if (bflags & XA2_END_OF_STREAM) {
                        cb_batch_push(post_cbs, CB_VOICE_STREAM_END, v->callback_va,
                                      0u, v->slot_idx, v->generation);
                    }
                }
                continue;
            }
            break;
        }

        if (v->q_count == 0) {
            v->carry_frac = 0.0;
            break;
        }

        SourceBuf *b = &v->queue[v->q_head];
        uint32_t idx0 = (uint32_t)v->play_pos;
        if (idx0 >= b->total_frames) idx0 = b->total_frames - 1u;
        float frac = (float)(v->play_pos - (double)idx0);
        if (frac < 0.0f) frac = 0.0f;
        else if (frac > 1.0f) frac = 1.0f;

        uint32_t idx1 = idx0 + 1u;
        if (b->loops_remaining > 0 && b->loop_end > b->loop_begin && idx1 >= b->loop_end) {
            idx1 = b->loop_begin;
        } else if (idx1 >= b->play_end) {
            idx1 = idx0;
        }

        const float *s0 = b->samples + (size_t)idx0 * ch;
        const float *s1 = b->samples + (size_t)idx1 * ch;
        float *out = src_scratch + (size_t)f * ch;
        for (uint32_t c = 0; c < ch; c++) {
            out[c] = s0[c] + (s1[c] - s0[c]) * frac;
        }
        rendered_any = true;

        v->play_pos += step;
        samples_consumed += step;

        /* Check loop boundary */
        if (b->loops_remaining > 0 && b->loop_end > b->loop_begin) {
            double loop_len = (double)(b->loop_end - b->loop_begin);
            while (v->play_pos >= (double)b->loop_end) {
                v->play_pos -= loop_len;
                if (b->loops_remaining != XA2_LOOP_INFINITE) {
                    b->loops_remaining--;
                }
                if (v->callback_va >= VM_GUARD_END) {
                    cb_batch_push(post_cbs, CB_VOICE_LOOP_END, v->callback_va,
                                  b->context_va, v->slot_idx, v->generation);
                }
                if (b->loops_remaining == 0u) break;
            }
        }

        /* Check end of play region */
        if (b->loops_remaining == 0u && v->play_pos >= (double)b->play_end) {
            double overflow = v->play_pos - (double)b->play_end;
            uint32_t ctx_va = b->context_va;
            uint32_t bflags = b->flags;
            free_source_buf_locked(b);
            v->q_head = (v->q_head + 1u) % XA2_MAX_BUFFER_COUNT;
            v->q_count--;
            v->play_pos = 0.0;
            v->carry_frac = (v->q_count > 0 && overflow >= 0.0 && overflow < step) ? overflow : 0.0;
            if (v->callback_va >= VM_GUARD_END) {
                cb_batch_push(post_cbs, CB_VOICE_BUFFER_END, v->callback_va,
                              ctx_va, v->slot_idx, v->generation);
                if (bflags & XA2_END_OF_STREAM) {
                    cb_batch_push(post_cbs, CB_VOICE_STREAM_END, v->callback_va,
                                  0u, v->slot_idx, v->generation);
                }
            }
        }
    }

    if (samples_consumed > 0.0) {
        v->samples_played_exact += samples_consumed;
        v->samples_played = (uint64_t)v->samples_played_exact;
    }

    if (rendered_any) {
        mix_voice_to_outputs_locked(v, src_scratch);
    }
}

static void collect_pre_pass_cbs_locked(CbBatch *pre_cbs) {
    drain_flushed_cbs_locked(pre_cbs);

    for (uint32_t i = 0; i < g_xa.engine_cb_count; i++) {
        cb_batch_push(pre_cbs, CB_ENGINE_PASS_START, g_xa.engine_cbs[i], 0u, 0xFFFFFFFFu, 0u);
    }

    for (uint32_t i = 0; i < XA2_MAX_SOURCE_VOICES; i++) {
        VoiceSlot *v = &g_xa.sources[i];
        if (!v->active || !v->started || v->callback_va < VM_GUARD_END) continue;

        /* Bytes required for 1 quantum if voice has no buffered frames ready */
        uint32_t bytes_req = 0u;
        if (v->q_count == 0u) {
            uint32_t frames_10ms = (v->sample_rate + 99u) / 100u;
            uint32_t bps = v->fmt.bits_per_sample ? (v->fmt.bits_per_sample / 8u) : 2u;
            bytes_req = frames_10ms * v->channels * (bps ? bps : 1u);
        }
        cb_batch_push(pre_cbs, CB_VOICE_PASS_START, v->callback_va, bytes_req, v->slot_idx, v->generation);
    }
}

static bool render_quantum_locked(int16_t *out_stereo_pcm, CbBatch *post_cbs) {
    /* Clear mastering & submix accumulators */
    VoiceSlot *master = active_master_locked();
    if (master) {
        memset(master->mix_buf, 0, sizeof(float) * XA2_QUANTUM_FRAMES * master->channels);
    }
    for (uint32_t i = 0; i < XA2_MAX_SUBMIX_VOICES; i++) {
        if (g_xa.submixes[i].active) {
            memset(g_xa.submixes[i].mix_buf, 0,
                   sizeof(float) * XA2_QUANTUM_FRAMES * g_xa.submixes[i].channels);
        }
    }

    /* 1. Render active source voices into sends */
    float src_scratch[XA2_QUANTUM_FRAMES * XA2_MAX_CHANNELS];
    bool any_active_source = false;

    for (uint32_t i = 0; i < XA2_MAX_SOURCE_VOICES; i++) {
        VoiceSlot *v = &g_xa.sources[i];
        if (!v->active || !v->started) continue;
        if (v->q_count > 0) any_active_source = true;
        render_source_voice_locked(v, post_cbs, src_scratch);
        if (v->callback_va >= VM_GUARD_END) {
            cb_batch_push(post_cbs, CB_VOICE_PASS_END, v->callback_va, 0u, v->slot_idx, v->generation);
        }
    }

    /* 2. Collect and sort active submix voices by ProcessingStage ascending */
    VoiceSlot *sorted_sub[XA2_MAX_SUBMIX_VOICES];
    uint32_t n_sub = 0;
    for (uint32_t i = 0; i < XA2_MAX_SUBMIX_VOICES; i++) {
        if (g_xa.submixes[i].active) {
            sorted_sub[n_sub++] = &g_xa.submixes[i];
        }
    }
    for (uint32_t i = 1; i < n_sub; i++) {
        VoiceSlot *key = sorted_sub[i];
        int32_t j = (int32_t)i - 1;
        while (j >= 0 && sorted_sub[j]->processing_stage > key->processing_stage) {
            sorted_sub[j + 1] = sorted_sub[j];
            j--;
        }
        sorted_sub[j + 1] = key;
    }

    /* 3. Render submix voices in ascending ProcessingStage order */
    for (uint32_t i = 0; i < n_sub; i++) {
        mix_voice_to_outputs_locked(sorted_sub[i], sorted_sub[i]->mix_buf);
    }

    /* 4. Finalize mastering voice -> stereo S16 interleaved */
    if (!master) {
        memset(out_stereo_pcm, 0, XA2_QUANTUM_BYTES);
    } else {
        uint32_t mch = master->channels;
        float mvol   = master->volume;
        float vl     = mvol * master->channel_volumes[0];
        float vr     = mvol * ((mch > 1u) ? master->channel_volumes[1] : master->channel_volumes[0]);

        for (uint32_t f = 0; f < XA2_QUANTUM_FRAMES; f++) {
            const float *mp = master->mix_buf + (size_t)f * mch;
            float fl = mp[0] * vl;
            float fr = ((mch > 1u) ? mp[1] : mp[0]) * vr;

            /* If mastering voice was created with >2 channels, fold extras gently into stereo */
            if (mch > 2u) {
                float fc = mp[2] * mvol * master->channel_volumes[2] * 0.70710678f;
                fl += fc;
                fr += fc;
                if (mch >= 6u) {
                    fl += mp[4] * mvol * master->channel_volumes[4] * 0.70710678f;
                    fr += mp[5] * mvol * master->channel_volumes[5] * 0.70710678f;
                }
            }

            fl = soft_clamp(fl);
            fr = soft_clamp(fr);

            int32_t il = (int32_t)(fl * 32767.0f);
            int32_t ir = (int32_t)(fr * 32767.0f);
            if (il > 32767) il = 32767; else if (il < -32768) il = -32768;
            if (ir > 32767) ir = 32767; else if (ir < -32768) ir = -32768;

            out_stereo_pcm[f * 2u + 0u] = (int16_t)il;
            out_stereo_pcm[f * 2u + 1u] = (int16_t)ir;
        }
    }

    /* Engine pass end callbacks */
    for (uint32_t i = 0; i < g_xa.engine_cb_count; i++) {
        cb_batch_push(post_cbs, CB_ENGINE_PASS_END, g_xa.engine_cbs[i], 0u, 0xFFFFFFFFu, 0u);
    }

    return any_active_source;
}

/* ---- SDL2 audio output management ---- */
static void ensure_sdl_audio_open(void) {
    if (g_xa.sdl_attempted) return;
    g_xa.sdl_attempted = true;

    if ((SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
            VM_LOG("[xaudio2] SDL_InitSubSystem(AUDIO) failed: %s", SDL_GetError());
            return;
        }
    }

    SDL_AudioSpec desired;
    SDL_AudioSpec obtained;
    memset(&desired, 0, sizeof(desired));
    memset(&obtained, 0, sizeof(obtained));

    desired.freq     = (int)XA2_SAMPLE_RATE;
    desired.format   = AUDIO_S16SYS;
    desired.channels = (Uint8)XA2_OUTPUT_CHANNELS;
    desired.samples  = 512;
    desired.callback = NULL; /* Push mode via SDL_QueueAudio */

    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(NULL, 0, &desired, &obtained, 0);
    if (dev == 0) {
        VM_LOG("[xaudio2] SDL_OpenAudioDevice failed: %s", SDL_GetError());
        return;
    }

    g_xa.sdl_dev = dev;
    SDL_PauseAudioDevice(dev, g_xa.paused ? 1 : 0);
    VM_LOG("[xaudio2] SDL2 audio opened (dev=%u, %d Hz, %d ch, samples=%u, driver=%s)",
           (unsigned)dev, obtained.freq, (int)obtained.channels, (unsigned)obtained.samples,
           SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "unknown");
}

/* ---- Dedicated mixer thread ---- */
static void *xaudio_mixer_thread_main(void *arg) {
    (void)arg;
    vm_apply_worker_affinity(0);

    X86Ctx *cb_ctx = vm_ctx_alloc();
    if (cb_ctx) {
        vm_ctx_init_thread(cb_ctx);
    }

    ensure_sdl_audio_open();

    CbBatch pre_cbs  = { NULL, 0, 0 };
    CbBatch post_cbs = { NULL, 0, 0 };
    int16_t pcm_buf[XA2_QUANTUM_FRAMES * XA2_OUTPUT_CHANNELS];

    int64_t next_tick_ns = mono_now_ns();
    int64_t last_loop_ns = next_tick_ns;
    bool    was_paused   = false;

    for (;;) {
        pthread_mutex_lock(&g_xa.lock);
        if (g_xa.thread_stop) {
            pthread_mutex_unlock(&g_xa.lock);
            break;
        }
        bool paused  = g_xa.paused;
        bool running = g_xa.engine_running;
        SDL_AudioDeviceID dev = g_xa.sdl_dev;

        if (paused) {
            pthread_mutex_unlock(&g_xa.lock);
            if (!was_paused) {
                was_paused = true;
                if (dev != 0) SDL_PauseAudioDevice(dev, 1);
            }
            pthread_mutex_lock(&g_xa.lock);
            while (g_xa.paused && !g_xa.thread_stop) {
                pthread_cond_wait(&g_xa.cond, &g_xa.lock);
            }
            pthread_mutex_unlock(&g_xa.lock);
            continue;
        }
        pthread_mutex_unlock(&g_xa.lock);

        if (was_paused) {
            was_paused   = false;
            next_tick_ns = mono_now_ns();
            last_loop_ns = next_tick_ns;
            if (dev != 0) SDL_PauseAudioDevice(dev, 0);
        }

        int64_t now_ns = mono_now_ns();
        /* Stall recovery: snap next_tick if more than 50 ms behind wall clock */
        if (now_ns - next_tick_ns > XA2_STALL_SNAP_NS) {
            next_tick_ns = now_ns;
        }

        if (running) {
            int quanta = 1;
            if (dev != 0) {
                uint32_t queued = SDL_GetQueuedAudioSize(dev);
                if (queued >= XA2_TARGET_QUEUE_BYTES) {
                    quanta = 0;
                } else if (queued < XA2_LOW_WATER_BYTES) {
                    quanta = 2;
                } else {
                    quanta = 1;
                }
            }

            if (quanta == 0) {
                /* Still drain any flushed OnBufferEnd callbacks promptly */
                pre_cbs.count = 0;
                pthread_mutex_lock(&g_xa.lock);
                drain_flushed_cbs_locked(&pre_cbs);
                pthread_mutex_unlock(&g_xa.lock);
                dispatch_callbacks(cb_ctx, &pre_cbs);
            }

            for (int q = 0; q < quanta; q++) {
                if (q > 0 && dev != 0 && SDL_GetQueuedAudioSize(dev) >= XA2_TARGET_QUEUE_BYTES) {
                    break;
                }

                int64_t q_start_ns = mono_now_ns();

                /* Phase 1: pre-pass callbacks outside lock */
                pre_cbs.count = 0;
                pthread_mutex_lock(&g_xa.lock);
                collect_pre_pass_cbs_locked(&pre_cbs);
                pthread_mutex_unlock(&g_xa.lock);
                dispatch_callbacks(cb_ctx, &pre_cbs);

                /* Phase 2: render 480-frame quantum under lock */
                post_cbs.count = 0;
                pthread_mutex_lock(&g_xa.lock);
                bool had_audio = render_quantum_locked(pcm_buf, &post_cbs);
                int64_t q_end_ns = mono_now_ns();
                int64_t dur_ns   = q_end_ns - q_start_ns;
                if (dur_ns < 0) dur_ns = 0;
                uint32_t dur_us  = (uint32_t)(dur_ns / 1000LL);
                g_xa.audio_ns_accum += (uint64_t)dur_ns;
                g_xa.total_ns_accum += (uint64_t)(q_end_ns - last_loop_ns > 0 ? q_end_ns - last_loop_ns : 0);
                last_loop_ns = q_end_ns;
                if (!g_xa.has_quantum_stats || dur_us < g_xa.min_quantum_us) {
                    g_xa.min_quantum_us    = dur_us;
                    g_xa.has_quantum_stats = true;
                }
                if (dur_us > g_xa.max_quantum_us) g_xa.max_quantum_us = dur_us;
                if (had_audio && dev != 0 && SDL_GetQueuedAudioSize(dev) == 0u) {
                    g_xa.glitches++;
                }
                pthread_mutex_unlock(&g_xa.lock);

                /* Phase 3: push mixed PCM to SDL2 outside lock */
                if (dev != 0) {
                    SDL_QueueAudio(dev, pcm_buf, XA2_QUANTUM_BYTES);
                }

                /* Phase 4: post-pass callbacks outside lock */
                dispatch_callbacks(cb_ctx, &post_cbs);
            }
        } else {
            /* Engine stopped: still deliver any flushed callbacks */
            pre_cbs.count = 0;
            pthread_mutex_lock(&g_xa.lock);
            drain_flushed_cbs_locked(&pre_cbs);
            pthread_mutex_unlock(&g_xa.lock);
            dispatch_callbacks(cb_ctx, &pre_cbs);
        }

        /* Advance steady 10 ms monotonic schedule */
        next_tick_ns += XA2_QUANTUM_NS;
        int64_t sleep_ns = next_tick_ns - mono_now_ns();
        if (sleep_ns > 0) {
            struct timespec abs_ts = ns_to_ts(next_tick_ns);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &abs_ts, NULL) == EINTR) {
                /* retry until target tick */
            }
        }
    }

    free(pre_cbs.items);
    free(post_cbs.items);
    if (cb_ctx) {
        vm_ctx_release_thread(cb_ctx);
    }
    return NULL;
}

static void start_mixer_thread_locked(void) {
    if (g_xa.thread_started) return;
    g_xa.thread_stop = false;
    if (pthread_create(&g_xa.mixer_thread, NULL, xaudio_mixer_thread_main, NULL) == 0) {
        g_xa.thread_started = true;
    } else {
        VM_LOG("[xaudio2] pthread_create for mixer thread failed");
    }
}

/* ============================================================================
 * IXAudio2Voice COM methods (slots 0..18 — NO IUnknown!)
 * ============================================================================ */

/* 0: void GetVoiceDetails(this, pVoiceDetails) */
static void xa_voice_GetVoiceDetails(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t det_va  = vm_arg(ctx, 1);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    if (v && det_va >= VM_GUARD_END) {
        vm_w32(det_va + 0u, v->creation_flags);
        vm_w32(det_va + 4u, v->channels);
        vm_w32(det_va + 8u, v->sample_rate);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, 0u, 2u);
}

/* 1: HRESULT SetOutputVoices(this, pSendList) */
static void xa_voice_SetOutputVoices(X86Ctx *ctx) {
    uint32_t this_va  = vm_arg(ctx, 0);
    uint32_t sends_va = vm_arg(ctx, 1);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = v ? set_output_voices_locked(v, sends_va) : XA2_E_INVALID_CALL;
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 2u);
}

/* 2: HRESULT SetEffectChain(this, pEffectChain) */
static void xa_voice_SetEffectChain(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_S_OK, 2u);
}

/* 3: HRESULT EnableEffect(this, EffectIndex, OperationSet) */
static void xa_voice_EnableEffect(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_S_OK, 3u);
}

/* 4: HRESULT DisableEffect(this, EffectIndex, OperationSet) */
static void xa_voice_DisableEffect(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_S_OK, 3u);
}

/* 5: void GetEffectState(this, EffectIndex, pEnabled) */
static void xa_voice_GetEffectState(X86Ctx *ctx) {
    uint32_t en_va = vm_arg(ctx, 2);
    if (en_va >= VM_GUARD_END) vm_w32(en_va, 0u);
    vm_ret_stdcall(ctx, 0u, 3u);
}

/* 6: HRESULT SetEffectParameters(this, EffectIndex, pParams, ParamBytes, OpSet) */
static void xa_voice_SetEffectParameters(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_S_OK, 5u);
}

/* 7: HRESULT GetEffectParameters(this, EffectIndex, pParams, ParamBytes) */
static void xa_voice_GetEffectParameters(X86Ctx *ctx) {
    uint32_t params_va = vm_arg(ctx, 2);
    uint32_t size      = vm_arg(ctx, 3);
    if (params_va >= VM_GUARD_END && size > 0) {
        memset(vm_ptr(params_va), 0, size);
    }
    vm_ret_stdcall(ctx, W32_S_OK, 4u);
}

/* 8: HRESULT SetFilterParameters(this, pParameters, OperationSet) */
static void xa_voice_SetFilterParameters(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t p_va    = vm_arg(ctx, 1);
    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    if (v && p_va >= VM_GUARD_END) {
        v->filter_type       = vm_r32(p_va + 0u);
        v->filter_freq       = vm_rf32(p_va + 4u);
        v->filter_one_over_q = vm_rf32(p_va + 8u);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, W32_S_OK, 3u);
}

/* 9: void GetFilterParameters(this, pParameters) */
static void xa_voice_GetFilterParameters(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t p_va    = vm_arg(ctx, 1);
    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    if (p_va >= VM_GUARD_END) {
        vm_w32(p_va + 0u, v ? v->filter_type : 0u);
        vm_wf32(p_va + 4u, v ? v->filter_freq : 1.0f);
        vm_wf32(p_va + 8u, v ? v->filter_one_over_q : 1.0f);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, 0u, 2u);
}

/* 10: HRESULT SetOutputFilterParameters(this, pDestVoice, pParams, OperationSet) */
static void xa_voice_SetOutputFilterParameters(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, W32_S_OK, 4u);
}

/* 11: void GetOutputFilterParameters(this, pDestVoice, pParams) */
static void xa_voice_GetOutputFilterParameters(X86Ctx *ctx) {
    uint32_t p_va = vm_arg(ctx, 2);
    if (p_va >= VM_GUARD_END) {
        vm_w32(p_va + 0u, 0u);
        vm_wf32(p_va + 4u, 1.0f);
        vm_wf32(p_va + 8u, 1.0f);
    }
    vm_ret_stdcall(ctx, 0u, 3u);
}

/* 12: HRESULT SetVolume(this, Volume [float], OperationSet) */
static void xa_voice_SetVolume(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    float    vol     = vm_argf(ctx, 1);
    uint32_t op_set  = vm_arg(ctx, 2);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = W32_S_OK;
    if (!v) {
        hr = XA2_E_INVALID_CALL;
    } else if (op_set == XA2_COMMIT_NOW) {
        apply_set_volume_locked(v, vol);
    } else {
        DeferredOp op;
        memset(&op, 0, sizeof(op));
        op.op_set     = op_set;
        op.op_type    = DOP_SET_VOLUME;
        op.voice_kind = v->kind;
        op.voice_idx  = v->slot_idx;
        op.voice_gen  = v->generation;
        op.fval       = vol;
        queue_deferred_op_locked(&op);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 3u);
}

/* 13: void GetVolume(this, pVolume) */
static void xa_voice_GetVolume(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t out_va  = vm_arg(ctx, 1);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    if (out_va >= VM_GUARD_END) {
        vm_wf32(out_va, v ? v->volume : 1.0f);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, 0u, 2u);
}

/* 14: HRESULT SetChannelVolumes(this, Channels, pVolumes, OperationSet) */
static void xa_voice_SetChannelVolumes(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t ch      = vm_arg(ctx, 1);
    uint32_t vols_va = vm_arg(ctx, 2);
    uint32_t op_set  = vm_arg(ctx, 3);

    if (vols_va < VM_GUARD_END || ch == 0 || ch > XA2_MAX_CHANNELS) {
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 4u);
        return;
    }
    float tmp[XA2_MAX_CHANNELS];
    for (uint32_t i = 0; i < ch; i++) {
        tmp[i] = vm_rf32(vols_va + i * 4u);
    }

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = W32_S_OK;
    if (!v) {
        hr = XA2_E_INVALID_CALL;
    } else if (op_set == XA2_COMMIT_NOW) {
        apply_set_channel_volumes_locked(v, ch, tmp);
    } else {
        DeferredOp op;
        memset(&op, 0, sizeof(op));
        op.op_set     = op_set;
        op.op_type    = DOP_SET_CHANNEL_VOLUMES;
        op.voice_kind = v->kind;
        op.voice_idx  = v->slot_idx;
        op.voice_gen  = v->generation;
        op.uval       = ch;
        memcpy(op.arr, tmp, ch * sizeof(float));
        queue_deferred_op_locked(&op);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 4u);
}

/* 15: void GetChannelVolumes(this, Channels, pVolumes) */
static void xa_voice_GetChannelVolumes(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t ch      = vm_arg(ctx, 1);
    uint32_t vols_va = vm_arg(ctx, 2);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    if (v && vols_va >= VM_GUARD_END) {
        uint32_t n = (ch < XA2_MAX_CHANNELS) ? ch : XA2_MAX_CHANNELS;
        for (uint32_t i = 0; i < n; i++) {
            vm_wf32(vols_va + i * 4u, v->channel_volumes[i]);
        }
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, 0u, 3u);
}

/* 16: HRESULT SetOutputMatrix(this, pDestVoice, SrcCh, DstCh, pLevelMatrix, OperationSet) */
static void xa_voice_SetOutputMatrix(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t dest_va = vm_arg(ctx, 1);
    uint32_t src_ch  = vm_arg(ctx, 2);
    uint32_t dst_ch  = vm_arg(ctx, 3);
    uint32_t mat_va  = vm_arg(ctx, 4);
    uint32_t op_set  = vm_arg(ctx, 5);

    if (mat_va < VM_GUARD_END || src_ch == 0 || dst_ch == 0 ||
        src_ch > XA2_MAX_CHANNELS || dst_ch > XA2_MAX_CHANNELS) {
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 6u);
        return;
    }

    float tmp[XA2_MAX_CHANNELS * XA2_MAX_CHANNELS];
    uint32_t total = src_ch * dst_ch;
    for (uint32_t i = 0; i < total; i++) {
        tmp[i] = vm_rf32(mat_va + i * 4u);
    }

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = W32_S_OK;
    if (!v || v->kind == VK_MASTER) {
        hr = XA2_E_INVALID_CALL;
    } else if (op_set == XA2_COMMIT_NOW) {
        apply_set_output_matrix_locked(v, dest_va, src_ch, dst_ch, tmp);
    } else {
        DeferredOp op;
        memset(&op, 0, sizeof(op));
        op.op_set     = op_set;
        op.op_type    = DOP_SET_OUTPUT_MATRIX;
        op.voice_kind = v->kind;
        op.voice_idx  = v->slot_idx;
        op.voice_gen  = v->generation;
        op.dest_va    = dest_va;
        op.src_ch     = src_ch;
        op.dst_ch     = dst_ch;
        memcpy(op.arr, tmp, total * sizeof(float));
        queue_deferred_op_locked(&op);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 6u);
}

/* 17: void GetOutputMatrix(this, pDestVoice, SrcCh, DstCh, pLevelMatrix) */
static void xa_voice_GetOutputMatrix(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t dest_va = vm_arg(ctx, 1);
    uint32_t src_ch  = vm_arg(ctx, 2);
    uint32_t dst_ch  = vm_arg(ctx, 3);
    uint32_t mat_va  = vm_arg(ctx, 4);

    if (mat_va >= VM_GUARD_END && src_ch > 0 && dst_ch > 0 &&
        src_ch <= XA2_MAX_CHANNELS && dst_ch <= XA2_MAX_CHANNELS) {
        pthread_mutex_lock(&g_xa.lock);
        VoiceSlot *v = voice_from_va_locked(this_va);
        VoiceSend *s = v ? find_send_for_matrix_locked(v, dest_va) : NULL;
        uint32_t total = src_ch * dst_ch;
        if (s && s->src_ch == src_ch && s->dst_ch == dst_ch) {
            for (uint32_t i = 0; i < total; i++) {
                vm_wf32(mat_va + i * 4u, s->matrix[i]);
            }
        } else {
            float def_mat[XA2_MAX_CHANNELS * XA2_MAX_CHANNELS];
            init_default_matrix(def_mat, src_ch, dst_ch);
            for (uint32_t i = 0; i < total; i++) {
                vm_wf32(mat_va + i * 4u, def_mat[i]);
            }
        }
        pthread_mutex_unlock(&g_xa.lock);
    }
    vm_ret_stdcall(ctx, 0u, 5u);
}

/* 18: void DestroyVoice(this) — recycle slot & guest COM VA */
static void xa_voice_DestroyVoice(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    if (v) {
        if (v->kind == VK_SOURCE) {
            while (v->q_count > 0) {
                free_source_buf_locked(&v->queue[v->q_head]);
                v->q_head = (v->q_head + 1u) % XA2_MAX_BUFFER_COUNT;
                v->q_count--;
            }
        } else if (v->kind == VK_SUBMIX) {
            /* Scrub any stale sends targeting this submix voice */
            for (uint32_t i = 0; i < XA2_MAX_SOURCE_VOICES; i++) {
                VoiceSlot *sv = &g_xa.sources[i];
                if (!sv->active) continue;
                for (uint32_t s = 0; s < sv->num_sends; s++) {
                    if (sv->sends[s].dest_va == v->com_va) {
                        sv->sends[s].dest_va = 0u;
                        sv->sends[s].dest_gen = 0u;
                    }
                }
            }
            for (uint32_t i = 0; i < XA2_MAX_SUBMIX_VOICES; i++) {
                VoiceSlot *mv = &g_xa.submixes[i];
                if (!mv->active || mv == v) continue;
                for (uint32_t s = 0; s < mv->num_sends; s++) {
                    if (mv->sends[s].dest_va == v->com_va) {
                        mv->sends[s].dest_va = 0u;
                        mv->sends[s].dest_gen = 0u;
                    }
                }
            }
        } else if (v->kind == VK_MASTER && g_xa.has_active_master &&
                   g_xa.active_master_idx == v->slot_idx) {
            g_xa.has_active_master = false;
            g_xa.active_master_idx = 0u;
        }
        v->active      = false;
        v->started     = false;
        v->callback_va = 0u;
        v->num_sends   = 0u;
        v->generation++;
        /* Preserve v->com_va so next Create*Voice reuses the exact guest COM proxy VA */
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, 0u, 1u);
}

/* ============================================================================
 * IXAudio2SourceVoice COM methods (slots 19..28)
 * ============================================================================ */

/* 19: HRESULT Start(this, Flags, OperationSet) */
static void xa_src_Start(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t flags   = vm_arg(ctx, 1);
    uint32_t op_set  = vm_arg(ctx, 2);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = W32_S_OK;
    if (!v || v->kind != VK_SOURCE) {
        hr = XA2_E_INVALID_CALL;
    } else if (op_set == XA2_COMMIT_NOW) {
        apply_start_locked(v);
    } else {
        DeferredOp op;
        memset(&op, 0, sizeof(op));
        op.op_set     = op_set;
        op.op_type    = DOP_START;
        op.voice_kind = v->kind;
        op.voice_idx  = v->slot_idx;
        op.voice_gen  = v->generation;
        op.uval       = flags;
        queue_deferred_op_locked(&op);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 3u);
}

/* 20: HRESULT Stop(this, Flags, OperationSet) */
static void xa_src_Stop(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t flags   = vm_arg(ctx, 1);
    uint32_t op_set  = vm_arg(ctx, 2);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = W32_S_OK;
    if (!v || v->kind != VK_SOURCE) {
        hr = XA2_E_INVALID_CALL;
    } else if (op_set == XA2_COMMIT_NOW) {
        apply_stop_locked(v);
    } else {
        DeferredOp op;
        memset(&op, 0, sizeof(op));
        op.op_set     = op_set;
        op.op_type    = DOP_STOP;
        op.voice_kind = v->kind;
        op.voice_idx  = v->slot_idx;
        op.voice_gen  = v->generation;
        op.uval       = flags;
        queue_deferred_op_locked(&op);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 3u);
}

/* 21: HRESULT SubmitSourceBuffer(this, pBuffer, pBufferWMA) */
static void xa_src_SubmitSourceBuffer(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t buf_va  = vm_arg(ctx, 1);
    /* arg 2: pBufferWMA (unused for PCM/IEEE_FLOAT/MS-ADPCM) */

    if (buf_va < VM_GUARD_END) {
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 3u);
        return;
    }

    /* Parse 36-byte XAUDIO2_BUFFER */
    uint32_t flags       = vm_r32(buf_va + 0u);
    uint32_t audio_bytes = vm_r32(buf_va + 4u);
    uint32_t data_va     = vm_r32(buf_va + 8u);
    uint32_t play_begin  = vm_r32(buf_va + 12u);
    uint32_t play_length = vm_r32(buf_va + 16u);
    uint32_t loop_begin  = vm_r32(buf_va + 20u);
    uint32_t loop_length = vm_r32(buf_va + 24u);
    uint32_t loop_count  = vm_r32(buf_va + 28u);
    uint32_t context_va  = vm_r32(buf_va + 32u);

    /* Snapshot format & check space under lock, decode outside lock */
    SourceFormat fmt;
    uint32_t     voice_idx = 0;
    uint32_t     voice_gen = 0;

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    if (!v || v->kind != VK_SOURCE || v->q_count >= XA2_MAX_BUFFER_COUNT) {
        pthread_mutex_unlock(&g_xa.lock);
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 3u);
        return;
    }
    fmt       = v->fmt;
    voice_idx = v->slot_idx;
    voice_gen = v->generation;
    pthread_mutex_unlock(&g_xa.lock);

    float   *decoded_samples = NULL;
    uint32_t total_frames    = 0;
    uint32_t alloc_bytes     = 0;

    if (!decode_audio_buffer(&fmt, data_va, audio_bytes, &decoded_samples, &total_frames, &alloc_bytes)) {
        vm_ret_stdcall(ctx, W32_E_OUTOFMEMORY, 3u);
        return;
    }

    /* Normalize play & loop ranges */
    uint32_t p_beg = (play_begin <= total_frames) ? play_begin : total_frames;
    uint32_t p_end = (play_length == 0u) ? total_frames : (p_beg + play_length);
    if (p_end > total_frames) p_end = total_frames;

    uint32_t l_beg = 0u;
    uint32_t l_end = 0u;
    uint32_t l_cnt = loop_count;
    if (l_cnt > 0u && p_end > p_beg) {
        if (loop_length == 0u) {
            l_beg = (loop_begin >= p_beg && loop_begin < p_end) ? loop_begin : p_beg;
            l_end = p_end;
        } else {
            l_beg = (loop_begin < total_frames) ? loop_begin : p_beg;
            l_end = l_beg + loop_length;
            if (l_end > total_frames) l_end = total_frames;
            if (l_end <= l_beg || l_end <= p_beg) l_cnt = 0u;
        }
    } else {
        l_cnt = 0u;
    }

    pthread_mutex_lock(&g_xa.lock);
    v = voice_by_id_locked(VK_SOURCE, voice_idx, voice_gen);
    if (!v || v->q_count >= XA2_MAX_BUFFER_COUNT) {
        pthread_mutex_unlock(&g_xa.lock);
        free(decoded_samples);
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 3u);
        return;
    }

    uint32_t tail = (v->q_head + v->q_count) % XA2_MAX_BUFFER_COUNT;
    SourceBuf *sb = &v->queue[tail];
    sb->samples         = decoded_samples;
    sb->alloc_bytes     = alloc_bytes;
    sb->total_frames    = total_frames;
    sb->flags           = flags;
    sb->play_begin      = p_beg;
    sb->play_end        = p_end;
    sb->loop_begin      = l_beg;
    sb->loop_end        = l_end;
    sb->loops_remaining = l_cnt;
    sb->context_va      = context_va;
    sb->started         = false;
    v->q_count++;
    g_xa.mem_usage_bytes += alloc_bytes;
    pthread_mutex_unlock(&g_xa.lock);

    vm_ret_stdcall(ctx, W32_S_OK, 3u);
}

/* 22: HRESULT FlushSourceBuffers(this) — instant-pop + enqueue OnBufferEnd */
static void xa_src_FlushSourceBuffers(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = W32_S_OK;
    if (!v || v->kind != VK_SOURCE) {
        hr = XA2_E_INVALID_CALL;
    } else {
        while (v->q_count > 0) {
            SourceBuf *sb = &v->queue[v->q_head];
            uint32_t ctx_va = sb->context_va;
            free_source_buf_locked(sb);
            v->q_head = (v->q_head + 1u) % XA2_MAX_BUFFER_COUNT;
            v->q_count--;
            if (v->callback_va >= VM_GUARD_END) {
                push_flushed_cb_locked(CB_VOICE_BUFFER_END, v->callback_va,
                                       ctx_va, v->slot_idx, v->generation);
            }
        }
        v->play_pos   = 0.0;
        v->carry_frac = 0.0;
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 1u);
}

/* 23: HRESULT Discontinuity(this) */
static void xa_src_Discontinuity(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = W32_S_OK;
    if (!v || v->kind != VK_SOURCE) {
        hr = XA2_E_INVALID_CALL;
    } else if (v->q_count > 0) {
        uint32_t last = (v->q_head + v->q_count - 1u) % XA2_MAX_BUFFER_COUNT;
        v->queue[last].flags |= XA2_END_OF_STREAM;
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 1u);
}

/* 24: HRESULT ExitLoop(this, OperationSet) */
static void xa_src_ExitLoop(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t op_set  = vm_arg(ctx, 1);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = W32_S_OK;
    if (!v || v->kind != VK_SOURCE) {
        hr = XA2_E_INVALID_CALL;
    } else if (op_set == XA2_COMMIT_NOW) {
        apply_exit_loop_locked(v);
    } else {
        DeferredOp op;
        memset(&op, 0, sizeof(op));
        op.op_set     = op_set;
        op.op_type    = DOP_EXIT_LOOP;
        op.voice_kind = v->kind;
        op.voice_idx  = v->slot_idx;
        op.voice_gen  = v->generation;
        queue_deferred_op_locked(&op);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 2u);
}

/* 25: void GetState(this, pVoiceState) — 2.7 layout: pCurrentBufferContext(4), BuffersQueued(4), SamplesPlayed(8) */
static void xa_src_GetState(X86Ctx *ctx) {
    uint32_t this_va  = vm_arg(ctx, 0);
    uint32_t state_va = vm_arg(ctx, 1);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    if (state_va >= VM_GUARD_END) {
        if (v && v->kind == VK_SOURCE) {
            uint32_t cur_ctx = (v->q_count > 0) ? v->queue[v->q_head].context_va : 0u;
            vm_w32(state_va + 0u, cur_ctx);
            vm_w32(state_va + 4u, v->q_count);
            vm_w64(state_va + 8u, v->samples_played);
        } else {
            vm_w32(state_va + 0u, 0u);
            vm_w32(state_va + 4u, 0u);
            vm_w64(state_va + 8u, 0ULL);
        }
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, 0u, 2u);
}

/* 26: HRESULT SetFrequencyRatio(this, Ratio [float], OperationSet) */
static void xa_src_SetFrequencyRatio(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    float    ratio   = vm_argf(ctx, 1);
    uint32_t op_set  = vm_arg(ctx, 2);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = W32_S_OK;
    if (!v || v->kind != VK_SOURCE) {
        hr = XA2_E_INVALID_CALL;
    } else if (op_set == XA2_COMMIT_NOW) {
        apply_set_freq_ratio_locked(v, ratio);
    } else {
        DeferredOp op;
        memset(&op, 0, sizeof(op));
        op.op_set     = op_set;
        op.op_type    = DOP_SET_FREQ_RATIO;
        op.voice_kind = v->kind;
        op.voice_idx  = v->slot_idx;
        op.voice_gen  = v->generation;
        op.fval       = ratio;
        queue_deferred_op_locked(&op);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 3u);
}

/* 27: void GetFrequencyRatio(this, pRatio) */
static void xa_src_GetFrequencyRatio(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t out_va  = vm_arg(ctx, 1);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    if (out_va >= VM_GUARD_END) {
        vm_wf32(out_va, (v && v->kind == VK_SOURCE) ? v->freq_ratio : 1.0f);
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, 0u, 2u);
}

/* 28: HRESULT SetSourceSampleRate(this, NewSourceSampleRate) */
static void xa_src_SetSourceSampleRate(X86Ctx *ctx) {
    uint32_t this_va  = vm_arg(ctx, 0);
    uint32_t new_rate = vm_arg(ctx, 1);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = voice_from_va_locked(this_va);
    uint32_t hr = W32_S_OK;
    if (!v || v->kind != VK_SOURCE || new_rate == 0u) {
        hr = XA2_E_INVALID_CALL;
    } else {
        v->sample_rate     = new_rate;
        v->fmt.sample_rate = new_rate;
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, hr, 2u);
}

/* ============================================================================
 * Voice slot allocation / recycling helper (call with g_xa.lock held)
 * ============================================================================ */
static VoiceSlot *alloc_voice_slot_locked(VoiceSlot *pool, uint32_t cap,
                                          uint32_t kind, uint32_t vtbl_va) {
    for (uint32_t i = 0; i < cap; i++) {
        if (!pool[i].active) {
            VoiceSlot *v = &pool[i];
            uint32_t saved_va  = v->com_va;
            uint32_t saved_gen = v->generation + 1u;
            memset(v, 0, sizeof(*v));
            v->active     = true;
            v->generation = saved_gen;
            v->kind       = kind;
            v->slot_idx   = i;
            v->volume     = 1.0f;
            v->freq_ratio = 1.0f;
            v->max_freq_ratio    = XA2_DEFAULT_FREQ_RATIO;
            v->filter_type       = 0u;
            v->filter_freq       = 1.0f;
            v->filter_one_over_q = 1.0f;
            for (uint32_t c = 0; c < XA2_MAX_CHANNELS; c++) {
                v->channel_volumes[c] = 1.0f;
            }
            if (saved_va == 0u) {
                saved_va = com_alloc_object(vtbl_va, 8u);
                if (!saved_va) {
                    v->active = false;
                    return NULL;
                }
                vm_w32(saved_va + 4u, kind);
                vm_w32(saved_va + 8u, i);
            }
            v->com_va = saved_va;
            return v;
        }
    }
    return NULL;
}

/* ============================================================================
 * IXAudio2 COM methods (slots 0..15, inherits IUnknown)
 * ============================================================================ */

/* 0: HRESULT QueryInterface(this, riid, ppv) */
static void xa2_QueryInterface(X86Ctx *ctx) {
    uint32_t this_va = vm_arg(ctx, 0);
    uint32_t ppv_va  = vm_arg(ctx, 2);
    if (ppv_va < VM_GUARD_END) {
        vm_ret_stdcall(ctx, W32_E_POINTER, 3u);
        return;
    }
    pthread_mutex_lock(&g_xa.lock);
    g_xa.ref_count++;
    pthread_mutex_unlock(&g_xa.lock);
    vm_w32(ppv_va, this_va);
    vm_ret_stdcall(ctx, W32_S_OK, 3u);
}

/* 1: ULONG AddRef(this) */
static void xa2_AddRef(X86Ctx *ctx) {
    pthread_mutex_lock(&g_xa.lock);
    int32_t rc = ++g_xa.ref_count;
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, (uint32_t)rc, 1u);
}

/* 2: ULONG Release(this) */
static void xa2_Release(X86Ctx *ctx) {
    pthread_mutex_lock(&g_xa.lock);
    int32_t rc = (g_xa.ref_count > 0) ? --g_xa.ref_count : 0;
    if (rc == 0) {
        g_xa.engine_running = false;
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, (uint32_t)rc, 1u);
}

/* 3: HRESULT GetDeviceCount(this, pCount) */
static void xa2_GetDeviceCount(X86Ctx *ctx) {
    uint32_t count_va = vm_arg(ctx, 1);
    if (count_va < VM_GUARD_END) {
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 2u);
        return;
    }
    vm_w32(count_va, 1u);
    vm_ret_stdcall(ctx, W32_S_OK, 2u);
}

/* 4: HRESULT GetDeviceDetails(this, Index, pDeviceDetails) */
static void xa2_GetDeviceDetails(X86Ctx *ctx) {
    uint32_t index  = vm_arg(ctx, 1);
    uint32_t det_va = vm_arg(ctx, 2);
    if (index != 0u || det_va < VM_GUARD_END) {
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 3u);
        return;
    }

    /* XAUDIO2_DEVICE_DETAILS (1068 bytes):
     * +0:    WCHAR DeviceID[256]     (512 bytes)
     * +512:  WCHAR DisplayName[256]  (512 bytes)
     * +1024: UINT32 Role             (4 bytes)
     * +1028: WAVEFORMATEXTENSIBLE    (40 bytes)
     */
    memset(vm_ptr(det_va), 0, 1068u);
    w32_write_wstr(det_va + 0u,   256u, "SDL2_AAUDIO_DEFAULT");
    w32_write_wstr(det_va + 512u, 256u, "SDL2 AAudio Output");
    vm_w32(det_va + 1024u, XA2_GLOBAL_DEFAULT_DEVICE);

    uint32_t fmt = det_va + 1028u;
    vm_w16(fmt + 0u,  WAVE_FMT_EXTENSIBLE);
    vm_w16(fmt + 2u,  (uint16_t)XA2_OUTPUT_CHANNELS);
    vm_w32(fmt + 4u,  XA2_SAMPLE_RATE);
    vm_w32(fmt + 8u,  XA2_SAMPLE_RATE * XA2_OUTPUT_CHANNELS * 2u);
    vm_w16(fmt + 12u, (uint16_t)(XA2_OUTPUT_CHANNELS * 2u));
    vm_w16(fmt + 14u, 16u);
    vm_w16(fmt + 16u, 22u);
    vm_w16(fmt + 18u, 16u);         /* wValidBitsPerSample */
    vm_w32(fmt + 20u, 0x00000003u); /* SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT */
    /* KSDATAFORMAT_SUBTYPE_PCM: 00000001-0000-0010-8000-00aa00389b71 */
    static const uint8_t k_pcm_guid[16] = {
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
        0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
    };
    memcpy(vm_ptr(fmt + 24u), k_pcm_guid, sizeof(k_pcm_guid));

    vm_ret_stdcall(ctx, W32_S_OK, 3u);
}

/* 5: HRESULT Initialize(this, Flags, XAudio2Processor) */
static void xa2_Initialize(X86Ctx *ctx) {
    pthread_mutex_lock(&g_xa.lock);
    g_xa.engine_running = true;
    start_mixer_thread_locked();
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, W32_S_OK, 3u);
}

/* 6: HRESULT RegisterForCallbacks(this, pCallback) */
static void xa2_RegisterForCallbacks(X86Ctx *ctx) {
    uint32_t cb_va = vm_arg(ctx, 1);
    if (cb_va < VM_GUARD_END) {
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 2u);
        return;
    }
    pthread_mutex_lock(&g_xa.lock);
    bool exists = false;
    for (uint32_t i = 0; i < g_xa.engine_cb_count; i++) {
        if (g_xa.engine_cbs[i] == cb_va) {
            exists = true;
            break;
        }
    }
    if (!exists && g_xa.engine_cb_count < XA2_MAX_ENGINE_CBS) {
        g_xa.engine_cbs[g_xa.engine_cb_count++] = cb_va;
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, W32_S_OK, 2u);
}

/* 7: void UnregisterForCallbacks(this, pCallback) */
static void xa2_UnregisterForCallbacks(X86Ctx *ctx) {
    uint32_t cb_va = vm_arg(ctx, 1);
    pthread_mutex_lock(&g_xa.lock);
    for (uint32_t i = 0; i < g_xa.engine_cb_count; i++) {
        if (g_xa.engine_cbs[i] == cb_va) {
            g_xa.engine_cbs[i] = g_xa.engine_cbs[--g_xa.engine_cb_count];
            break;
        }
    }
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, 0u, 2u);
}

/* 8: HRESULT CreateSourceVoice(this, ppSourceVoice, pSourceFormat, Flags, MaxFrequencyRatio,
 *                              pCallback, pSendList, pEffectChain) */
static void xa2_CreateSourceVoice(X86Ctx *ctx) {
    uint32_t pp_va       = vm_arg(ctx, 1);
    uint32_t fmt_va      = vm_arg(ctx, 2);
    uint32_t flags       = vm_arg(ctx, 3);
    float    max_ratio   = vm_argf(ctx, 4);
    uint32_t cb_va       = vm_arg(ctx, 5);
    uint32_t sends_va    = vm_arg(ctx, 6);
    /* arg 7: pEffectChain */

    if (pp_va < VM_GUARD_END) {
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 8u);
        return;
    }
    vm_w32(pp_va, 0u);

    SourceFormat fmt;
    if (!parse_wave_format(fmt_va, &fmt)) {
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 8u);
        return;
    }

    if (!is_finite_f(max_ratio) || max_ratio <= 0.0f) {
        max_ratio = XA2_DEFAULT_FREQ_RATIO;
    }
    if (max_ratio < 1.0f) max_ratio = 1.0f;
    if (max_ratio > XA2_MAX_FREQ_RATIO) max_ratio = XA2_MAX_FREQ_RATIO;

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = alloc_voice_slot_locked(g_xa.sources, XA2_MAX_SOURCE_VOICES,
                                           VK_SOURCE, g_xa.vtbl_source);
    if (!v) {
        pthread_mutex_unlock(&g_xa.lock);
        vm_ret_stdcall(ctx, W32_E_OUTOFMEMORY, 8u);
        return;
    }

    v->creation_flags = flags;
    v->channels       = fmt.channels;
    v->sample_rate    = fmt.sample_rate;
    v->max_freq_ratio = max_ratio;
    v->freq_ratio     = 1.0f;
    v->callback_va    = cb_va;
    v->fmt            = fmt;
    set_output_voices_locked(v, sends_va);

    uint32_t com_va = v->com_va;
    pthread_mutex_unlock(&g_xa.lock);

    vm_w32(pp_va, com_va);
    vm_ret_stdcall(ctx, W32_S_OK, 8u);
}

/* 9: HRESULT CreateSubmixVoice(this, ppSubmixVoice, InputChannels, InputSampleRate,
 *                              Flags, ProcessingStage, pSendList, pEffectChain) */
static void xa2_CreateSubmixVoice(X86Ctx *ctx) {
    uint32_t pp_va    = vm_arg(ctx, 1);
    uint32_t channels = vm_arg(ctx, 2);
    uint32_t rate     = vm_arg(ctx, 3);
    uint32_t flags    = vm_arg(ctx, 4);
    uint32_t stage    = vm_arg(ctx, 5);
    uint32_t sends_va = vm_arg(ctx, 6);
    /* arg 7: pEffectChain */

    if (pp_va < VM_GUARD_END || channels == 0u || channels > XA2_MAX_CHANNELS || rate == 0u) {
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 8u);
        return;
    }
    vm_w32(pp_va, 0u);

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = alloc_voice_slot_locked(g_xa.submixes, XA2_MAX_SUBMIX_VOICES,
                                           VK_SUBMIX, g_xa.vtbl_submix);
    if (!v) {
        pthread_mutex_unlock(&g_xa.lock);
        vm_ret_stdcall(ctx, W32_E_OUTOFMEMORY, 8u);
        return;
    }

    v->creation_flags   = flags;
    v->channels         = channels;
    v->sample_rate      = rate;
    v->processing_stage = stage;
    set_output_voices_locked(v, sends_va);

    uint32_t com_va = v->com_va;
    pthread_mutex_unlock(&g_xa.lock);

    vm_w32(pp_va, com_va);
    vm_ret_stdcall(ctx, W32_S_OK, 8u);
}

/* 10: HRESULT CreateMasteringVoice(this, ppMasteringVoice, InputChannels, InputSampleRate,
 *                                  Flags, DeviceIndex, pEffectChain) */
static void xa2_CreateMasteringVoice(X86Ctx *ctx) {
    uint32_t pp_va    = vm_arg(ctx, 1);
    uint32_t channels = vm_arg(ctx, 2);
    uint32_t rate     = vm_arg(ctx, 3);
    uint32_t flags    = vm_arg(ctx, 4);
    /* arg 5: DeviceIndex, arg 6: pEffectChain */

    if (pp_va < VM_GUARD_END) {
        vm_ret_stdcall(ctx, XA2_E_INVALID_CALL, 7u);
        return;
    }
    vm_w32(pp_va, 0u);

    if (channels == 0u) channels = XA2_OUTPUT_CHANNELS;
    if (channels > XA2_MAX_CHANNELS) channels = XA2_MAX_CHANNELS;
    if (rate == 0u) rate = XA2_SAMPLE_RATE;

    pthread_mutex_lock(&g_xa.lock);
    VoiceSlot *v = alloc_voice_slot_locked(g_xa.masters, XA2_MAX_MASTER_VOICES,
                                           VK_MASTER, g_xa.vtbl_master);
    if (!v) {
        pthread_mutex_unlock(&g_xa.lock);
        vm_ret_stdcall(ctx, W32_E_OUTOFMEMORY, 7u);
        return;
    }

    v->creation_flags = flags;
    v->channels       = channels;
    v->sample_rate    = rate;
    g_xa.has_active_master = true;
    g_xa.active_master_idx = v->slot_idx;
    g_xa.engine_running    = true;
    start_mixer_thread_locked();

    uint32_t com_va = v->com_va;
    pthread_mutex_unlock(&g_xa.lock);

    vm_w32(pp_va, com_va);
    vm_ret_stdcall(ctx, W32_S_OK, 7u);
}

/* 11: HRESULT StartEngine(this) */
static void xa2_StartEngine(X86Ctx *ctx) {
    pthread_mutex_lock(&g_xa.lock);
    g_xa.engine_running = true;
    start_mixer_thread_locked();
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, W32_S_OK, 1u);
}

/* 12: void StopEngine(this) */
static void xa2_StopEngine(X86Ctx *ctx) {
    pthread_mutex_lock(&g_xa.lock);
    g_xa.engine_running = false;
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, 0u, 1u);
}

/* 13: HRESULT CommitChanges(this, OperationSet) */
static void xa2_CommitChanges(X86Ctx *ctx) {
    uint32_t op_set = vm_arg(ctx, 1);
    pthread_mutex_lock(&g_xa.lock);
    commit_deferred_ops_locked(op_set);
    pthread_mutex_unlock(&g_xa.lock);
    vm_ret_stdcall(ctx, W32_S_OK, 2u);
}

/* 14: void GetPerformanceData(this, pPerfData) — 64-byte XAUDIO2_PERFORMANCE_DATA */
static void xa2_GetPerformanceData(X86Ctx *ctx) {
    uint32_t perf_va = vm_arg(ctx, 1);
    if (perf_va >= VM_GUARD_END) {
        pthread_mutex_lock(&g_xa.lock);
        uint32_t active_src = 0, total_src = 0, active_sub = 0;
        uint32_t active_resamp = 0, active_mat = 0;

        for (uint32_t i = 0; i < XA2_MAX_SOURCE_VOICES; i++) {
            VoiceSlot *v = &g_xa.sources[i];
            if (!v->active) continue;
            total_src++;
            if (v->started && v->q_count > 0) {
                active_src++;
                if (v->sample_rate != XA2_SAMPLE_RATE || v->freq_ratio != 1.0f) {
                    active_resamp++;
                }
                active_mat++;
            }
        }
        for (uint32_t i = 0; i < XA2_MAX_SUBMIX_VOICES; i++) {
            if (g_xa.submixes[i].active) active_sub++;
        }

        uint32_t latency_samples = XA2_QUANTUM_FRAMES * 2u;
        if (g_xa.sdl_dev != 0) {
            uint32_t qbytes = SDL_GetQueuedAudioSize(g_xa.sdl_dev);
            latency_samples = qbytes / (XA2_OUTPUT_CHANNELS * (uint32_t)sizeof(int16_t));
        }

        uint64_t audio_cyc = g_xa.audio_ns_accum;
        uint64_t total_cyc = g_xa.total_ns_accum ? g_xa.total_ns_accum : 1ULL;
        uint32_t min_q     = g_xa.has_quantum_stats ? g_xa.min_quantum_us : 0u;
        uint32_t max_q     = g_xa.max_quantum_us;
        uint32_t mem_bytes = g_xa.mem_usage_bytes + (uint32_t)sizeof(XAudioEngine);
        uint32_t glitches  = g_xa.glitches;

        g_xa.audio_ns_accum = 0;
        g_xa.total_ns_accum = 0;
        pthread_mutex_unlock(&g_xa.lock);

        vm_w64(perf_va + 0u,  audio_cyc);
        vm_w64(perf_va + 8u,  total_cyc);
        vm_w32(perf_va + 16u, min_q);
        vm_w32(perf_va + 20u, max_q);
        vm_w32(perf_va + 24u, mem_bytes);
        vm_w32(perf_va + 28u, latency_samples);
        vm_w32(perf_va + 32u, glitches);
        vm_w32(perf_va + 36u, active_src);
        vm_w32(perf_va + 40u, total_src);
        vm_w32(perf_va + 44u, active_sub);
        vm_w32(perf_va + 48u, active_resamp);
        vm_w32(perf_va + 52u, active_mat);
        vm_w32(perf_va + 56u, 0u); /* ActiveXmaSourceVoices */
        vm_w32(perf_va + 60u, 0u); /* ActiveXmaStreams */
    }
    vm_ret_stdcall(ctx, 0u, 2u);
}

/* 15: void SetDebugConfiguration(this, pDebugConfiguration, pReserved) */
static void xa2_SetDebugConfiguration(X86Ctx *ctx) {
    vm_ret_stdcall(ctx, 0u, 3u);
}

/* ============================================================================
 * Vtable setup & public lifecycle API
 * ============================================================================ */
static void ensure_vtables_locked(void) {
    if (g_xa.vtables_ready) return;

    HostThunkFn xa2_methods[16] = {
        xa2_QueryInterface,          /* 0 */
        xa2_AddRef,                  /* 1 */
        xa2_Release,                 /* 2 */
        xa2_GetDeviceCount,          /* 3 */
        xa2_GetDeviceDetails,        /* 4 */
        xa2_Initialize,              /* 5 */
        xa2_RegisterForCallbacks,    /* 6 */
        xa2_UnregisterForCallbacks,  /* 7 */
        xa2_CreateSourceVoice,       /* 8 */
        xa2_CreateSubmixVoice,       /* 9 */
        xa2_CreateMasteringVoice,    /* 10 */
        xa2_StartEngine,             /* 11 */
        xa2_StopEngine,              /* 12 */
        xa2_CommitChanges,           /* 13 */
        xa2_GetPerformanceData,      /* 14 */
        xa2_SetDebugConfiguration    /* 15 */
    };

    HostThunkFn voice_methods[19] = {
        xa_voice_GetVoiceDetails,           /* 0 */
        xa_voice_SetOutputVoices,           /* 1 */
        xa_voice_SetEffectChain,            /* 2 */
        xa_voice_EnableEffect,              /* 3 */
        xa_voice_DisableEffect,             /* 4 */
        xa_voice_GetEffectState,            /* 5 */
        xa_voice_SetEffectParameters,       /* 6 */
        xa_voice_GetEffectParameters,       /* 7 */
        xa_voice_SetFilterParameters,       /* 8 */
        xa_voice_GetFilterParameters,       /* 9 */
        xa_voice_SetOutputFilterParameters, /* 10 */
        xa_voice_GetOutputFilterParameters, /* 11 */
        xa_voice_SetVolume,                 /* 12 */
        xa_voice_GetVolume,                 /* 13 */
        xa_voice_SetChannelVolumes,         /* 14 */
        xa_voice_GetChannelVolumes,         /* 15 */
        xa_voice_SetOutputMatrix,           /* 16 */
        xa_voice_GetOutputMatrix,           /* 17 */
        xa_voice_DestroyVoice               /* 18 */
    };

    HostThunkFn source_methods[29] = {
        xa_voice_GetVoiceDetails,           /* 0 */
        xa_voice_SetOutputVoices,           /* 1 */
        xa_voice_SetEffectChain,            /* 2 */
        xa_voice_EnableEffect,              /* 3 */
        xa_voice_DisableEffect,             /* 4 */
        xa_voice_GetEffectState,            /* 5 */
        xa_voice_SetEffectParameters,       /* 6 */
        xa_voice_GetEffectParameters,       /* 7 */
        xa_voice_SetFilterParameters,       /* 8 */
        xa_voice_GetFilterParameters,       /* 9 */
        xa_voice_SetOutputFilterParameters, /* 10 */
        xa_voice_GetOutputFilterParameters, /* 11 */
        xa_voice_SetVolume,                 /* 12 */
        xa_voice_GetVolume,                 /* 13 */
        xa_voice_SetChannelVolumes,         /* 14 */
        xa_voice_GetChannelVolumes,         /* 15 */
        xa_voice_SetOutputMatrix,           /* 16 */
        xa_voice_GetOutputMatrix,           /* 17 */
        xa_voice_DestroyVoice,              /* 18 */
        xa_src_Start,                       /* 19 */
        xa_src_Stop,                        /* 20 */
        xa_src_SubmitSourceBuffer,          /* 21 */
        xa_src_FlushSourceBuffers,          /* 22 */
        xa_src_Discontinuity,               /* 23 */
        xa_src_ExitLoop,                    /* 24 */
        xa_src_GetState,                    /* 25 */
        xa_src_SetFrequencyRatio,           /* 26 */
        xa_src_GetFrequencyRatio,           /* 27 */
        xa_src_SetSourceSampleRate          /* 28 */
    };

    g_xa.vtbl_xaudio2 = com_alloc_vtable(16, xa2_methods, "IXAudio2");
    g_xa.vtbl_master  = com_alloc_vtable(19, voice_methods, "IXAudio2MasteringVoice");
    g_xa.vtbl_submix  = com_alloc_vtable(19, voice_methods, "IXAudio2SubmixVoice");
    g_xa.vtbl_source  = com_alloc_vtable(29, source_methods, "IXAudio2SourceVoice");
    g_xa.vtables_ready = true;
}

uint32_t xaudio_create_instance(void) {
    pthread_mutex_lock(&g_xa.lock);
    ensure_vtables_locked();
    if (g_xa.engine_com_va == 0u) {
        g_xa.engine_com_va = com_alloc_object(g_xa.vtbl_xaudio2, 0u);
    }
    if (g_xa.engine_com_va != 0u) {
        g_xa.ref_count++;
    }
    uint32_t inst = g_xa.engine_com_va;
    pthread_mutex_unlock(&g_xa.lock);
    VM_LOG("[xaudio2] xaudio_create_instance -> 0x%08x", inst);
    return inst;
}

void xaudio_set_paused(int paused) {
    pthread_mutex_lock(&g_xa.lock);
    g_xa.paused = (paused != 0);
    SDL_AudioDeviceID dev = g_xa.sdl_dev;
    pthread_cond_broadcast(&g_xa.cond);
    pthread_mutex_unlock(&g_xa.lock);

    if (dev != 0) {
        SDL_PauseAudioDevice(dev, paused ? 1 : 0);
    }
}

/* Optional direct DLL thunk: HRESULT XAudio2Create(ppXAudio2, Flags, XAudio2Processor) */
static void w32_XAudio2Create(X86Ctx *ctx) {
    uint32_t pp_va = vm_arg(ctx, 0);
    if (pp_va < VM_GUARD_END) {
        vm_ret_stdcall(ctx, W32_E_POINTER, 3u);
        return;
    }
    uint32_t inst = xaudio_create_instance();
    if (!inst) {
        vm_ret_stdcall(ctx, W32_E_OUTOFMEMORY, 3u);
        return;
    }
    pthread_mutex_lock(&g_xa.lock);
    g_xa.engine_running = true;
    start_mixer_thread_locked();
    pthread_mutex_unlock(&g_xa.lock);

    vm_w32(pp_va, inst);
    vm_ret_stdcall(ctx, W32_S_OK, 3u);
}

static const Win32Export g_xaudio_exports[] = {
    { "xaudio2_7.dll", "XAudio2Create", w32_XAudio2Create },
    { NULL, NULL, NULL }
};

void win32_init_xaudio(void) {
    win32_register_exports(g_xaudio_exports);
}
