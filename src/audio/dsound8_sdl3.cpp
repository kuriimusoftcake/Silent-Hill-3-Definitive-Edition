#include "../runtime/rt.h"
#include "../game/game_config.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

void sh3_link_dsound(void) {}

static constexpr int OUT_RATE = 44100;
static constexpr int MAX_BUFS = 512;

struct DsBuf {
    uint32_t obj = 0, obj3d = 0, objnotify = 0;
    uint32_t mem = 0, size = 0, flags = 0;
    int channels = 2, bits = 16, rate = OUT_RATE, freq = OUT_RATE;
    int volume = 0, pan = 0;
    int playing = 0, looping = 0, refs = 1;
    bool paused_by_menu = false;
    float pause_gain = 1.0f;
    double pos = 0.0;
    float x = 0, y = 0, z = 0, mindist = 1.0f, maxdist = 1e9f;
    int mode3d = 0;
    uint32_t notify_off[32] = {}, notify_ev[32] = {}, n_notify = 0;
};

static DsBuf *g_bufs[MAX_BUFS] = {};
static std::mutex g_ds_mx;
static SDL_AudioStream *g_audio_stream = nullptr;
static bool g_world_audio_paused = false;

void dsound_set_world_audio_paused(bool paused) {
    std::lock_guard<std::mutex> lock(g_ds_mx);
    if (paused == g_world_audio_paused) return;
    g_world_audio_paused = paused;
    if (paused) {
        for (int i = 0; i < MAX_BUFS; i++) {
            DsBuf *b = g_bufs[i];
            if (b && b->playing && !(b->flags & 1u)) {
                b->paused_by_menu = true;
            }
        }
    } else {
        for (int i = 0; i < MAX_BUFS; i++) {
            DsBuf *b = g_bufs[i];
            if (b) b->paused_by_menu = false;
        }
    }
}
static float g_lis_pos[3] = {}, g_lis_front[3] = {0, 0, 1}, g_lis_top[3] = {0, 1, 0}, g_rolloff = 1.0f;
static uint32_t g_ds_obj = 0, g_listener_obj = 0, g_primary_obj = 0;
static uint32_t g_vt_ds = 0, g_vt_buf = 0, g_vt_3d = 0, g_vt_notify = 0, g_vt_listener = 0;

static DsBuf *buf_of(uint32_t obj) {
    uint32_t i = MEM32(obj + 4);
    return i < MAX_BUFS ? g_bufs[i] : nullptr;
}
#define BUF buf_of(THIS)

static int frame_bytes(const DsBuf *b) {
    int fb = b->channels * (b->bits / 8);
    return fb > 0 ? fb : 2;
}

static float read_sample(const DsBuf *b, uint32_t frame, int ch) {
    uint32_t off = frame * static_cast<uint32_t>(frame_bytes(b)) +
                   static_cast<uint32_t>((b->channels > 1 ? ch : 0) * (b->bits / 8));
    if (off + static_cast<uint32_t>(b->bits / 8) > b->size) return 0.0f;
    if (b->bits == 16) return static_cast<float>(*static_cast<const int16_t *>(GPTR(b->mem + off))) / 32768.0f;
    return (static_cast<float>(*static_cast<const uint8_t *>(GPTR(b->mem + off))) - 128.0f) / 128.0f;
}

static float db_gain(int hundredths) {
    return hundredths <= -10000 ? 0.0f : powf(10.0f, static_cast<float>(hundredths) / 2000.0f);
}

