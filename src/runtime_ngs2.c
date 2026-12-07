/* libSceNgs2, the PS4 voice mixer, as Dynasty Warriors 8's sound engine (KTSL2) uses it.
 *
 * DW8 builds sampler (0x1000: "Stream" 8 voices, "Movie" 1, "Sfx" 128), submixer (0x2000
 * "DuckingTrig"), reverb (0x2001 "Reverb" 2), custom (0x4002 "DuckingComp", "MultiFx": its own
 * compressor/EQ modules) and two mastering racks (0x3000: 1 channel for the pad speaker,
 * 6 channels for the speakers). Routing seen in the game (UC_NGS2_TRACE=1):
 *   Sfx/Stream -> MultiFx, Reverb 0 -> MultiFx, Reverb 1 / DuckingTrig -> DuckingComp,
 *   DuckingComp -> MultiFx -> Mastering (6 ch) -> render buffer 0 (8 ch float)
 * Each SystemRender call mixes one grain (256 samples at 48 kHz):
 *   - sampler voices decode their waveform blocks (ATRAC9 through LibAtrac9, or PCM), resample
 *     for pitch/sample rate, fade out on a stop, and end (state flags 0) when their blocks run out
 *     (DW8 refills its music streams by watching which block plays: VoiceGetState's userData);
 *   - every voice sends its output through its ports (channel matrix x port volume) into the
 *     voices patched to them; non-sampler voices run after all their sources (dependency order);
 *   - submixer and custom racks pass their input through (the game's compressor/EQ modules are
 *     not run), reverb outputs nothing yet (dry mix), the ducking trigger bus is a side chain
 *     only (its input would be heard twice);
 *   - mastering voices write the render buffers: the one whose channel count fits each buffer.
 * Envelopes, filters, distortion and port delays are accepted and not applied yet.
 *
 * Constants from the game's own calls (tools/disasm.py, UC_NGS2_TRACE): voice parameters 1..7
 * (matrix levels, port volume, port matrix, port delay, patch, event, callback); sampler
 * 0x10000000 + (setup, waveform blocks, address, frame offset, exit loop, pitch, envelope,
 * distortion, user FX, peak meter, filter, number of filters); setups of the other racks:
 * submixer 0x20000000, reverb 0x20010000, custom 0x40020000, mastering 0x30000000 (first word:
 * channels); events play 0, stop 1, immediate stop 2, kill 3, pause 4, resume 5; state flags in
 * use 1, playing 2, paused 4, stopped 8; waveform types PCM I16 0x12, F32 0x18, ATRAC9 0x40. */
#define _GNU_SOURCE
#include "runtime.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "third_party/LibAtrac9/C/src/libatrac9.h"

enum {
    ERR_INVALID_OUT_ADDRESS=(int32_t)0x804A0053, ERR_INVALID_HANDLE=(int32_t)0x804A0200,
    ERR_INVALID_BUFFER_INFO=(int32_t)0x804A0206, ERR_INVALID_SYSTEM_HANDLE=(int32_t)0x804A0230,
    ERR_INVALID_RACK_ID=(int32_t)0x804A0260, ERR_INVALID_RACK_HANDLE=(int32_t)0x804A0261,
    ERR_INVALID_VOICE_HANDLE=(int32_t)0x804A0300, ERR_INVALID_VOICE_INDEX=(int32_t)0x804A0302,
    ERR_INVALID_EVENT_TYPE=(int32_t)0x804A0303, ERR_INVALID_NUM_WAVEFORM_BLOCKS=(int32_t)0x804A0151,
};
enum { RACK_SAMPLER=0x1000, RACK_SUBMIXER=0x2000, RACK_REVERB=0x2001, RACK_EQ=0x2002,
       RACK_MASTERING=0x3000 };
enum { STATE_IN_USE=1, STATE_PLAYING=2, STATE_PAUSED=4, STATE_STOPPED=8 };
enum { PARAM_MATRIX_LEVELS=1, PARAM_PORT_VOLUME=2, PARAM_PORT_MATRIX=3, PARAM_PORT_DELAY=4,
       PARAM_PATCH=5, PARAM_EVENT=6, PARAM_CALLBACK=7,
       SAMPLER_SETUP=0x10000000, SAMPLER_WAVEFORM_BLOCKS=0x10000001, SAMPLER_WAVEFORM_ADDRESS=0x10000002,
       SAMPLER_FRAME_OFFSET=0x10000003, SAMPLER_EXIT_LOOP=0x10000004, SAMPLER_PITCH=0x10000005,
       SUBMIXER_SETUP=0x20000000, REVERB_SETUP=0x20010000, MASTERING_SETUP=0x30000000,
       CUSTOM_SETUP=0x40020000 };
enum { EVENT_PLAY=0, EVENT_STOP=1, EVENT_STOP_IMMEDIATE=2, EVENT_KILL=3, EVENT_PAUSE=4, EVENT_RESUME=5 };
enum { WAVE_I16L=0x12, WAVE_I16B=0x13, WAVE_I24L=0x14, WAVE_I24B=0x15, WAVE_F32L=0x18, WAVE_F32B=0x19,
       WAVE_AT9=0x40 };
enum { MAX_BLOCKS=64, MAX_PORTS=8, MAX_CHANNELS=8, MAX_MATRICES=4, MAX_GRAIN=1024,
       RELEASE_SAMPLES=480 /* 10 ms fade on a stop */,
       SYSTEM_MAGIC=0x53324e47, RACK_MAGIC=0x52324e47, VOICE_MAGIC=0x56324e47 };

