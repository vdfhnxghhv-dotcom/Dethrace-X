/* xbox_audio.c -- the harness's audio backend (harness/audio.h) on the Xbox.
 *
 * One DirectSound stream (48 kHz stereo, 16-bit) fed by a small mixer on its own thread:
 * - the game's samples (S3): 8-bit unsigned PCM in memory, mono or stereo, each with its left/right volume (0..255,
 *   S3's own two volumes, AudioBackend_SetVolumeSeparate) and its playback rate;
 * - big samples (a mod's music, 15-20 MB each) streamed: S3 keeps their first 32 KB, a loader thread reads the rest
 *   from the file into a 64 KB ring per voice as it plays (AudioBackend_PlaySampleStreamed);
 * - the "CD" music: MUSIC/TrackNN.ogg beside default.xbe, decoded by stb_vorbis as it plays (as upstream's miniaudio
 *   backend, which plays the same files);
 * - the Smacker cut scenes' sound: what the player writes is queued and played at the film's rate.
 * Everything the game thread changes is under one lock, held only for a few field writes. */
/* XBX_NO_REDIRECT: given for all of xbox/src by tools/build.py (the header is force-included before this file) */
#include "xbox_dethrace.h"

#include "harness/audio.h"
#include "harness/config.h"

#include <xtl.h>
#include <dsound.h>

#define STB_VORBIS_NO_PUSHDATA_API
#include "stb/stb_vorbis.c"

#define OUT_RATE 48000
#define PACKET_FRAMES 1024
#define PACKETS 4
#define MAX_VOICES 64

/* A streamed sample (AudioBackend_PlaySampleStreamed) plays its first `resident` frames from memory and the rest
 * from a ring the loader thread fills from the file. Ring positions count "stream frames": the frames after the
 * resident part, lap after lap when it loops (lap_base = where the current lap's start is). */
#define RING_BYTES (64 * 1024)
#define LOAD_CHUNK (8 * 1024)

typedef struct tXbx_voice {
    int in_use;     /* allocated (AudioBackend_AllocateSampleTypeStruct) */
    int playing;
    const br_uint_8* data;
    int channels;
    int frames;
    int rate;       /* the sample's own rate */
    int play_rate;  /* the rate the game asks for (pitch) */
    int loop;
    unsigned long long pos; /* 48.16 frames: 16.16 in 32 bits would only reach 65535 frames */
    int vol_l;      /* 0..256 */
    int vol_r;
    int gen;        /* changes on every play and stop: the loader drops what it read for an older one */
    /* streamed */
    int streamed;
    int resident;          /* frames at data */
    br_uint_32 ring_head;  /* stream frames the loader has put in the ring */
    br_uint_32 ring_tail;  /* the oldest stream frame the mixer still needs */
    br_uint_32 lap_base;
    char path[160];
    long data_offset;
} tXbx_voice;

typedef struct tXbx_chunk {
    struct tXbx_chunk* next;
    int frames;
    int done;      /* frames played, 16.16 */
    short pcm[1];  /* stereo */
} tXbx_chunk;

typedef struct tXbx_stream {
    int bits;
    int channels;
    int rate;
    br_uint_32 frac;
    tXbx_chunk* head;
    tXbx_chunk* tail;
    struct tXbx_stream* next;
} tXbx_stream;

static tXbx_voice sVoices[MAX_VOICES];
static br_uint_8* sRing[MAX_VOICES]; /* a voice's ring, kept once it has streamed */
static tXbx_stream* sStreams;

/* the loader thread's own state per voice (not in tXbx_voice: allocating a voice clears that) */
static HANDLE sLoader;
static HANDLE sLoaderWake;
static HANDLE sLoadFile[MAX_VOICES]; /* NULL when closed */
static int sLoadGen[MAX_VOICES];
static int sLoadFrame[MAX_VOICES]; /* the next sample frame to read */
static int sGenCounter;            /* voices' gen numbers come from here (under sLock), never repeating */
static CRITICAL_SECTION sLock;
static int sStarted;
static float sMaster = 1.0f;

static LPDIRECTSOUND sDS;
static LPDIRECTSOUNDSTREAM sStream;
static short* sPcm[PACKETS];
static DWORD sStatus[PACKETS];
static HANDLE sDone[PACKETS];
static HANDLE sThread;
static volatile int sStop;

