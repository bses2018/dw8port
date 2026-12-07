/* libSceAudiodec: ATRAC9 decoding for Dynasty Warriors 8's sound engine (KTSL2), which decodes
 * its voices and effects itself and feeds the PCM to Ngs2. LibAtrac9 (MIT, third_party).
 *
 * Layouts as DW8 fills them (tools/disasm.py, 0xc80520-0xc80750):
 *   control      { param*, bitstream info*, access unit*, pcm item* }
 *   param (AT9)  { u32 size=12, u32 word size (1: 16-bit), u8 config[4] }
 *   bsi (AT9)    { u32 size=36, ... } filled with the stream's properties
 *   access unit  { u32 size, void *address, u32 bytes }    bytes: in = available, out = consumed
 *   pcm item     { u32 size, void *address, u32 bytes }    bytes: in = capacity, out = produced
 * One Decode call decodes whole frames while input and output room last (see decode()). */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "third_party/LibAtrac9/C/src/libatrac9.h"

enum { CODEC_AT9=1, MAX_DECODERS=64, WORD_16BIT=1, WORD_FLOAT=2 };
#define ERR_ARG ((int32_t)0x807F0001)
#define ERR_TYPE ((int32_t)0x807F0002)
#define ERR_FULL ((int32_t)0x807F0003)
#define ERR_HANDLE ((int32_t)0x807F0004)
#define ERR_AU ((int32_t)0x807F0005)
#define ERR_PCM ((int32_t)0x807F0006)
#define ERR_DECODE ((int32_t)0x807F0007)

typedef struct { void *param, *bsi, *au, *pcm; } Control;
typedef struct { uint32_t size; uint32_t pad; void *address; uint32_t bytes; uint32_t pad2; } Buffer;
typedef struct {
    int used;
    void *handle;
    Atrac9CodecInfo info;
    uint32_t word_size;
    unsigned char config[4];
    uint32_t frame_in_superframe, superframe_bytes; /* position inside the current superframe */
} Decoder;
static Decoder decoders[MAX_DECODERS];
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static size_t created, superframes, failures;

static int start(Decoder *d) {
    if (d->handle) Atrac9ReleaseHandle(d->handle);
    d->handle=Atrac9GetHandle();
    if (!d->handle || Atrac9InitDecoder(d->handle,d->config)) return 0;
    Atrac9GetCodecInfo(d->handle,&d->info);
    d->frame_in_superframe=0; d->superframe_bytes=0;
    return 1;
}
/* AT9 bitstream info, as DW8's sound engine reads it: +4 the channel count (its stream loop wants
 * channels << 9 bytes of PCM, one 256-sample frame, before it hands any out, and divides output
 * bytes by channels * 2: 0xc813e8, 0xc81488), +8 the sampling rate (divided by 1000: 0xc81cf5),
 * +0x14 the samples per superframe (bytes / superframe size * it: 0xc81dae). The rest follows
 * the same order (superframe size, frames per superframe, frame samples); DW8 does not read them.
 * The superframe size at +4 (an earlier guess) made the stream loop wait for 800 << 9 bytes:
 * music and dialogue never started. */
static void fill_bsi(const Decoder *d,uint32_t *bsi) {
    if (!bsi) return;
    uint32_t size=bsi[0] ? bsi[0] : 36;
    const uint32_t samples_per_superframe=(uint32_t)(d->info.frameSamples*d->info.framesInSuperframe);
    uint32_t values[]={(uint32_t)d->info.channels,(uint32_t)d->info.samplingRate,(uint32_t)d->info.superframeSize,
                       (uint32_t)d->info.framesInSuperframe,samples_per_superframe,(uint32_t)d->info.frameSamples};
    for (uint32_t i=0;i<sizeof(values)/sizeof(*values) && 4*(i+2)<=size;++i) bsi[i+1]=values[i];
}