typedef struct {   /* SceNgs2ContextBufferInfo */
    void *host_buffer;
    uint64_t host_buffer_size;
    uint64_t reserved[5];
    uint64_t user_data;
} BufferInfo;
typedef struct {   /* SceNgs2RenderBufferInfo */
    void *buffer;
    uint64_t size;
    uint32_t waveform_type, channels;
} RenderBufferInfo;
typedef struct {   /* SceNgs2VoiceParamHeader */
    uint16_t size;
    int16_t next;
    uint32_t id;
} ParamHeader;
typedef struct {   /* SceNgs2WaveformBlock */
    uint32_t data_offset, data_size, repeats, skip_samples, samples, reserved;
    uint64_t user_data;
} WaveformBlock;
typedef struct {   /* SceNgs2VoicePortInfo */
    int32_t matrix_id;
    float volume;
    uint32_t delay_samples, dest_input;
    uint64_t dest_handle;
} PortInfo;

typedef struct Block {
    const uint8_t *data;
    WaveformBlock block;
} Block;
struct System;
typedef struct Voice {
    uint32_t magic, index;
    struct Rack *rack;
    uint32_t flags;
    uint32_t channels;              /* sampler: the waveform's; others: their setup's */
    PortInfo ports[MAX_PORTS];
    float matrix[MAX_MATRICES][MAX_CHANNELS*MAX_CHANNELS];
    uint32_t matrix_levels[MAX_MATRICES];
    /* mixing, per grain */
    float in[MAX_CHANNELS][MAX_GRAIN], out[MAX_CHANNELS][MAX_GRAIN];
    int has_input, processed, waiting;
    /* sampler */
    uint32_t waveform_type, sample_rate;
    unsigned char at9_config[4];
    void *at9;
    Atrac9CodecInfo at9_info;
    float pitch;
    Block queue[MAX_BLOCKS];
    uint32_t queued, repeat;
    double position;                /* samples of queue[0] already played */
    uint64_t decoded_samples, decoded_bytes, current_user_data;
    const void *current_data;
    /* sampler decoding: position inside queue[0] and the decoded frame */
    uint32_t byte_pos, frame_in_superframe, skipped;
    int16_t frame[256*MAX_CHANNELS];
    uint32_t frame_len, frame_pos;
    float cur[MAX_CHANNELS], next[MAX_CHANNELS];
    double frac;
    int primed, ended;
    uint32_t release_left;
    int streaming;                  /* fed by appended blocks (music, dialogue) */
    uint32_t starved;               /* grains played without data */
} Voice;
typedef struct Rack {
    uint32_t magic, id;
    struct System *system;
    BufferInfo buffer;
    uint32_t voice_count;
    Voice *voices;
    struct Rack *next;
    int side_chain;                 /* output not heard (DW8's ducking trigger bus) */
    char name[16];
} Rack;
typedef struct System {
    uint32_t magic;
    BufferInfo buffer;
    uint32_t grain, sample_rate;
    pthread_mutex_t lock;
    Rack *racks;
    uint64_t renders;
    char name[16];
} System;

static size_t systems_created, racks_created, voice_events, blocks_queued, blocks_played, renders,
              decode_errors, voices_mixed;
static int unknown_logged;

static System *system_of(uint64_t handle) {
    System *s=(System *)(uintptr_t)handle;
    return s && s->magic==SYSTEM_MAGIC ? s : NULL;
}
static Rack *rack_of(uint64_t handle) {
    Rack *r=(Rack *)(uintptr_t)handle;
    return r && r->magic==RACK_MAGIC ? r : NULL;
}
static Voice *voice_of(uint64_t handle) {
    Voice *v=(Voice *)(uintptr_t)handle;
    return v && v->magic==VOICE_MAGIC ? v : NULL;
}

static ABI int32_t system_query_buffer_size(const void *option,BufferInfo *out) {
    (void)option;
    if (!out) return ERR_INVALID_OUT_ADDRESS;
    memset(out,0,sizeof(*out));
    out->host_buffer_size=16384; /* the game allocates it; this port keeps its state on the host */
    return 0;
}
static ABI int32_t system_create(const uint8_t *option,const BufferInfo *buffer,uint64_t *out) {
    if (!out) return ERR_INVALID_OUT_ADDRESS;
    if (!buffer || !buffer->host_buffer) return ERR_INVALID_BUFFER_INFO;
    System *s=calloc(1,sizeof(*s));
    if (!s) return ERR_INVALID_BUFFER_INFO;
    s->magic=SYSTEM_MAGIC; s->buffer=*buffer; s->grain=256; s->sample_rate=48000;
    if (option) {
        uint32_t grain, rate;
        memcpy(s->name,option+8,15);
        memcpy(&grain,option+32,4); memcpy(&rate,option+36,4);
        if (grain) s->grain=grain;
        if (rate) s->sample_rate=rate;
    }
    if (s->grain>MAX_GRAIN) s->grain=MAX_GRAIN;
    pthread_mutex_init(&s->lock,NULL);
    *out=(uint64_t)(uintptr_t)s;
    ++systems_created;
    printf("Runtime: Ngs2 system \"%s\": %u samples per grain, %u Hz\n",s->name,s->grain,s->sample_rate);
    return 0;
}
static void release_decoder(Voice *v) {
    if (v->at9) { Atrac9ReleaseHandle(v->at9); v->at9=NULL; }
}
static ABI int32_t system_destroy(uint64_t handle,BufferInfo *out) {
    System *s=system_of(handle);
    if (!s) return ERR_INVALID_SYSTEM_HANDLE;
    if (out) *out=s->buffer;
    pthread_mutex_lock(&s->lock);
    for (Rack *r=s->racks,*next;r;r=next) {
        next=r->next;
        for (uint32_t i=0;i<r->voice_count;++i) release_decoder(&r->voices[i]);
        r->magic=0; free(r->voices); free(r);
    }
    pthread_mutex_unlock(&s->lock);
    pthread_mutex_destroy(&s->lock);
    s->magic=0; free(s);
    return 0;
}