/* the music */
static stb_vorbis* sMusic;
static int sMusicChannels;
static int sMusicRate;
static int sMusicVolume = 255;
static volatile int sMusicPlaying;
static short sMusicBuf[4096 * 2];
static int sMusicHave;        /* frames in sMusicBuf */
static br_uint_32 sMusicPos;  /* 16.16 frames into sMusicBuf */

static int sMix[PACKET_FRAMES * 2];

static int sLimiterGain = 65536; /* 16.16 */

/* ---------------------------------------------------------------- mixing */

static void mix_voice(tXbx_voice* v, int frames) {
    br_uint_32 step = (br_uint_32)(((unsigned long long)v->play_rate << 16) / OUT_RATE);
    unsigned long long end = (unsigned long long)v->frames << 16;
    int* out = sMix;
    int vl = v->vol_l;
    int vr = v->vol_r;
    int i;

    if (step == 0) {
        step = 1;
    }
    for (i = 0; i < frames; i++) {
        int f;
        if (v->pos >= end) {
            if (!v->loop || v->frames == 0) {
                v->playing = 0;
                return;
            }
            v->pos -= end;
            if (v->pos >= end) {
                v->pos = 0;
            }
        }
        f = (int)(v->pos >> 16);
        if (v->channels == 2) {
            out[0] += (((int)v->data[f * 2] - 128) << 8) * vl >> 8;
            out[1] += (((int)v->data[f * 2 + 1] - 128) << 8) * vr >> 8;
        } else {
            int s = ((int)v->data[f] - 128) << 8;
            out[0] += s * vl >> 8;
            out[1] += s * vr >> 8;
        }
        out += 2;
        v->pos += step;
    }
}

/* As mix_voice, the frames past the resident part coming from the ring. When the loader is behind, the voice
 * waits (silent, not moving on) rather than skipping. */
static void mix_streamed_voice(tXbx_voice* v, int index, int frames) {
    br_uint_32 step = (br_uint_32)(((unsigned long long)v->play_rate << 16) / OUT_RATE);
    unsigned long long end = (unsigned long long)v->frames << 16;
    br_uint_32 ring_mask = RING_BYTES / v->channels - 1;
    const br_uint_8* ring = sRing[index];
    int* out = sMix;
    int vl = v->vol_l;
    int vr = v->vol_r;
    int i;

    if (step == 0) {
        step = 1;
    }
    for (i = 0; i < frames; i++) {
        const br_uint_8* p;
        int f;
        if (v->pos >= end) {
            if (!v->loop) {
                v->playing = 0;
                v->gen = ++sGenCounter;
                return;
            }
            v->pos -= end;
            if (v->pos >= end) {
                v->pos = 0;
            }
            v->lap_base += (br_uint_32)(v->frames - v->resident);
        }
        f = (int)(v->pos >> 16);
        if (f < v->resident) {
            p = v->data + f * v->channels;
        } else {
            br_uint_32 s = v->lap_base + (br_uint_32)(f - v->resident);
            if ((int)(s - v->ring_head) >= 0) {
                break;
            }
            v->ring_tail = s;
            p = ring + (s & ring_mask) * v->channels;
        }
        if (v->channels == 2) {
            out[0] += (((int)p[0] - 128) << 8) * vl >> 8;
            out[1] += (((int)p[1] - 128) << 8) * vr >> 8;
        } else {
            int s = ((int)p[0] - 128) << 8;
            out[0] += s * vl >> 8;
            out[1] += s * vr >> 8;
        }
        out += 2;
        v->pos += step;
    }
    if ((int)(v->pos >> 16) < v->resident) {
        v->ring_tail = v->lap_base;
    }
}

static void mix_streams(int frames) {
    tXbx_stream* s;

    for (s = sStreams; s != NULL; s = s->next) {
        br_uint_32 step = (br_uint_32)(((unsigned long long)s->rate << 16) / OUT_RATE);
        int* out = sMix;
        int i;

        for (i = 0; i < frames && s->head != NULL; i++) {
            tXbx_chunk* c = s->head;
            int f = c->done >> 16;
            out[0] += c->pcm[f * 2];
            out[1] += c->pcm[f * 2 + 1];
            out += 2;
            c->done += step;
            if ((c->done >> 16) >= c->frames) {
                s->head = c->next;
                if (s->head == NULL) {
                    s->tail = NULL;
                }
                free(c);
            }
        }
    }
}