static void gains_3d(const DsBuf *b, float *gl, float *gr) {
    float dx = b->x, dy = b->y, dz = b->z;
    if (b->mode3d == 0) { dx -= g_lis_pos[0]; dy -= g_lis_pos[1]; dz -= g_lis_pos[2]; }
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    float md = b->mindist > 0.0f ? b->mindist : 1.0f;
    if (b->maxdist > 0.0f && dist > b->maxdist) dist = b->maxdist;
    float g = (dist <= md) ? 1.0f : md / (md + g_rolloff * (dist - md));
    float rx = g_lis_top[1] * g_lis_front[2] - g_lis_top[2] * g_lis_front[1];
    float ry = g_lis_top[2] * g_lis_front[0] - g_lis_top[0] * g_lis_front[2];
    float rz = g_lis_top[0] * g_lis_front[1] - g_lis_top[1] * g_lis_front[0];
    float side = (dist > 1e-4f) ? std::clamp((dx * rx + dy * ry + dz * rz) / dist, -1.0f, 1.0f) : 0.0f;
    *gl = g * sqrtf(0.5f * (1.0f - side));
    *gr = g * sqrtf(0.5f * (1.0f + side));
}

static void SDLCALL sdl3_audio_callback(void *, SDL_AudioStream *stream, int additional_amount, int) {
    if (additional_amount <= 0) return;
    int frames = (additional_amount + 7) / 8;
    if (frames > 4096) frames = 4096;
    static thread_local std::vector<float> mixbuf;
    mixbuf.assign(static_cast<size_t>(frames) * 2u, 0.0f);

    std::vector<uint32_t> events_to_signal;
    {
        std::lock_guard<std::mutex> lock(g_ds_mx);
        const float fade_out_step = 1.0f / (0.16f * static_cast<float>(OUT_RATE));
        const float fade_in_step  = 1.0f / (0.18f * static_cast<float>(OUT_RATE));
        for (int i = 0; i < MAX_BUFS; i++) {
            DsBuf *b = g_bufs[i];
            if (!b || !b->playing || (b->flags & 1u) || !b->mem || !b->size) continue;
            if (b->paused_by_menu && b->pause_gain <= 0.0005f) {
                b->pause_gain = 0.0f;
                continue;
            }
            uint32_t fb = static_cast<uint32_t>(frame_bytes(b));
            uint32_t nframes = b->size / fb;
            if (!nframes) continue;
            double step = static_cast<double>(b->freq ? b->freq : b->rate) / static_cast<double>(OUT_RATE);
            float vol = db_gain(b->volume), gl = 1.0f, gr = 1.0f;
            if ((b->flags & 0x10u) && b->mode3d != 2) {
                gains_3d(b, &gl, &gr);
            } else {
                gl = b->pan > 0 ? db_gain(-b->pan) : 1.0f;
                gr = b->pan < 0 ? db_gain(b->pan) : 1.0f;
            }
            for (int f = 0; f < frames; f++) {
                if (b->paused_by_menu) {
                    b->pause_gain -= fade_out_step;
                    if (b->pause_gain <= 0.0005f) {
                        b->pause_gain = 0.0f;
                        break;
                    }
                } else if (b->pause_gain < 1.0f) {
                    b->pause_gain = std::min(1.0f, b->pause_gain + fade_in_step);
                }
                uint32_t p = static_cast<uint32_t>(b->pos);
                if (p >= nframes) {
                    if (!b->looping) { b->playing = 0; b->pos = 0.0; break; }
                    b->pos -= static_cast<double>(nframes);
                    p = static_cast<uint32_t>(b->pos);
                    if (p >= nframes) p = 0;
                }
                uint32_t prev_byte = p * fb;
                float g = vol * b->pause_gain;
                mixbuf[2 * f + 0] += read_sample(b, p, 0) * g * gl;
                mixbuf[2 * f + 1] += read_sample(b, p, 1) * g * gr;
                b->pos += step;
                uint32_t now_byte = (static_cast<uint32_t>(b->pos) % nframes) * fb;
                for (uint32_t k = 0; k < b->n_notify; k++) {
                    uint32_t o = b->notify_off[k];
                    if (o == 0xFFFFFFFFu) continue;
                    if ((prev_byte <= o && o < now_byte) ||
                        (now_byte < prev_byte && (o >= prev_byte || o < now_byte))) {
                        events_to_signal.push_back(b->notify_ev[k]);
                    }
                }
            }
            if (!b->playing) {
                for (uint32_t k = 0; k < b->n_notify; k++) {
                    if (b->notify_off[k] == 0xFFFFFFFFu) events_to_signal.push_back(b->notify_ev[k]);
                }
            }
        }
    }
    for (uint32_t ev : events_to_signal) rt_signal_event(ev);
    float master = std::clamp(g_sh3_config.master_volume, 0.0f, 1.0f);
    for (float &s : mixbuf) s = std::clamp(s * master, -1.0f, 1.0f);
    SDL_PutAudioStreamData(stream, mixbuf.data(), frames * 8);
}