static ABI int32_t rack_query_buffer_size(uint32_t id,const void *option,BufferInfo *out) {
    (void)option;
    if (!out) return ERR_INVALID_OUT_ADDRESS;
    if ((id>>12)<1 || (id>>12)>4) return ERR_INVALID_RACK_ID;
    memset(out,0,sizeof(*out));
    out->host_buffer_size=16384;
    return 0;
}
static ABI int32_t rack_create(uint64_t system,uint32_t id,const uint8_t *option,const BufferInfo *buffer,uint64_t *out) {
    System *s=system_of(system);
    if (!s) return ERR_INVALID_SYSTEM_HANDLE;
    if (!out) return ERR_INVALID_OUT_ADDRESS;
    if ((id>>12)<1 || (id>>12)>4) return ERR_INVALID_RACK_ID;
    if (!buffer || !buffer->host_buffer) return ERR_INVALID_BUFFER_INFO;
    uint32_t voices=1;
    Rack *r=calloc(1,sizeof(*r));
    if (!r) return ERR_INVALID_BUFFER_INFO;
    if (option) {
        uint32_t n; memcpy(&n,option+32,4);
        if (n) voices=n;
        memcpy(r->name,option+8,15);
    }
    r->voices=calloc(voices,sizeof(Voice));
    if (!r->voices) { free(r); return ERR_INVALID_BUFFER_INFO; }
    r->magic=RACK_MAGIC; r->id=id; r->system=s; r->buffer=*buffer; r->voice_count=voices;
    r->side_chain=id==RACK_SUBMIXER && !strcmp(r->name,"DuckingTrig");
    for (uint32_t i=0;i<voices;++i) {
        Voice *v=&r->voices[i];
        v->magic=VOICE_MAGIC; v->index=i; v->rack=r; v->pitch=1.0f;
        v->sample_rate=s->sample_rate; v->channels=id==RACK_SAMPLER ? 1 : 2;
        for (int p=0;p<MAX_PORTS;++p) v->ports[p]=(PortInfo){.matrix_id=-1,.volume=1.0f};
    }
    pthread_mutex_lock(&s->lock);
    /* Appended: creation order is the routing order the game built (samplers last). */
    Rack **tail=&s->racks;
    while (*tail) tail=&(*tail)->next;
    *tail=r;
    pthread_mutex_unlock(&s->lock);
    *out=(uint64_t)(uintptr_t)r;
    ++racks_created;
    printf("Runtime: Ngs2 rack %#x \"%s\": %u voices (voice 0 handle %p)\n",id,r->name,voices,(void *)&r->voices[0]);
    return 0;
}
static ABI int32_t rack_destroy(uint64_t handle,BufferInfo *out) {
    Rack *r=rack_of(handle);
    if (!r) return ERR_INVALID_RACK_HANDLE;
    System *s=r->system;
    if (out) *out=r->buffer;
    pthread_mutex_lock(&s->lock);
    Rack **p=&s->racks;
    while (*p && *p!=r) p=&(*p)->next;
    if (*p) *p=r->next;
    /* Voices of other racks patched to this rack's voices lose that destination. */
    for (Rack *o=s->racks;o;o=o->next)
        for (uint32_t i=0;i<o->voice_count;++i)
            for (int k=0;k<MAX_PORTS;++k) {
                Voice *d=voice_of(o->voices[i].ports[k].dest_handle);
                if (d && d->rack==r) o->voices[i].ports[k].dest_handle=0;
            }
    for (uint32_t i=0;i<r->voice_count;++i) { release_decoder(&r->voices[i]); r->voices[i].magic=0; }
    pthread_mutex_unlock(&s->lock);
    r->magic=0; free(r->voices); free(r);
    return 0;
}
static ABI int32_t rack_get_voice_handle(uint64_t handle,uint32_t index,uint64_t *out) {
    Rack *r=rack_of(handle);
    if (!r) return ERR_INVALID_RACK_HANDLE;
    if (!out) return ERR_INVALID_OUT_ADDRESS;
    if (index>=r->voice_count) return ERR_INVALID_VOICE_INDEX;
    *out=(uint64_t)(uintptr_t)&r->voices[index];
    return 0;
}

/* ---- Sampler sources ---- */