static void mix_music(int frames) {
    br_uint_32 step;
    int* out = sMix;
    int vol = sMusicVolume;
    int i;

    if (sMusic == NULL || !sMusicPlaying) {
        return;
    }
    step = (br_uint_32)(((unsigned long long)sMusicRate << 16) / OUT_RATE);
    for (i = 0; i < frames; i++) {
        int f;
        while ((int)(sMusicPos >> 16) >= sMusicHave) {
            sMusicPos -= (br_uint_32)sMusicHave << 16;
            sMusicHave = stb_vorbis_get_samples_short_interleaved(sMusic, 2, sMusicBuf, 4096 * 2);
            if (sMusicHave <= 0) {
                sMusicHave = 0;
                sMusicPos = 0;
                sMusicPlaying = 0;
                return;
            }
        }
        f = sMusicPos >> 16;
        out[0] += sMusicBuf[f * 2] * vol >> 8;
        out[1] += sMusicBuf[f * 2 + 1] * vol >> 8;
        out += 2;
        sMusicPos += step;
    }
}

/* the port's menu is open: silence, and nothing moves on */
static volatile int sPaused;

void xbx_audio_pause(int paused) {
    sPaused = paused;
}

static void fill(short* pcm, int frames) {
    int i;
    int master = (int)(sMaster * 256.0f);

    if (sPaused) {
        memset(pcm, 0, sizeof(short) * 2 * frames);
        return;
    }
    memset(sMix, 0, sizeof(int) * 2 * frames);
    EnterCriticalSection(&sLock);
    for (i = 0; i < MAX_VOICES; i++) {
        if (sVoices[i].in_use && sVoices[i].playing) {
            if (sVoices[i].streamed) {
                mix_streamed_voice(&sVoices[i], i, frames);
            } else {
                mix_voice(&sVoices[i], frames);
            }
        }
    }
    mix_streams(frames);
    mix_music(frames);
    LeaveCriticalSection(&sLock);
    /* Several full-volume sounds at once go well past 16 bits: rather than clip them, a peak limiter takes the
     * gain down at once to fit and lets it come back over ~170 ms. */
    for (i = 0; i < frames; i++) {
        int l = sMix[2 * i] * master >> 8;
        int r = sMix[2 * i + 1] * master >> 8;
        int peak = l < 0 ? -l : l;
        if ((r < 0 ? -r : r) > peak) {
            peak = r < 0 ? -r : r;
        }
        if ((int)(((long long)peak * sLimiterGain) >> 16) > 32000) {
            sLimiterGain = (int)(((long long)32000 << 16) / peak);
        }
        l = (int)(((long long)l * sLimiterGain) >> 16);
        r = (int)(((long long)r * sLimiterGain) >> 16);
        if (sLimiterGain < 65536) {
            sLimiterGain += ((65536 - sLimiterGain) >> 13) + 1;
        }
        pcm[2 * i] = (short)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
        pcm[2 * i + 1] = (short)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
}

static void submit(int k) {
    XMEDIAPACKET packet;

    memset(&packet, 0, sizeof(packet));
    packet.pvBuffer = sPcm[k];
    packet.dwMaxSize = PACKET_FRAMES * 4;
    packet.pdwStatus = &sStatus[k];
    packet.hCompletionEvent = sDone[k];
    sStatus[k] = XMEDIAPACKET_STATUS_PENDING;
    IDirectSoundStream_Process(sStream, &packet, NULL);
}

static DWORD WINAPI mixer_thread(LPVOID unused) {
    int next = 0;
    int k;

    (void)unused;
    for (k = 0; k < PACKETS; k++) {
        fill(sPcm[k], PACKET_FRAMES);
        submit(k);
    }
    while (!sStop) {
        WaitForSingleObject(sDone[next], 5);
        DirectSoundDoWork();
        while (sStatus[next] != XMEDIAPACKET_STATUS_PENDING && !sStop) {
            fill(sPcm[next], PACKET_FRAMES);
            submit(next);
            next = (next + 1) % PACKETS;
        }
    }
    return 0;
}


/* ---------------------------------------------------------------- the loader of streamed samples */

/* Tops up one streamed voice's ring from its file; 1 when it read something. Reads happen outside the lock, into
 * the part of the ring the mixer is done with; what was read is only handed over if the voice is still playing the
 * same sound. */
static void close_load_file(int i) {
    if (sLoadFile[i] != NULL) {
        CloseHandle(sLoadFile[i]);
        sLoadFile[i] = NULL;
    }
}

static void seek_load_file(int i, long offset) {
    SetFilePointer(sLoadFile[i], offset, NULL, FILE_BEGIN);
}

static int load_voice(int i) {
    tXbx_voice snap;
    br_uint_32 ring_frames, free_frames, at;
    int n, got, frame_bytes, used;
    DWORD read;
    char native[200];

    EnterCriticalSection(&sLock);
    snap = sVoices[i];
    LeaveCriticalSection(&sLock);
    if (!snap.in_use || !snap.playing || !snap.streamed) {
        close_load_file(i);
        return 0;
    }
    if (sLoadFile[i] == NULL || sLoadGen[i] != snap.gen) {
        HANDLE h = INVALID_HANDLE_VALUE;
        close_load_file(i);
        sLoadGen[i] = snap.gen;
        sLoadFrame[i] = snap.resident;
        if (xbx_native_path(snap.path, native, sizeof(native))) {
            h = CreateFileA(native, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN,
                NULL);
        }
        if (h == INVALID_HANDLE_VALUE) {
            xbx_log("dethrace-x: can't stream %s\n", snap.path);
            EnterCriticalSection(&sLock);
            if (sVoices[i].gen == snap.gen) {
                sVoices[i].playing = 0;
            }
            LeaveCriticalSection(&sLock);
            return 0;
        }
        sLoadFile[i] = h;
        seek_load_file(i, snap.data_offset + (long)snap.resident * snap.channels);
    }
    frame_bytes = snap.channels;
    ring_frames = RING_BYTES / frame_bytes;
    used = (int)(snap.ring_head - snap.ring_tail);
    if (used < 0) {
        used = 0; /* the mixer is waiting at the start of the next lap for this one's end */
    }
    free_frames = ring_frames - (br_uint_32)used;
    if (free_frames < LOAD_CHUNK / frame_bytes) {
        return 0;
    }
    if (sLoadFrame[i] >= snap.frames) {
        if (!snap.loop) {
            return 0; /* all read: the mixer ends it */
        }
        sLoadFrame[i] = snap.resident;
        seek_load_file(i, snap.data_offset + (long)snap.resident * snap.channels);
    }
    at = snap.ring_head & (ring_frames - 1);
    n = LOAD_CHUNK / frame_bytes;
    if (n > snap.frames - sLoadFrame[i]) {
        n = snap.frames - sLoadFrame[i];
    }
    if ((br_uint_32)n > ring_frames - at) {
        n = (int)(ring_frames - at);
    }
    if (!ReadFile(sLoadFile[i], sRing[i] + at * frame_bytes, (DWORD)(n * frame_bytes), &read, NULL) || read == 0) {
        sLoadFrame[i] = snap.frames; /* short file: treat as its end */
        return 0;
    }
    got = (int)read / frame_bytes;
    sLoadFrame[i] += got;
    EnterCriticalSection(&sLock);
    if (sVoices[i].gen == snap.gen) {
        sVoices[i].ring_head += (br_uint_32)got;
    }
    LeaveCriticalSection(&sLock);
    return 1;
}

static DWORD WINAPI loader_thread(LPVOID unused) {
    (void)unused;
    while (!sStop) {
        int i, busy = 0;
        for (i = 0; i < MAX_VOICES; i++) {
            if (sRing[i] != NULL) {
                busy |= load_voice(i);
            }
        }
        if (!busy) {
            WaitForSingleObject(sLoaderWake, 10);
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- the backend */

tAudioBackend_error_code AudioBackend_Init(void) {
    WAVEFORMATEX format;
    DSSTREAMDESC desc;
    int k;

    if (sStarted) {
        return eAB_success;
    }
    InitializeCriticalSection(&sLock);
    if (FAILED(DirectSoundCreate(NULL, &sDS, NULL))) {
        xbx_log("dethrace-x: no DirectSound\n");
        return eAB_error;
    }
    memset(&format, 0, sizeof(format));
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 2;
    format.nSamplesPerSec = OUT_RATE;
    format.wBitsPerSample = 16;
    format.nBlockAlign = 4;
    format.nAvgBytesPerSec = OUT_RATE * 4;
    memset(&desc, 0, sizeof(desc));
    desc.dwMaxAttachedPackets = PACKETS;
    desc.lpwfxFormat = &format;
    if (FAILED(DirectSoundCreateStream(&desc, &sStream))) {
        xbx_log("dethrace-x: no DirectSound stream\n");
        return eAB_error;
    }
    for (k = 0; k < PACKETS; k++) {
        sPcm[k] = (short*)XPhysicalAlloc(PACKET_FRAMES * 4, MAXULONG_PTR, 0, PAGE_READWRITE);
        sDone[k] = CreateEvent(NULL, FALSE, FALSE, NULL);
        if (sPcm[k] == NULL || sDone[k] == NULL) {
            return eAB_error;
        }
        memset(sPcm[k], 0, PACKET_FRAMES * 4);
        sStatus[k] = XMEDIAPACKET_STATUS_SUCCESS;
    }
    sMaster = harness_game_config.volume_multiplier;
    sStop = 0;
    sThread = CreateThread(NULL, 64 * 1024, mixer_thread, NULL, 0, NULL);
    if (sThread == NULL) {
        return eAB_error;
    }
    SetThreadPriority(sThread, THREAD_PRIORITY_ABOVE_NORMAL);
    sLoaderWake = CreateEvent(NULL, FALSE, FALSE, NULL);
    sLoader = CreateThread(NULL, 16 * 1024, loader_thread, NULL, 0, NULL);
    if (sLoaderWake == NULL || sLoader == NULL) {
        return eAB_error;
    }
    SetThreadPriority(sLoader, THREAD_PRIORITY_ABOVE_NORMAL);
    sStarted = 1;
    xbx_log("dethrace-x: audio %d Hz\n", OUT_RATE);
    return eAB_success;
}

void AudioBackend_UnInit(void) {
    if (!sStarted) {
        return;
    }
    sStop = 1;
    WaitForSingleObject(sThread, INFINITE);
    CloseHandle(sThread);
    sThread = NULL;
    SetEvent(sLoaderWake);
    WaitForSingleObject(sLoader, INFINITE);
    CloseHandle(sLoader);
    sLoader = NULL;
    sStarted = 0;
}

static void music_close(void) {
    if (sMusic != NULL) {
        stb_vorbis_close(sMusic);
        sMusic = NULL;
    }
    sMusicPlaying = 0;
}

/* MUSIC/TrackNN.ogg beside default.xbe: the working directory can be its game\ folder (OS_GetWorkingDirectory), so
 * fall back to the absolute D:\MUSIC path, which is always the folder default.xbe was started from. */
static void music_path(char* out, size_t size, int track) {
    snprintf(out, size, "MUSIC/Track%02d.ogg", track);
    if (access(out, F_OK) != 0) {
        snprintf(out, size, "D:\\MUSIC/Track%02d.ogg", track);
    }
}

tAudioBackend_error_code AudioBackend_InitCDA(void) {
    char path[64];

    music_path(path, sizeof(path), 2);
    if (access(path, F_OK) == -1) {
        return eAB_error;
    }
    return eAB_success;
}

void AudioBackend_UnInitCDA(void) {
    AudioBackend_StopCDA();
}

tAudioBackend_error_code AudioBackend_StopCDA(void) {
    if (!sStarted) {
        return eAB_success;
    }
    EnterCriticalSection(&sLock);
    music_close();
    LeaveCriticalSection(&sLock);
    return eAB_success;
}

tAudioBackend_error_code AudioBackend_PlayCDA(int track) {
    char path[64];
    stb_vorbis* v;
    stb_vorbis_info info;
    int err = 0;

    if (!sStarted) {
        return eAB_error;
    }
    music_path(path, sizeof(path), track);
    if (access(path, F_OK) == -1) {
        return eAB_error;
    }
    AudioBackend_StopCDA();
    v = stb_vorbis_open_filename(path, &err, NULL);
    if (v == NULL) {
        xbx_log("dethrace-x: can't play %s (%d)\n", path, err);
        return eAB_error;
    }
    info = stb_vorbis_get_info(v);
    EnterCriticalSection(&sLock);
    sMusic = v;
    sMusicChannels = info.channels;
    sMusicRate = (int)info.sample_rate;
    sMusicHave = 0;
    sMusicPos = 0;
    sMusicPlaying = 1;
    LeaveCriticalSection(&sLock);
    return eAB_success;
}

int AudioBackend_CDAIsPlaying(void) {
    return sMusic != NULL && sMusicPlaying;
}

tAudioBackend_error_code AudioBackend_SetCDAVolume(int volume) {
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 255) {
        volume = 255;
    }
    sMusicVolume = volume;
    return eAB_success;
}

void* AudioBackend_AllocateSampleTypeStruct(void) {
    int i;

    if (!sStarted) {
        InitializeCriticalSection(&sLock);
    }
    EnterCriticalSection(&sLock);
    for (i = 0; i < MAX_VOICES; i++) {
        if (!sVoices[i].in_use) {
            memset(&sVoices[i], 0, sizeof(sVoices[i]));
            sVoices[i].in_use = 1;
            sVoices[i].vol_l = 256;
            sVoices[i].vol_r = 256;
            LeaveCriticalSection(&sLock);
            return &sVoices[i];
        }
    }
    LeaveCriticalSection(&sLock);
    xbx_log("dethrace-x: out of voices\n");
    return NULL;
}

/* The voices are a static array, so S3 hands them back here instead of freeing them */
void xbx_audio_free_voice(void* type_struct_sample) {
    tXbx_voice* v = (tXbx_voice*)type_struct_sample;

    if (v == NULL) {
        return;
    }
    EnterCriticalSection(&sLock);
    v->playing = 0;
    v->play_rate = 0;
    v->gen = ++sGenCounter;
    v->in_use = 0;
    LeaveCriticalSection(&sLock);
}

tAudioBackend_error_code AudioBackend_PlaySample(void* type_struct_sample, int channels, void* data, int size, int rate,
    int loop) {
    tXbx_voice* v = (tXbx_voice*)type_struct_sample;

    if (v == NULL || !sStarted) {
        return eAB_error;
    }
    EnterCriticalSection(&sLock);
    v->data = (const br_uint_8*)data;
    v->channels = channels == 2 ? 2 : 1;
    v->frames = size / v->channels;
    v->rate = rate;
    if (v->play_rate == 0) {
        v->play_rate = rate;
    }
    v->loop = loop;
    v->pos = 0;
    v->streamed = 0;
    v->gen = ++sGenCounter;
    v->playing = 1;
    LeaveCriticalSection(&sLock);
    return eAB_success;
}

/* long samples (music, speech) are streamed from disk */
int AudioBackend_CanStreamSamples(void) {
    return 1;
}

tAudioBackend_error_code AudioBackend_PlaySampleStreamed(void* type_struct_sample, int channels, void* resident,
    int resident_size, int size, int rate, int loop, const char* path, long data_offset) {
    tXbx_voice* v = (tXbx_voice*)type_struct_sample;
    int index;

    if (v == NULL || !sStarted || strlen(path) >= sizeof(v->path)) {
        return eAB_error;
    }
    index = (int)(v - sVoices);
    if (sRing[index] == NULL) {
        sRing[index] = (br_uint_8*)malloc(RING_BYTES);
        if (sRing[index] == NULL) {
            return eAB_error;
        }
    }
    EnterCriticalSection(&sLock);
    v->data = (const br_uint_8*)resident;
    v->channels = channels == 2 ? 2 : 1;
    v->frames = size / v->channels;
    v->resident = resident_size / v->channels;
    v->rate = rate;
    if (v->play_rate == 0) {
        v->play_rate = rate;
    }
    v->loop = loop;
    v->pos = 0;
    v->streamed = 1;
    v->ring_head = 0;
    v->ring_tail = 0;
    v->lap_base = 0;
    strcpy(v->path, path);
    v->data_offset = data_offset;
    v->gen = ++sGenCounter;
    v->playing = 1;
    LeaveCriticalSection(&sLock);
    SetEvent(sLoaderWake);
    xbx_log("dethrace-x: streaming %s (%d KB, %d Hz%s)\n", path, size / 1024, rate, loop ? ", looped" : "");
    return eAB_success;
}

int AudioBackend_SoundIsPlaying(void* type_struct_sample) {
    tXbx_voice* v = (tXbx_voice*)type_struct_sample;
    return v != NULL && v->playing;
}

tAudioBackend_error_code AudioBackend_StopSample(void* type_struct_sample) {
    tXbx_voice* v = (tXbx_voice*)type_struct_sample;

    if (v == NULL) {
        return eAB_error;
    }
    EnterCriticalSection(&sLock);
    v->playing = 0;
    v->play_rate = 0;
    v->gen = ++sGenCounter;
    LeaveCriticalSection(&sLock);
    return eAB_success;
}

/* S3 tries this first: its own left and right volumes (0..255) */
tAudioBackend_error_code AudioBackend_SetVolumeSeparate(void* type_struct_sample, int left_volume, int right_volume) {
    tXbx_voice* v = (tXbx_voice*)type_struct_sample;

    if (v == NULL) {
        return eAB_error;
    }
    if (left_volume < 0) {
        left_volume = 0;
    }
    if (right_volume < 0) {
        right_volume = 0;
    }
    v->vol_l = left_volume > 255 ? 256 : left_volume;
    v->vol_r = right_volume > 255 ? 256 : right_volume;
    return eAB_success;
}

tAudioBackend_error_code AudioBackend_SetVolume(void* type_struct_sample, int volume) {
    tXbx_voice* v = (tXbx_voice*)type_struct_sample;
    int g;

    if (v == NULL) {
        return eAB_error;
    }
    g = volume * 256 / 510;
    v->vol_l = g;
    v->vol_r = g;
    return eAB_success;
}

tAudioBackend_error_code AudioBackend_SetPan(void* type_struct_sample, int pan) {
    (void)type_struct_sample;
    (void)pan;
    return eAB_success;
}

tAudioBackend_error_code AudioBackend_SetFrequency(void* type_struct_sample, int original_rate, int new_rate) {
    tXbx_voice* v = (tXbx_voice*)type_struct_sample;

    (void)original_rate;
    if (v == NULL) {
        return eAB_error;
    }
    v->play_rate = new_rate > 0 ? new_rate : original_rate;
    return eAB_success;
}

/* ---------------------------------------------------------------- the cut scenes' sound */

tAudioBackend_stream* AudioBackend_StreamOpen(int bit_depth, int channels, unsigned int sample_rate) {
    tXbx_stream* s;

    if (!sStarted || (bit_depth != 8 && bit_depth != 16) || channels < 1 || channels > 2) {
        return NULL;
    }
    s = (tXbx_stream*)calloc(1, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }
    s->bits = bit_depth;
    s->channels = channels;
    s->rate = (int)sample_rate;
    EnterCriticalSection(&sLock);
    s->next = sStreams;
    sStreams = s;
    LeaveCriticalSection(&sLock);
    return s;
}

tAudioBackend_error_code AudioBackend_StreamWrite(tAudioBackend_stream* stream_handle, const unsigned char* data,
    unsigned long size) {
    tXbx_stream* s = (tXbx_stream*)stream_handle;
    int frame_bytes;
    int frames;
    tXbx_chunk* c;
    int i;

    if (s == NULL) {
        return eAB_error;
    }
    frame_bytes = s->channels * s->bits / 8;
    frames = (int)(size / frame_bytes);
    if (frames <= 0) {
        return eAB_success;
    }
    c = (tXbx_chunk*)malloc(sizeof(tXbx_chunk) + sizeof(short) * 2 * frames);
    if (c == NULL) {
        return eAB_error;
    }
    c->next = NULL;
    c->frames = frames;
    c->done = 0;
    for (i = 0; i < frames; i++) {
        int l, r;
        if (s->bits == 8) {
            l = ((int)data[i * s->channels] - 128) << 8;
            r = s->channels == 2 ? ((int)data[i * 2 + 1] - 128) << 8 : l;
        } else {
            const short* p = (const short*)data;
            l = p[i * s->channels];
            r = s->channels == 2 ? p[i * 2 + 1] : l;
        }
        c->pcm[i * 2] = (short)l;
        c->pcm[i * 2 + 1] = (short)r;
    }
    EnterCriticalSection(&sLock);
    if (s->tail != NULL) {
        s->tail->next = c;
    } else {
        s->head = c;
    }
    s->tail = c;
    LeaveCriticalSection(&sLock);
    return eAB_success;
}

tAudioBackend_error_code AudioBackend_StreamClose(tAudioBackend_stream* stream_handle) {
    tXbx_stream* s = (tXbx_stream*)stream_handle;
    tXbx_stream** pp;
    tXbx_chunk* c;

    if (s == NULL) {
        return eAB_error;
    }
    EnterCriticalSection(&sLock);
    for (pp = &sStreams; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == s) {
            *pp = s->next;
            break;
        }
    }
    LeaveCriticalSection(&sLock);
    while ((c = s->head) != NULL) {
        s->head = c->next;
        free(c);
    }
    free(s);
    return eAB_success;
}