static uint32_t new_buffer(uint32_t desc);

SH3_METHOD(dsb_QueryInterface, 3) {
    DsBuf *b = BUF;
    if (!b) return 0x80004002u;
    uint32_t d1 = MEM32(ARG(1));
    uint32_t r = (d1 == 0x279AFA86u) ? b->obj3d
               : (d1 == 0xB0210783u) ? b->objnotify
               : (d1 == 0x279AFA84u) ? g_listener_obj
               : (d1 == 0x6825A449u || d1 == 0x279AFA85u) ? b->obj : 0;
    MEM32(ARG(2)) = r;
    if (r) b->refs++;
    return r ? 0u : 0x80004002u;
}
SH3_METHOD(dsb_AddRef, 1) { return static_cast<uint32_t>(++BUF->refs); }
SH3_METHOD(dsb_Release, 1) {
    DsBuf *b = BUF;
    if (!b || --b->refs > 0) return b ? static_cast<uint32_t>(b->refs) : 0u;
    {
        std::lock_guard<std::mutex> lock(g_ds_mx);
        g_bufs[MEM32(THIS + 4)] = nullptr;
    }
    if (!(b->flags & 0x80000001u)) gfree(b->mem);
    delete b;
    return 0;
}
SH3_METHOD(dsb_GetCaps, 2) {
    DsBuf *b = BUF;
    MEM32(ARG(1) + 4) = b->flags;
    MEM32(ARG(1) + 8) = b->size;
    return 0;
}
SH3_METHOD(dsb_GetCurrentPosition, 3) {
    DsBuf *b = BUF;
    uint32_t play = 0;
    {
        std::lock_guard<std::mutex> lock(g_ds_mx);
        play = b->size ? (static_cast<uint32_t>(b->pos) * static_cast<uint32_t>(frame_bytes(b))) % b->size : 0;
    }
    uint32_t ahead = static_cast<uint32_t>((b->freq ? b->freq : b->rate) / 50 * frame_bytes(b));
    if (ARG(1)) MEM32(ARG(1)) = play;
    if (ARG(2)) MEM32(ARG(2)) = b->size ? (play + ahead) % b->size : 0;
    return 0;
}
SH3_METHOD(dsb_GetFormat, 4) {
    DsBuf *b = BUF;
    uint32_t w = ARG(1);
    if (ARG(3)) MEM32(ARG(3)) = 18;
    if (!w) return 0;
    *static_cast<uint16_t *>(GPTR(w)) = 1;
    *static_cast<uint16_t *>(GPTR(w + 2)) = static_cast<uint16_t>(b->channels);
    MEM32(w + 4) = static_cast<uint32_t>(b->rate);
    MEM32(w + 8) = static_cast<uint32_t>(b->rate * frame_bytes(b));
    *static_cast<uint16_t *>(GPTR(w + 12)) = static_cast<uint16_t>(frame_bytes(b));
    *static_cast<uint16_t *>(GPTR(w + 14)) = static_cast<uint16_t>(b->bits);
    if (ARG(2) >= 18) *static_cast<uint16_t *>(GPTR(w + 16)) = 0;
    return 0;
}
SH3_METHOD(dsb_GetVolume, 2) { MEM32(ARG(1)) = static_cast<uint32_t>(BUF->volume); return 0; }
SH3_METHOD(dsb_GetPan, 2) { MEM32(ARG(1)) = static_cast<uint32_t>(BUF->pan); return 0; }
SH3_METHOD(dsb_GetFrequency, 2) { MEM32(ARG(1)) = static_cast<uint32_t>(BUF->freq ? BUF->freq : BUF->rate); return 0; }
SH3_METHOD(dsb_GetStatus, 2) { MEM32(ARG(1)) = BUF->playing ? (1u | (BUF->looping ? 4u : 0u)) : 0u; return 0; }
SH3_METHOD(dsb_Lock, 8) {
    DsBuf *b = BUF;
    uint32_t off = ARG(1), n = ARG(2);
    if (ARG(7) & 2u) n = b->size;
    if (ARG(7) & 1u) {
        uint32_t ahead = static_cast<uint32_t>((b->freq ? b->freq : b->rate) / 50 * frame_bytes(b));
        off = (static_cast<uint32_t>(b->pos) * static_cast<uint32_t>(frame_bytes(b)) + ahead) % (b->size ? b->size : 1u);
    }
    if (n > b->size) n = b->size;
    off %= b->size ? b->size : 1u;
    uint32_t first = (n < b->size - off) ? n : (b->size - off);
    MEM32(ARG(3)) = b->mem + off;
    MEM32(ARG(4)) = first;
    if (ARG(5)) MEM32(ARG(5)) = (first < n) ? b->mem : 0u;
    if (ARG(6)) MEM32(ARG(6)) = n - first;
    return 0;
}
SH3_METHOD(dsb_Play, 4) {
    DsBuf *b = BUF;
    std::lock_guard<std::mutex> lock(g_ds_mx);
    b->playing = 1;
    b->looping = static_cast<int>(ARG(3) & 1u);
    if (!g_world_audio_paused || (b->looping == 0 && b->n_notify == 0u)) {
        b->paused_by_menu = false;
        b->pause_gain = 1.0f;
    } else {
        b->paused_by_menu = true;
    }
    return 0;
}
SH3_METHOD(dsb_SetCurrentPosition, 2) {
    DsBuf *b = BUF;
    std::lock_guard<std::mutex> lock(g_ds_mx);
    b->pos = static_cast<double>(ARG(1) / static_cast<uint32_t>(frame_bytes(b)));
    return 0;
}
SH3_METHOD(dsb_SetFormat, 2) { return 0; }
SH3_METHOD(dsb_SetVolume, 2) { BUF->volume = static_cast<int32_t>(ARG(1)); return 0; }
SH3_METHOD(dsb_SetPan, 2) { BUF->pan = static_cast<int32_t>(ARG(1)); return 0; }
SH3_METHOD(dsb_SetFrequency, 2) { BUF->freq = static_cast<int>(ARG(1)); return 0; }
SH3_METHOD(dsb_Stop, 1) { std::lock_guard<std::mutex> lock(g_ds_mx); BUF->playing = 0; return 0; }
SH3_METHOD(dsb_Unlock, 5) { return 0; }
SH3_METHOD(dsb_Restore, 1) { return 0; }