static void reset_decoding(Voice *v) {
    v->byte_pos=0; v->frame_in_superframe=0; v->skipped=0; v->frame_len=v->frame_pos=0;
    v->primed=0; v->frac=0; v->ended=0;
    memset(v->cur,0,sizeof(v->cur)); memset(v->next,0,sizeof(v->next));
    if (v->at9) { Atrac9ReleaseHandle(v->at9); v->at9=NULL; }
}
static void voice_reset_queue(Voice *v) {
    v->queued=0; v->repeat=0; v->position=0;
    reset_decoding(v);
}
static int start_at9(Voice *v) {
    if (v->at9) return 1;
    v->at9=Atrac9GetHandle();
    if (!v->at9) return 0;
    if (Atrac9InitDecoder(v->at9,v->at9_config)) { Atrac9ReleaseHandle(v->at9); v->at9=NULL; return 0; }
    Atrac9GetCodecInfo(v->at9,&v->at9_info);
    return 1;
}
/* The next block of queue[0] is over: repeat it or move to the next block (game-visible state). */
static void finish_block(Voice *v) {
    Block *b=&v->queue[0];
    if (b->block.repeats && v->repeat<b->block.repeats) {
        ++v->repeat;
        v->byte_pos=0; v->frame_in_superframe=0; v->skipped=0; v->frame_len=v->frame_pos=0;
        if (v->at9) { Atrac9ReleaseHandle(v->at9); v->at9=NULL; } /* a loop restarts the stream */
        v->position=0;
        return;
    }
    v->decoded_bytes+=b->block.data_size; v->repeat=0;
    memmove(&v->queue[0],&v->queue[1],(v->queued-1)*sizeof(Block));
    --v->queued; ++blocks_played;
    v->byte_pos=0; v->frame_in_superframe=0; v->skipped=0; v->position=0;
    /* Consecutive blocks continue one bitstream (DW8's music ring); the decoder is kept. */
}
/* Decodes the next ATRAC9 frame of queue[0] into v->frame; 0 when the block has no more data. */
static int decode_at9_frame(Voice *v,const Block *b) {
    if (!start_at9(v)) { ++decode_errors; return 0; }
    const uint32_t superframe=(uint32_t)v->at9_info.superframeSize;
    if (v->byte_pos>=b->block.data_size) return 0;
    const unsigned char *data=b->data+b->block.data_offset+v->byte_pos;
    int used=0;
    if (Atrac9Decode(v->at9,data,v->frame,&used) || used<=0) { ++decode_errors; return 0; }
    v->byte_pos+=(uint32_t)used;
    if (++v->frame_in_superframe>=(uint32_t)v->at9_info.framesInSuperframe) {
        /* Skip the superframe's padding: the next superframe starts on its boundary. */
        const uint32_t into=v->byte_pos%superframe;
        if (superframe && into) v->byte_pos+=superframe-into;
        v->frame_in_superframe=0;
    }
    v->frame_len=(uint32_t)v->at9_info.frameSamples; v->frame_pos=0;
    return 1;
}
static float pcm_sample(const Voice *v,const Block *b,uint64_t index,uint32_t c) {
    const unsigned char *base=b->data+b->block.data_offset;
    const uint64_t at=index*v->channels+c;
    switch (v->waveform_type) {
    case WAVE_I16L: { int16_t s; memcpy(&s,base+at*2,2); return (float)s/32768.0f; }
    case WAVE_I16B: { const unsigned char *p=base+at*2; return (float)(int16_t)(p[0]<<8|p[1])/32768.0f; }
    case WAVE_I24L: { const unsigned char *p=base+at*3; int32_t s=(int32_t)((uint32_t)p[0]<<8|(uint32_t)p[1]<<16|(uint32_t)p[2]<<24)>>8; return (float)s/8388608.0f; }
    case WAVE_I24B: { const unsigned char *p=base+at*3; int32_t s=(int32_t)((uint32_t)p[2]<<8|(uint32_t)p[1]<<16|(uint32_t)p[0]<<24)>>8; return (float)s/8388608.0f; }
    case WAVE_F32L: { float f; memcpy(&f,base+at*4,4); return f; }
    case WAVE_F32B: { const unsigned char *p=base+at*4; uint32_t u=(uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3]; float f; memcpy(&f,&u,4); return f; }
    default: return 0.0f;
    }
}
static int pcm_bytes(uint32_t type) {
    switch (type) {
    case WAVE_I16L: case WAVE_I16B: return 2;
    case WAVE_I24L: case WAVE_I24B: return 3;
    case WAVE_F32L: case WAVE_F32B: return 4;
    default: return 0;
    }
}
/* One source sample frame (all channels) at the voice's own rate; 0 at the end of its blocks. */
static int fetch(Voice *v,float *out) {
    while (v->queued) {
        Block *b=&v->queue[0];
        v->current_user_data=b->block.user_data;
        v->current_data=b->data+b->block.data_offset;
        if ((uint64_t)v->position>=b->block.samples && b->block.samples) { finish_block(v); continue; }
        if (v->waveform_type==WAVE_AT9) {
            if (v->frame_pos>=v->frame_len && !decode_at9_frame(v,b)) { finish_block(v); continue; }
            if (v->skipped<b->block.skip_samples) { ++v->skipped; ++v->frame_pos; continue; }
            const uint32_t channels=(uint32_t)v->at9_info.channels;
            for (uint32_t c=0;c<v->channels && c<MAX_CHANNELS;++c)
                out[c]=c<channels ? (float)v->frame[v->frame_pos*channels+c]/32768.0f : 0.0f;
            ++v->frame_pos;
        } else {
            const int bytes=pcm_bytes(v->waveform_type);
            if (!bytes) { finish_block(v); continue; }
            const uint64_t index=(uint64_t)b->block.skip_samples+(uint64_t)v->position;
            if ((index+1)*v->channels*(uint64_t)bytes>b->block.data_size) { finish_block(v); continue; }
            for (uint32_t c=0;c<v->channels && c<MAX_CHANNELS;++c) out[c]=pcm_sample(v,b,index,c);
        }
        v->position+=1.0; ++v->decoded_samples;
        return 1;
    }
    return 0;
}
/* Fills v->out for one grain; returns 0 when the voice has ended. */
static int events_trace(void);
int runtime_save_in_progress(void); /* runtime_services.c */
static int render_sampler(Voice *v,uint32_t grain,uint32_t system_rate) {
    const double step=(double)v->pitch*(double)v->sample_rate/(double)system_rate;
    const uint32_t channels=v->channels<MAX_CHANNELS ? v->channels : MAX_CHANNELS;
    if (!v->primed) {
        v->ended=!fetch(v,v->cur) || !fetch(v,v->next);
        v->primed=1; v->frac=0;
    }
    for (uint32_t i=0;i<grain;++i) {
        float gain=1.0f;
        if (v->release_left) gain=(float)v->release_left--/(float)RELEASE_SAMPLES;
        for (uint32_t c=0;c<channels;++c)
            v->out[c][i]=gain*(v->cur[c]+(v->next[c]-v->cur[c])*(float)v->frac);
        v->frac+=step;
        while (v->frac>=1.0) {
            v->frac-=1.0;
            memcpy(v->cur,v->next,sizeof(v->cur));
            if (!v->ended && !fetch(v,v->next)) { v->ended=1; memset(v->next,0,sizeof(v->next)); }
        }
    }
    for (uint32_t c=channels;c<MAX_CHANNELS;++c) memset(v->out[c],0,grain*sizeof(float));
    if ((v->flags&STATE_STOPPED) && !v->release_left) return 0; /* the stop fade is over */
    if (!(v->ended && !v->queued)) { v->starved=0; return 1; }
    /* Out of data. A one-shot sound is over. A stream (blocks appended while it plays) or a
     * voice started before its first block waits for more for up to 2 s of silence: DW8 starts
     * its music and dialogue voices and then feeds them. */
    /* dw8port: the "Stream" rack (music, dialogue) never ends a voice for lack of data: the game
     * kills each line itself (event 3) and waits for a line to play out; a line ended by
     * starvation (a save stopping the feed, a slow first read after loading) hung the
     * dialogue and the stage events behind it. While a save runs no stream ends either. */
    if (!strcmp(v->rack->name,"Stream") || (v->streaming && runtime_save_in_progress())) {
        v->starved=0; v->primed=0;
        return 1;
    }
    if ((v->streaming || !v->decoded_samples) && ++v->starved<(2u*system_rate)/grain) {
        v->primed=0;
        return 1;
    }
    if (events_trace())
        printf("Ngs2 event: \"%s\" voice %u ended (%s)\n",v->rack->name,v->index,
               v->starved ? "starved 2 s" : "out of blocks");
    return 0;
}