static ABI int32_t init_library(uint32_t codec) { return codec==CODEC_AT9 ? 0 : ERR_TYPE; }
static ABI int32_t term_library(uint32_t codec) { (void)codec; return 0; }
static ABI int32_t create_decoder(Control *ctrl,uint32_t codec) {
    if (!ctrl || !ctrl->param) return ERR_ARG;
    if (codec!=CODEC_AT9) {
        fprintf(stderr,"Runtime: Audiodec codec %u is not implemented (ATRAC9 only)\n",codec);
        return ERR_TYPE;
    }
    const uint32_t *param=ctrl->param;
    pthread_mutex_lock(&lock);
    int id=-1;
    for (int i=0;i<MAX_DECODERS;++i) if (!decoders[i].used) { id=i; break; }
    if (id<0) { pthread_mutex_unlock(&lock); return ERR_FULL; }
    Decoder *d=&decoders[id];
    memset(d,0,sizeof(*d));
    d->word_size=param[1];
    memcpy(d->config,&param[2],4);
    if (!start(d)) {
        if (d->handle) Atrac9ReleaseHandle(d->handle);
        memset(d,0,sizeof(*d));
        pthread_mutex_unlock(&lock);
        return ERR_ARG;
    }
    d->used=1; ++created;
    fill_bsi(d,ctrl->bsi);
    static int logged;
    if (!logged++)
        printf("Runtime: Audiodec ATRAC9 decoders (first: %d Hz, %d channels, %d-sample frames, %d per %d-byte superframe, word size %u)\n",
               d->info.samplingRate,d->info.channels,d->info.frameSamples,d->info.framesInSuperframe,
               d->info.superframeSize,d->word_size);
    pthread_mutex_unlock(&lock);
    return id;
}
static Decoder *get(int32_t id) {
    return id>=0 && id<MAX_DECODERS && decoders[id].used ? &decoders[id] : NULL;
}
static ABI int32_t delete_decoder(int32_t id) {
    pthread_mutex_lock(&lock);
    Decoder *d=get(id);
    if (d) { if (d->handle) Atrac9ReleaseHandle(d->handle); memset(d,0,sizeof(*d)); }
    pthread_mutex_unlock(&lock);
    return d ? 0 : ERR_HANDLE;
}
static ABI int32_t clear_context(int32_t id) {
    pthread_mutex_lock(&lock);
    Decoder *d=get(id);
    int ok=d && start(d);
    pthread_mutex_unlock(&lock);
    return !d ? ERR_HANDLE : ok ? 0 : ERR_DECODE;
}
/* Each decoder belongs to one sound engine voice: no lock is held while decoding. */
/* Decodes whole ATRAC9 frames while the input has data and the output has room for another frame
 * (at least one). DW8's stream engine hands in all its buffered input and a 16 KiB output buffer
 * minus what it still holds: a whole superframe per call (12 KiB for 5.1) did not fit after the
 * first call, the engine took the error as a failed stream and killed its music and dialogue
 * voices. The position inside the superframe carries over between calls; its padding is consumed
 * with its last frame. */
static void decode_refused(int32_t code,uint32_t available,uint32_t room,uint32_t frame_bytes) {
    static int logged;
    if (logged++<8)
        fprintf(stderr,"Runtime: Audiodec decode refused (%#x): %u input bytes, %u output bytes free, frame needs %u\n",
                (unsigned)code,available,room,frame_bytes);
}
static ABI int32_t decode(int32_t id,Control *ctrl) {
    Decoder *d=get(id);
    if (!d) return ERR_HANDLE;
    if (!ctrl || !ctrl->au || !ctrl->pcm) return ERR_ARG;
    Buffer *au=ctrl->au, *pcm=ctrl->pcm;
    const int channels=d->info.channels, frame=d->info.frameSamples, frames=d->info.framesInSuperframe;
    const uint32_t superframe=(uint32_t)d->info.superframeSize;
    const uint32_t sample_bytes=d->word_size==WORD_FLOAT ? 4 : 2;
    const uint32_t frame_bytes=(uint32_t)(frame*channels)*sample_bytes;
    const uint32_t available=au->bytes, room=pcm->bytes;
    au->bytes=0; pcm->bytes=0;
    if (!au->address || !pcm->address) { decode_refused(ERR_ARG,available,room,frame_bytes); return ERR_ARG; }
    /* Nothing to decode or no room for a frame: nothing done, not an error. DW8's stream engine
     * calls again with a nearly full output buffer and treated the error as a broken stream. */
    if (!available || room<frame_bytes) return 0;
    int16_t samples[256*8];
    if (frame*channels>(int)(sizeof(samples)/sizeof(*samples))) return ERR_DECODE;
    const unsigned char *in=au->address;
    unsigned char *out=pcm->address;
    uint32_t consumed=0, produced=0;
    while (consumed<available && produced+frame_bytes<=room) {
        int used=0;
        if (Atrac9Decode(d->handle,in+consumed,samples,&used) || used<=0 || consumed+(uint32_t)used>available) {
            if (produced) break; /* keep what was decoded; the rest next time */
            ++failures;
            decode_refused(ERR_DECODE,available,room,frame_bytes);
            return ERR_DECODE;
        }
        consumed+=(uint32_t)used; d->superframe_bytes+=(uint32_t)used;
        if (sample_bytes==2) memcpy(out+produced,samples,frame_bytes);
        else for (int i=0;i<frame*channels;++i) { float v=(float)samples[i]/32768.0f; memcpy(out+produced+4*i,&v,4); }
        produced+=frame_bytes;
        if (++d->frame_in_superframe>=(uint32_t)frames) {
            /* The superframe's padding: consumed now, or with the next call's input. */
            uint32_t padding=superframe>d->superframe_bytes ? superframe-d->superframe_bytes : 0;
            if (padding>available-consumed) padding=available-consumed;
            consumed+=padding;
            d->frame_in_superframe=0; d->superframe_bytes=0;
            __atomic_add_fetch(&superframes,1,__ATOMIC_RELAXED);
        }
    }
    au->bytes=consumed;
    pcm->bytes=produced;
    return 0;
}

static const RuntimeExport exports[]={
    {"sceAudiodecInitLibrary",init_library}, {"sceAudiodecTermLibrary",term_library},
    {"sceAudiodecCreateDecoder",create_decoder}, {"sceAudiodecDeleteDecoder",delete_decoder},
    {"sceAudiodecDecode",decode}, {"sceAudiodecClearContext",clear_context},
};
uintptr_t runtime_audiodec_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_audiodec_report(void) {
    printf("Runtime: Audiodec decoders created=%zu, ATRAC9 superframes=%zu, decode errors=%zu\n",
           created,superframes,failures);
}