SH3_METHOD(dsfx_QueryInterface, 3) { MEM32(ARG(2)) = THIS; return 0; }
SH3_METHOD(dsfx_AddRef, 1) { return 1; }
SH3_METHOD(dsfx_Release, 1) { return 0; }
SH3_METHOD(dsfx_Ok, 2) { return 0; }
static const ComEntry kFxVt[] = {
    {"IDirectSoundFX::QueryInterface", dsfx_QueryInterface}, {"IDirectSoundFX::AddRef", dsfx_AddRef},
    {"IDirectSoundFX::Release", dsfx_Release}, {"IDirectSoundFX::SetAllParameters", dsfx_Ok},
    {"IDirectSoundFX::GetAllParameters", dsfx_Ok}, {"IDirectSoundFX::SetPreset", dsfx_Ok},
    {"IDirectSoundFX::GetPreset", dsfx_Ok}, {"IDirectSoundFX::SetQuality", dsfx_Ok}, {"IDirectSoundFX::GetQuality", dsfx_Ok},
};
SH3_METHOD(dsb_SetFX, 4) {
    for (uint32_t i = 0; ARG(3) && i < ARG(1); i++) MEM32(ARG(3) + 4u * i) = 2u;
    return 0;
}
SH3_METHOD(dsb_AcquireResources, 4) { return 0; }
SH3_METHOD(dsb_GetObjectInPath, 5) {
    static uint32_t fx = 0;
    if (!fx) fx = com_new(com_vtable(kFxVt, static_cast<int>(sizeof(kFxVt) / sizeof(kFxVt[0]))), 8);
    MEM32(ARG(4)) = fx;
    return 0;
}