/* ---- Voice parameters ---- */

/* UC_NGS2_EVENTS=1 (dw8port, diagnostics): voice events, starved stream ends and blocks appended
 * to a voice that is not playing, for the samplers of the music/voice racks. */
static int events_trace(void) { static int v=-1; if (v<0) v=getenv("UC_NGS2_EVENTS")!=NULL; return v; }
static int32_t voice_event(Voice *v,uint32_t event) {
    ++voice_events;
    if (events_trace() && v->rack->id==RACK_SAMPLER)
        printf("Ngs2 event: \"%s\" voice %u event %u (flags %#x, queued %u)\n",v->rack->name,v->index,event,v->flags,v->queued);
    switch (event) {
    case EVENT_PLAY:
        v->flags=STATE_IN_USE|STATE_PLAYING; v->position=0; v->repeat=0;
        v->decoded_samples=v->decoded_bytes=0; v->release_left=0;
        v->streaming=0; v->starved=0;
        reset_decoding(v);
        return 0;
    case EVENT_STOP:
        /* A short fade, then the voice ends (the envelope's release is not applied yet). */
        if (v->rack->id==RACK_SAMPLER && (v->flags&STATE_PLAYING)) {
            v->flags|=STATE_STOPPED; v->release_left=RELEASE_SAMPLES;
            return 0;
        }
        v->flags=0; voice_reset_queue(v); return 0;
    case EVENT_STOP_IMMEDIATE: case EVENT_KILL:
        v->flags=0; v->release_left=0; voice_reset_queue(v); return 0;
    case EVENT_PAUSE:
        if (v->flags&STATE_PLAYING) v->flags|=STATE_PAUSED;
        return 0;
    case EVENT_RESUME:
        v->flags&=~(uint32_t)STATE_PAUSED; return 0;
    default:
        return ERR_INVALID_EVENT_TYPE;
    }
}
static int32_t voice_blocks(Voice *v,const uint8_t *param) {
    const uint8_t *data; uint32_t flags, count; const WaveformBlock *blocks;
    memcpy(&data,param+8,8); memcpy(&flags,param+16,4); memcpy(&count,param+20,4); memcpy(&blocks,param+24,8);
    if (count && !blocks) return ERR_INVALID_NUM_WAVEFORM_BLOCKS;
    if (events_trace() && v->rack->id==RACK_SAMPLER && count && !(v->flags&STATE_PLAYING))
        printf("Ngs2 event: \"%s\" voice %u: %u blocks %s while not playing (flags %#x)\n",v->rack->name,v->index,
               count,(flags&1) ? "appended" : "set",v->flags);
    if (!(flags&1)) voice_reset_queue(v); /* without the append bit the list replaces the queue */
    else if (v->flags&STATE_PLAYING) v->streaming=1;
    for (uint32_t i=0;i<count;++i) {
        if (v->queued==MAX_BLOCKS) return ERR_INVALID_NUM_WAVEFORM_BLOCKS;
        v->queue[v->queued].data=data;
        memcpy(&v->queue[v->queued].block,&blocks[i],sizeof(WaveformBlock));
        ++v->queued; ++blocks_queued;
    }
    if (v->queued && v->ended) { v->ended=0; v->primed=0; } /* a refill after an underrun */
    return 0;
}
static void setup_channels(Voice *v,const uint8_t *param) {
    uint32_t channels; memcpy(&channels,param+8,4);
    if (channels>=1 && channels<=MAX_CHANNELS) v->channels=channels;
}
static int32_t voice_param(Voice *v,const uint8_t *param) {
    ParamHeader h; memcpy(&h,param,sizeof(h));
    switch (h.id) {
    case PARAM_EVENT: { uint32_t e; memcpy(&e,param+8,4); return voice_event(v,e); }
    case PARAM_PATCH: {
        uint32_t port, input; uint64_t dest;
        memcpy(&port,param+8,4); memcpy(&input,param+12,4); memcpy(&dest,param+16,8);
        if (port<MAX_PORTS) { v->ports[port].dest_input=input; v->ports[port].dest_handle=voice_of(dest) ? dest : 0; }
        return 0;
    }
    case PARAM_PORT_VOLUME: {
        uint32_t port; float level; memcpy(&port,param+8,4); memcpy(&level,param+12,4);
        if (port<MAX_PORTS) v->ports[port].volume=level;
        return 0;
    }
    case PARAM_PORT_MATRIX: {
        uint32_t port; int32_t matrix; memcpy(&port,param+8,4); memcpy(&matrix,param+12,4);
        if (port<MAX_PORTS) v->ports[port].matrix_id=matrix;
        return 0;
    }
    case PARAM_MATRIX_LEVELS: {
        uint32_t matrix, count; const float *levels;
        memcpy(&matrix,param+8,4); memcpy(&count,param+12,4); memcpy(&levels,param+16,8);
        if (matrix<MAX_MATRICES && levels && count<=MAX_CHANNELS*MAX_CHANNELS) {
            memcpy(v->matrix[matrix],levels,count*sizeof(float));
            v->matrix_levels[matrix]=count;
        }
        return 0;
    }
    case PARAM_PORT_DELAY: {
        uint32_t port, samples; memcpy(&port,param+8,4); memcpy(&samples,param+12,4);
        if (port<MAX_PORTS) v->ports[port].delay_samples=samples;
        return 0;
    }
    case SAMPLER_SETUP: {
        uint32_t format[6]; memcpy(format,param+8,sizeof(format));
        v->waveform_type=format[0];
        v->channels=format[1]>=1 && format[1]<=MAX_CHANNELS ? format[1] : 1;
        v->sample_rate=format[2] ? format[2] : v->rack->system->sample_rate;
        /* The ATRAC9 configuration word holds the header bytes most significant first. */
        v->at9_config[0]=(unsigned char)(format[3]>>24); v->at9_config[1]=(unsigned char)(format[3]>>16);
        v->at9_config[2]=(unsigned char)(format[3]>>8); v->at9_config[3]=(unsigned char)format[3];
        if (v->at9_config[0]!=0xFE && (format[3]&0xFF)==0xFE) memcpy(v->at9_config,&format[3],4);
        voice_reset_queue(v);
        return 0;
    }
    case SAMPLER_WAVEFORM_BLOCKS: return voice_blocks(v,param);
    case SAMPLER_PITCH: { float ratio; memcpy(&ratio,param+8,4); if (ratio>0) v->pitch=ratio; return 0; }
    case SAMPLER_EXIT_LOOP:
        if (v->queued) v->queue[0].block.repeats=v->repeat; /* finish the current repeat */
        return 0;
    case SUBMIXER_SETUP: case REVERB_SETUP: case MASTERING_SETUP: case CUSTOM_SETUP:
        setup_channels(v,param);
        return 0;
    default:
        /* Envelopes, filters, the reverb/custom/mastering settings shape the sound only. */
        if (!unknown_logged++) printf("Runtime: Ngs2 parameters without effect yet (first: %#x)\n",h.id);
        return 0;
    }
}
/* UC_NGS2_TRACE=1: the first 3 payloads of every (rack type, parameter id), for the mixer work. */
static void trace_param(const Voice *v,const uint8_t *p) {
    static int enabled=-1;
    if (enabled<0) enabled=getenv("UC_NGS2_TRACE")!=NULL;
    if (!enabled) return;
    ParamHeader h; memcpy(&h,p,sizeof(h));
    static struct { uint32_t rack, id, count; } seen[256];
    static size_t seen_count;
    size_t i=0;
    const uint32_t rack_key=(uint32_t)(uintptr_t)v->rack; /* per rack: Stream/Movie/Sfx share an id */
    while (i<seen_count && !(seen[i].rack==rack_key && seen[i].id==h.id)) ++i;
    if (i==seen_count) {
        if (seen_count==256) return;
        seen[seen_count].rack=rack_key; seen[seen_count].id=h.id; seen[seen_count].count=0;
        ++seen_count;
    }
    if (seen[i].count++>=(strcmp(v->rack->name,"Stream") ? 3u : 40u)) return;
    printf("Ngs2 trace: rack %#x \"%s\" voice %u param %#x size %u:",v->rack->id,v->rack->name,v->index,h.id,h.size);
    for (uint32_t b=8;b<h.size && b<72;b+=4) { uint32_t w; memcpy(&w,p+b,4); printf(" %08x",w); }
    if (h.id==PARAM_MATRIX_LEVELS) {
        uint32_t count; const float *levels; memcpy(&count,p+12,4); memcpy(&levels,p+16,8);
        printf("  levels:");
        for (uint32_t k=0;levels && k<count && k<64;++k) printf(" %.2f",levels[k]);
    }
    printf("\n");
}
static ABI int32_t voice_control(uint64_t handle,const uint8_t *params) {
    Voice *v=voice_of(handle);
    if (!v) return ERR_INVALID_VOICE_HANDLE;
    if (!params) return ERR_INVALID_OUT_ADDRESS;
    System *s=v->rack->system;
    pthread_mutex_lock(&s->lock);
    int32_t result=0;
    for (const uint8_t *p=params;p && !result;) {
        ParamHeader h; memcpy(&h,p,sizeof(h));
        trace_param(v,p);
        result=voice_param(v,p);
        p=h.next ? p+h.next : NULL; /* next: byte offset to the following parameter, 0 ends */
    }
    pthread_mutex_unlock(&s->lock);
    return result;
}

/* ---- Mixing ---- */

/* Sends v->out through every patched port into the destinations' inputs. */
static void route(Voice *v,uint32_t grain) {
    const uint32_t in_channels=v->channels<MAX_CHANNELS ? v->channels : MAX_CHANNELS;
    for (int p=0;p<MAX_PORTS;++p) {
        Voice *d=voice_of(v->ports[p].dest_handle);
        if (!d || d==v) continue;
        const float volume=v->ports[p].volume;
        if (volume==0.0f) continue;
        const uint32_t out_channels=d->channels<MAX_CHANNELS ? d->channels : MAX_CHANNELS;
        const int32_t m=v->ports[p].matrix_id;
        const uint32_t levels=m>=0 && m<MAX_MATRICES ? v->matrix_levels[m] : 0;
        if (levels && levels>=in_channels) {
            /* Levels are output-major: level[out * inputs + in] (DW8's 6-in/8-out stream matrix
             * is a diagonal at 0, 7, 14, 21). */
            const uint32_t outputs=levels/in_channels;
            for (uint32_t ic=0;ic<in_channels;++ic)
                for (uint32_t oc=0;oc<outputs && oc<out_channels;++oc) {
                    const float g=v->matrix[m][oc*in_channels+ic]*volume;
                    if (g==0.0f) continue;
                    for (uint32_t i=0;i<grain;++i) d->in[oc][i]+=g*v->out[ic][i];
                }
        } else {
            /* No matrix: channel to channel, mono to the front pair. */
            for (uint32_t ic=0;ic<in_channels;++ic) {
                if (in_channels==1 && out_channels>=2) {
                    for (uint32_t i=0;i<grain;++i) { d->in[0][i]+=volume*v->out[0][i]; d->in[1][i]+=volume*v->out[0][i]; }
                    break;
                }
                if (ic>=out_channels) break;
                for (uint32_t i=0;i<grain;++i) d->in[ic][i]+=volume*v->out[ic][i];
            }
        }
        d->has_input=1;
    }
}
static int active(const Voice *v) {
    return (v->flags&(STATE_PLAYING|STATE_PAUSED))==STATE_PLAYING;
}
static void write_render_buffer(const RenderBufferInfo *info,const Voice *master,uint32_t grain) {
    if (!info->buffer || !info->size || !info->channels) return;
    const int bytes=info->waveform_type==WAVE_F32L ? 4 : 2;
    const uint64_t frames=info->size/((uint64_t)info->channels*(uint64_t)bytes);
    for (uint64_t f=0;f<frames;++f)
        for (uint32_t c=0;c<info->channels;++c) {
            float s=master && f<grain && c<master->channels && c<MAX_CHANNELS ? master->out[c][f] : 0.0f;
            if (s>1.0f) s=1.0f;
            if (s<-1.0f) s=-1.0f;
            const uint64_t at=f*info->channels+c;
            if (bytes==4) memcpy((unsigned char *)info->buffer+at*4,&s,4);
            else { int16_t v=(int16_t)lrintf(s*32767.0f); memcpy((unsigned char *)info->buffer+at*2,&v,2); }
        }
}
static ABI int32_t system_render(uint64_t handle,const RenderBufferInfo *buffers,uint32_t count) {
    System *s=system_of(handle);
    if (!s) return ERR_INVALID_SYSTEM_HANDLE;
    if (count && !buffers) return ERR_INVALID_BUFFER_INFO;
    static int render_logged;
    if (!render_logged++ && getenv("UC_NGS2_TRACE"))
        for (uint32_t i=0;i<count;++i)
            printf("Ngs2 trace: render buffer %u: %llu bytes, waveform type %#x, %u channels\n",i,
                   (unsigned long long)buffers[i].size,buffers[i].waveform_type,buffers[i].channels);
    const uint32_t grain=s->grain;
    pthread_mutex_lock(&s->lock);
    /* 1. Clear the mixing state. */
    for (Rack *r=s->racks;r;r=r->next)
        for (uint32_t i=0;i<r->voice_count;++i) {
            Voice *v=&r->voices[i];
            v->processed=0; v->has_input=0;
            if (r->id!=RACK_SAMPLER) for (uint32_t c=0;c<MAX_CHANNELS;++c) memset(v->in[c],0,grain*sizeof(float));
        }
    /* 2. Samplers. */
    for (Rack *r=s->racks;r;r=r->next) {
        if (r->id!=RACK_SAMPLER) continue;
        for (uint32_t i=0;i<r->voice_count;++i) {
            Voice *v=&r->voices[i];
            v->processed=1;
            if (!active(v)) continue;
            ++voices_mixed;
            if (!render_sampler(v,grain,s->sample_rate)) {
                static int trace=-1;
                if (trace<0) trace=getenv("UC_NGS2_TRACE")!=NULL;
                if (trace && strcmp(r->name,"Sfx"))
                    printf("Ngs2 trace: %s voice %u ended (%llu samples played, %u blocks left, %s)\n",r->name,i,
                           (unsigned long long)v->decoded_samples,v->queued,v->streaming ? "stream" : "one-shot");
                v->flags=0; voice_reset_queue(v);
            }
            route(v,grain);
        }
    }
    /* 3. The other racks once everything that feeds them has run (a few passes suffice: DW8's
     *    graph is four deep); anything left after them (a cycle) runs with what it has. */
    for (int pass=0;pass<8;++pass) {
        int progress=0;
        for (Rack *r=s->racks;r;r=r->next) {
            if (r->id==RACK_SAMPLER) continue;
            for (uint32_t i=0;i<r->voice_count;++i) {
                Voice *v=&r->voices[i];
                if (v->processed) continue;
                int ready=1;
                for (Rack *o=s->racks;o && ready;o=o->next)
                    for (uint32_t k=0;k<o->voice_count && ready;++k) {
                        const Voice *src=&o->voices[k];
                        if (src->processed || src==v || (o->id==RACK_SAMPLER)) continue;
                        for (int p=0;p<MAX_PORTS;++p)
                            if (voice_of(src->ports[p].dest_handle)==v && active(src)) { ready=0; break; }
                    }
                if (!ready && pass<7) continue;
                v->processed=1; progress=1;
                const uint32_t channels=v->channels<MAX_CHANNELS ? v->channels : MAX_CHANNELS;
                const int silent=!active(v) || r->id==RACK_REVERB || r->side_chain;
                for (uint32_t c=0;c<MAX_CHANNELS;++c) {
                    if (silent || c>=channels) memset(v->out[c],0,grain*sizeof(float));
                    else memcpy(v->out[c],v->in[c],grain*sizeof(float));
                }
                if (!silent && r->id!=RACK_MASTERING) route(v,grain);
            }
        }
        if (!progress) break;
    }
    /* 4. Mastering voices to the render buffers: per buffer the playing mastering voice with
     *    that many channels, else the one with the most (6 for an 8-channel buffer). */
    for (uint32_t b=0;b<count;++b) {
        const Voice *best=NULL;
        for (Rack *r=s->racks;r;r=r->next) {
            if (r->id!=RACK_MASTERING) continue;
            for (uint32_t i=0;i<r->voice_count;++i) {
                const Voice *v=&r->voices[i];
                if (!active(v)) continue;
                if (v->channels==buffers[b].channels) { best=v; break; }
                if ((!best || v->channels>best->channels) && v->channels>1 && buffers[b].channels>1) best=v;
            }
            if (best && best->channels==buffers[b].channels) break;
        }
        write_render_buffer(&buffers[b],best,grain);
    }
    ++s->renders; ++renders;
    pthread_mutex_unlock(&s->lock);
    return 0;
}