static const ComEntry kBufVt[] = {
    {"IDirectSoundBuffer8::QueryInterface", dsb_QueryInterface}, {"IDirectSoundBuffer8::AddRef", dsb_AddRef},
    {"IDirectSoundBuffer8::Release", dsb_Release}, {"IDirectSoundBuffer8::GetCaps", dsb_GetCaps},
    {"IDirectSoundBuffer8::GetCurrentPosition", dsb_GetCurrentPosition}, {"IDirectSoundBuffer8::GetFormat", dsb_GetFormat},
    {"IDirectSoundBuffer8::GetVolume", dsb_GetVolume}, {"IDirectSoundBuffer8::GetPan", dsb_GetPan},
    {"IDirectSoundBuffer8::GetFrequency", dsb_GetFrequency}, {"IDirectSoundBuffer8::GetStatus", dsb_GetStatus},
    {"IDirectSoundBuffer8::Initialize", nullptr}, {"IDirectSoundBuffer8::Lock", dsb_Lock},
    {"IDirectSoundBuffer8::Play", dsb_Play}, {"IDirectSoundBuffer8::SetCurrentPosition", dsb_SetCurrentPosition},
    {"IDirectSoundBuffer8::SetFormat", dsb_SetFormat}, {"IDirectSoundBuffer8::SetVolume", dsb_SetVolume},
    {"IDirectSoundBuffer8::SetPan", dsb_SetPan}, {"IDirectSoundBuffer8::SetFrequency", dsb_SetFrequency},
    {"IDirectSoundBuffer8::Stop", dsb_Stop}, {"IDirectSoundBuffer8::Unlock", dsb_Unlock},
    {"IDirectSoundBuffer8::Restore", dsb_Restore}, {"IDirectSoundBuffer8::SetFX", dsb_SetFX},
    {"IDirectSoundBuffer8::AcquireResources", dsb_AcquireResources}, {"IDirectSoundBuffer8::GetObjectInPath", dsb_GetObjectInPath},
};