/* ---- State queries ---- */

static ABI int32_t voice_get_state(uint64_t handle,void *out,uint64_t size) {
    Voice *v=voice_of(handle);
    if (!v) return ERR_INVALID_VOICE_HANDLE;
    if (!out) return ERR_INVALID_OUT_ADDRESS;
    struct { uint32_t flags; float envelope, peak; uint32_t reserved;
             uint64_t decoded_samples, decoded_bytes, user_data; const void *data; } state={0};
    pthread_mutex_lock(&v->rack->system->lock);
    state.flags=v->flags; state.envelope=v->flags ? 1.0f : 0.0f;
    state.decoded_samples=v->decoded_samples; state.decoded_bytes=v->decoded_bytes;
    state.user_data=v->flags ? v->current_user_data : 0; state.data=v->current_data;
    pthread_mutex_unlock(&v->rack->system->lock);
    memcpy(out,&state,size<sizeof(state) ? size : sizeof(state));
    return 0;
}
static ABI int32_t voice_get_state_flags(uint64_t handle,uint32_t *out) {
    Voice *v=voice_of(handle);
    if (!v) return ERR_INVALID_VOICE_HANDLE;
    if (!out) return ERR_INVALID_OUT_ADDRESS;
    *out=v->flags;
    return 0;
}
static ABI int32_t voice_get_port_info(uint64_t handle,uint32_t port,PortInfo *out,uint64_t size) {
    Voice *v=voice_of(handle);
    if (!v) return ERR_INVALID_VOICE_HANDLE;
    if (!out) return ERR_INVALID_OUT_ADDRESS;
    if (port>=MAX_PORTS) return ERR_INVALID_HANDLE;
    memcpy(out,&v->ports[port],size<sizeof(PortInfo) ? size : sizeof(PortInfo));
    return 0;
}
static ABI int32_t voice_get_matrix_info(uint64_t handle,uint32_t matrix,void *out,uint64_t size) {
    Voice *v=voice_of(handle);
    if (!v) return ERR_INVALID_VOICE_HANDLE;
    if (!out) return ERR_INVALID_OUT_ADDRESS;
    memset(out,0,size);
    if (matrix<MAX_MATRICES && size>=4) { /* SceNgs2VoiceMatrixInfo: numLevels, levels[64] */
        const uint32_t n=v->matrix_levels[matrix];
        memcpy(out,&n,4);
        const uint64_t room=(size-4)/sizeof(float);
        memcpy((unsigned char *)out+4,v->matrix[matrix],(n<room ? n : room)*sizeof(float));
    }
    return 0;
}