SH3_METHOD(ds3_AddRef, 1) { return static_cast<uint32_t>(++BUF->refs); }
SH3_METHOD(ds3_Release, 1) { return static_cast<uint32_t>(--BUF->refs); }
SH3_METHOD(ds3_QueryInterface, 3) { return dsb_QueryInterface_impl(); }
SH3_METHOD(ds3_SetPosition, 5) { DsBuf *b = BUF; b->x = ARGF(1); b->y = ARGF(2); b->z = ARGF(3); return 0; }
SH3_METHOD(ds3_SetMinDistance, 3) { BUF->mindist = ARGF(1); return 0; }
SH3_METHOD(ds3_SetMaxDistance, 3) { BUF->maxdist = ARGF(1); return 0; }
SH3_METHOD(ds3_SetMode, 3) { BUF->mode3d = static_cast<int>(ARG(1)); return 0; }
SH3_METHOD(ds3_Nop3, 3) { return 0; }
SH3_METHOD(ds3_Nop4, 4) { return 0; }
SH3_METHOD(ds3_Nop5, 5) { return 0; }
SH3_METHOD(ds3_SetAllParameters, 3) {
    DsBuf *b = BUF;
    uint32_t p = ARG(1);
    b->x = MEMF(p + 4); b->y = MEMF(p + 8); b->z = MEMF(p + 12);
    b->mindist = MEMF(p + 52); b->maxdist = MEMF(p + 56); b->mode3d = static_cast<int>(MEM32(p + 60));
    return 0;
}
static const ComEntry k3dVt[] = {
    {"IDirectSound3DBuffer8::QueryInterface", ds3_QueryInterface}, {"IDirectSound3DBuffer8::AddRef", ds3_AddRef},
    {"IDirectSound3DBuffer8::Release", ds3_Release}, {"IDirectSound3DBuffer8::GetAllParameters", nullptr},
    {"IDirectSound3DBuffer8::GetConeAngles", nullptr}, {"IDirectSound3DBuffer8::GetConeOrientation", nullptr},
    {"IDirectSound3DBuffer8::GetConeOutsideVolume", nullptr}, {"IDirectSound3DBuffer8::GetMaxDistance", nullptr},
    {"IDirectSound3DBuffer8::GetMinDistance", nullptr}, {"IDirectSound3DBuffer8::GetMode", nullptr},
    {"IDirectSound3DBuffer8::GetPosition", nullptr}, {"IDirectSound3DBuffer8::GetVelocity", nullptr},
    {"IDirectSound3DBuffer8::SetAllParameters", ds3_SetAllParameters}, {"IDirectSound3DBuffer8::SetConeAngles", ds3_Nop4},
    {"IDirectSound3DBuffer8::SetConeOrientation", ds3_Nop5}, {"IDirectSound3DBuffer8::SetConeOutsideVolume", ds3_Nop3},
    {"IDirectSound3DBuffer8::SetMaxDistance", ds3_SetMaxDistance}, {"IDirectSound3DBuffer8::SetMinDistance", ds3_SetMinDistance},
    {"IDirectSound3DBuffer8::SetMode", ds3_SetMode}, {"IDirectSound3DBuffer8::SetPosition", ds3_SetPosition},
    {"IDirectSound3DBuffer8::SetVelocity", ds3_Nop5},
};

SH3_METHOD(dsn_SetNotificationPositions, 3) {
    DsBuf *b = BUF;
    std::lock_guard<std::mutex> lock(g_ds_mx);
    b->n_notify = ARG(1) < 32 ? ARG(1) : 32;
    for (uint32_t i = 0; i < b->n_notify; i++) {
        b->notify_off[i] = MEM32(ARG(2) + 8u * i);
        b->notify_ev[i] = MEM32(ARG(2) + 8u * i + 4u);
    }
    return 0;
}
static const ComEntry kNotifyVt[] = {
    {"IDirectSoundNotify::QueryInterface", ds3_QueryInterface}, {"IDirectSoundNotify::AddRef", ds3_AddRef},
    {"IDirectSoundNotify::Release", ds3_Release}, {"IDirectSoundNotify::SetNotificationPositions", dsn_SetNotificationPositions},
};

SH3_METHOD(dsl_AddRef, 1) { return 1; }
SH3_METHOD(dsl_Release, 1) { return 0; }
SH3_METHOD(dsl_SetPosition, 5) { g_lis_pos[0] = ARGF(1); g_lis_pos[1] = ARGF(2); g_lis_pos[2] = ARGF(3); return 0; }
SH3_METHOD(dsl_SetOrientation, 8) {
    for (int i = 0; i < 3; i++) { g_lis_front[i] = ARGF(1 + i); g_lis_top[i] = ARGF(4 + i); }
    return 0;
}
SH3_METHOD(dsl_SetRolloffFactor, 3) { g_rolloff = ARGF(1); return 0; }
SH3_METHOD(dsl_Nop3, 3) { return 0; }
SH3_METHOD(dsl_Nop5, 5) { return 0; }
SH3_METHOD(dsl_Commit, 1) { return 0; }
SH3_METHOD(dsl_SetAllParameters, 3) {
    uint32_t p = ARG(1);
    for (int i = 0; i < 3; i++) {
        g_lis_pos[i] = MEMF(p + 4 + 4 * i);
        g_lis_front[i] = MEMF(p + 28 + 4 * i);
        g_lis_top[i] = MEMF(p + 40 + 4 * i);
    }
    g_rolloff = MEMF(p + 56);
    return 0;
}
static const ComEntry kListenerVt[] = {
    {"IDirectSound3DListener8::QueryInterface", nullptr}, {"IDirectSound3DListener8::AddRef", dsl_AddRef},
    {"IDirectSound3DListener8::Release", dsl_Release}, {"IDirectSound3DListener8::GetAllParameters", nullptr},
    {"IDirectSound3DListener8::GetDistanceFactor", nullptr}, {"IDirectSound3DListener8::GetDopplerFactor", nullptr},
    {"IDirectSound3DListener8::GetOrientation", nullptr}, {"IDirectSound3DListener8::GetPosition", nullptr},
    {"IDirectSound3DListener8::GetRolloffFactor", nullptr}, {"IDirectSound3DListener8::GetVelocity", nullptr},
    {"IDirectSound3DListener8::SetAllParameters", dsl_SetAllParameters},
    {"IDirectSound3DListener8::SetDistanceFactor", dsl_Nop3}, {"IDirectSound3DListener8::SetDopplerFactor", dsl_Nop3},
    {"IDirectSound3DListener8::SetOrientation", dsl_SetOrientation}, {"IDirectSound3DListener8::SetPosition", dsl_SetPosition},
    {"IDirectSound3DListener8::SetRolloffFactor", dsl_SetRolloffFactor}, {"IDirectSound3DListener8::SetVelocity", dsl_Nop5},
    {"IDirectSound3DListener8::CommitDeferredSettings", dsl_Commit},
};

static uint32_t new_buffer(uint32_t desc) {
    uint32_t flags = MEM32(desc + 4), wfx = MEM32(desc + 16);
    if ((flags & 1u) && g_primary_obj) return g_primary_obj;
    DsBuf *b = new DsBuf();
    b->flags = flags;
    if (flags & 1u) {
        b->size = 4; b->channels = 2; b->rate = OUT_RATE; b->bits = 16;
    } else {
        b->size = MEM32(desc + 8);
        b->channels = *static_cast<uint16_t *>(GPTR(wfx + 2));
        b->rate = static_cast<int>(MEM32(wfx + 4));
        b->bits = *static_cast<uint16_t *>(GPTR(wfx + 14));
    }
    b->freq = b->rate;
    b->mem = galloc(b->size ? b->size : 4u);
    if (b->bits == 8 && b->size) memset(GPTR(b->mem), 0x80, b->size);
    int slot = -1;
    {
        std::lock_guard<std::mutex> lock(g_ds_mx);
        for (int i = 0; i < MAX_BUFS; i++) {
            if (!g_bufs[i]) { g_bufs[i] = b; slot = i; break; }
        }
    }
    if (slot < 0) rt_fatal("too many DirectSound buffers");
    b->obj = com_new(g_vt_buf, 16);
    b->obj3d = com_new(g_vt_3d, 16);
    b->objnotify = com_new(g_vt_notify, 16);
    MEM32(b->obj + 4) = MEM32(b->obj3d + 4) = MEM32(b->objnotify + 4) = static_cast<uint32_t>(slot);
    if (flags & 1u) g_primary_obj = b->obj;
    return b->obj;
}