static const RuntimeExport exports[]={
    {"sceNgs2SystemQueryBufferSize",system_query_buffer_size}, {"sceNgs2SystemCreate",system_create},
    {"sceNgs2SystemDestroy",system_destroy}, {"sceNgs2SystemRender",system_render},
    {"sceNgs2RackQueryBufferSize",rack_query_buffer_size}, {"sceNgs2RackCreate",rack_create},
    {"sceNgs2RackDestroy",rack_destroy}, {"sceNgs2RackGetVoiceHandle",rack_get_voice_handle},
    {"sceNgs2VoiceControl",voice_control}, {"sceNgs2VoiceGetState",voice_get_state},
    {"sceNgs2VoiceGetStateFlags",voice_get_state_flags}, {"sceNgs2VoiceGetPortInfo",voice_get_port_info},
    {"sceNgs2VoiceGetMatrixInfo",voice_get_matrix_info},
};
uintptr_t runtime_ngs2_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_ngs2_report(void) {
    printf("Runtime: Ngs2 systems=%zu, racks=%zu, voice events=%zu, blocks queued=%zu, played=%zu, "
           "renders=%zu, sampler voice grains=%zu, decode errors=%zu\n",
           systems_created,racks_created,voice_events,blocks_queued,blocks_played,renders,voices_mixed,decode_errors);
}