SH3_METHOD(ds_QueryInterface, 3) {
    uint32_t d1 = MEM32(ARG(1));
    bool ok = (d1 == 0x279AFA83u || d1 == 0xC50A7E93u);
    MEM32(ARG(2)) = ok ? THIS : 0u;
    return ok ? 0u : 0x80004002u;
}
SH3_METHOD(ds_AddRef, 1) { return 1; }
SH3_METHOD(ds_Release, 1) { return 0; }
SH3_METHOD(ds_CreateSoundBuffer, 4) { MEM32(ARG(2)) = new_buffer(ARG(1)); return 0; }
SH3_METHOD(ds_GetCaps, 2) { memset(GPTR(ARG(1) + 4), 0, 92); MEM32(ARG(1) + 4) = 0xF5Fu; return 0; }
SH3_METHOD(ds_DuplicateSoundBuffer, 3) {
    DsBuf *src = buf_of(ARG(1));
    if (!src) return 0x80070057u;
    uint32_t wfx = galloc(18), desc = galloc(36);
    *static_cast<uint16_t *>(GPTR(wfx)) = 1;
    *static_cast<uint16_t *>(GPTR(wfx + 2)) = static_cast<uint16_t>(src->channels);
    MEM32(wfx + 4) = static_cast<uint32_t>(src->rate);
    *static_cast<uint16_t *>(GPTR(wfx + 14)) = static_cast<uint16_t>(src->bits);
    MEM32(desc + 4) = src->flags;
    MEM32(desc + 8) = src->size;
    MEM32(desc + 16) = wfx;
    uint32_t o = new_buffer(desc);
    DsBuf *d = buf_of(o);
    gfree(d->mem);
    d->mem = src->mem;
    d->flags |= (1u << 31);
    gfree(wfx);
    gfree(desc);
    MEM32(ARG(2)) = o;
    return 0;
}
SH3_METHOD(ds_SetCooperativeLevel, 3) { return 0; }
SH3_METHOD(ds_Compact, 1) { return 0; }
SH3_METHOD(ds_GetSpeakerConfig, 2) { MEM32(ARG(1)) = 4; return 0; }
SH3_METHOD(ds_SetSpeakerConfig, 2) { return 0; }

static const ComEntry kDsVt[] = {
    {"IDirectSound8::QueryInterface", ds_QueryInterface}, {"IDirectSound8::AddRef", ds_AddRef},
    {"IDirectSound8::Release", ds_Release}, {"IDirectSound8::CreateSoundBuffer", ds_CreateSoundBuffer},
    {"IDirectSound8::GetCaps", ds_GetCaps}, {"IDirectSound8::DuplicateSoundBuffer", ds_DuplicateSoundBuffer},
    {"IDirectSound8::SetCooperativeLevel", ds_SetCooperativeLevel}, {"IDirectSound8::Compact", ds_Compact},
    {"IDirectSound8::GetSpeakerConfig", ds_GetSpeakerConfig}, {"IDirectSound8::SetSpeakerConfig", ds_SetSpeakerConfig},
    {"IDirectSound8::Initialize", nullptr}, {"IDirectSound8::VerifyCertification", nullptr},
};

SH3_WINAPI(ds_DirectSoundCreate8, "DSOUND#11", 3) {
    if (!g_ds_obj) {
        g_vt_ds = com_vtable(kDsVt, static_cast<int>(sizeof(kDsVt) / sizeof(kDsVt[0])));
        g_vt_buf = com_vtable(kBufVt, static_cast<int>(sizeof(kBufVt) / sizeof(kBufVt[0])));
        g_vt_3d = com_vtable(k3dVt, static_cast<int>(sizeof(k3dVt) / sizeof(k3dVt[0])));
        g_vt_notify = com_vtable(kNotifyVt, static_cast<int>(sizeof(kNotifyVt) / sizeof(kNotifyVt[0])));
        g_vt_listener = com_vtable(kListenerVt, static_cast<int>(sizeof(kListenerVt) / sizeof(kListenerVt[0])));
        g_ds_obj = com_new(g_vt_ds, 8);
        g_listener_obj = com_new(g_vt_listener, 8);
        SDL_InitSubSystem(SDL_INIT_AUDIO);
        SDL_AudioSpec spec{};
        spec.freq = OUT_RATE;
        spec.format = SDL_AUDIO_F32;
        spec.channels = 2;
        g_audio_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, sdl3_audio_callback, nullptr);
        if (g_audio_stream) {
            SDL_ResumeAudioStreamDevice(g_audio_stream);
            rt_log("SDL3 audio stream active (%d Hz float32 stereo)", OUT_RATE);
        } else {
            rt_log("SDL3 audio unavailable: %s (continuing muted)", SDL_GetError());
        }
    }
    MEM32(ARG(1)) = g_ds_obj;
    return 0;
}
