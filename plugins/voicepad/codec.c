/* codec.c: the DualSense's Bluetooth sound, Opus packets of CELT frames,
 * with libopus 1.5.2's CELT (the opus/ submodule, BSD, see opus/COPYING) built in fixed
 * point: integer code only, so no FPU or SSE state to save in a system thread.
 *
 * Opus packets here are code 0 (one frame): a TOC byte, then the CELT frame.
 * TOC: config << 3 | stereo << 2 | code; configs 16-31 are CELT only, four
 * per bandwidth (narrow, wide, super-wide, full), frame sizes 2.5/5/10/20 ms.
 *   microphone (from the pad): 0xD4 seen, super-wide 10 ms, ~71 bytes
 *   output (to the pad): full band 10 ms stereo, CBR 200 bytes (as DS5Dongle,
 *     awalol, which also uses complexity 0) */
#include "voicepad.h"
#include "celt.h"

#define TOC_OUTPUT (30 << 3 | 1 << 2)  // CELT full band, 10 ms, stereo, one frame
#define OUTPUT_BYTES 200

void *mic_decoder_new(void)
{
    int size = celt_decoder_get_size(1);
    CELTDecoder *d = ExAllocatePool((SIZE_T)size);
    if (!d) return NULL;
    if (celt_decoder_init(d, 48000, 1) != OPUS_OK) {
        ExFreePool(d);
        return NULL;
    }
    return d;
}

u32 mic_decode(void *decoder, const u8 *packet, u32 length, s16 *pcm)
{
    if (length < 2) return 0;
    u32 config = packet[0] >> 3, code = packet[0] & 3;
    if (config < 16 || code != 0) return 0;  // SILK or hybrid, or more than one frame: not what the pad sends
    static const u8 end_band[4] = { 13, 17, 19, 21 };
    static const u16 frame_size[4] = { 120, 240, 480, 960 };
    CELTDecoder *d = decoder;
    celt_decoder_ctl(d, CELT_SET_START_BAND(0));
    celt_decoder_ctl(d, CELT_SET_END_BAND(end_band[(config - 16) >> 2]));
    celt_decoder_ctl(d, CELT_SET_CHANNELS(packet[0] & 4 ? 2 : 1));
    int n = celt_decode_with_ec(d, packet + 1, (int)length - 1, pcm, frame_size[config & 3], NULL, 0);
    return n > 0 ? (u32)n : 0;
}

void *speaker_encoder_new(void)
{
    int size = celt_encoder_get_size(2);
    CELTEncoder *e = ExAllocatePool((SIZE_T)size);
    if (!e) return NULL;
    if (celt_encoder_init(e, 48000, 2, 0) != OPUS_OK) {
        ExFreePool(e);
        return NULL;
    }
    // as libopus's encoder sets CELT up for a CELT-only frame
    celt_encoder_ctl(e, CELT_SET_SIGNALLING(0));
    celt_encoder_ctl(e, OPUS_SET_COMPLEXITY(0));
    celt_encoder_ctl(e, OPUS_SET_VBR(0));
    celt_encoder_ctl(e, OPUS_SET_BITRATE(OPUS_BITRATE_MAX));
    celt_encoder_ctl(e, CELT_SET_START_BAND(0));
    celt_encoder_ctl(e, CELT_SET_END_BAND(21));
    celt_encoder_ctl(e, CELT_SET_CHANNELS(2));
    return e;
}

bool speaker_encode(void *encoder, const s16 *stereo, u8 *packet)
{
    packet[0] = TOC_OUTPUT;
    int n = celt_encode_with_ec(encoder, stereo, 480, packet + 1, OUTPUT_BYTES - 1, NULL);
    if (n <= 0) return false;
    for (int i = 1 + n; i < OUTPUT_BYTES; i++) packet[i] = 0;
    return true;
}

void codec_free(void *state)
{
    if (state) ExFreePool(state);
}

// --- what CELT needs from a C library (crt.c has memcpy and memset) ---------

void *memmove(void *to, const void *from, size_t n)
{
    u8 *t = to;
    const u8 *f = from;
    if (t < f) for (size_t i = 0; i < n; i++) t[i] = f[i];
    else for (size_t i = n; i--;) t[i] = f[i];
    return to;
}

int abs(int x) { return x < 0 ? -x : x; }

/* The stack probe the compiler calls for frames over a page (CELT's
 * variable-length arrays): eax bytes; probes each page down and returns
 * with esp lowered by eax (as MSVC's _chkstk). */
__attribute__((naked)) void _chkstk(void)
{
    __asm__ volatile(
        "push %ecx\n\t"
        "lea 8(%esp), %ecx\n\t"  // esp as the caller had it before the call
        "1: cmp $0x1000, %eax\n\t"
        "jb 2f\n\t"
        "sub $0x1000, %ecx\n\t"
        "test %eax, (%ecx)\n\t"
        "sub $0x1000, %eax\n\t"
        "jmp 1b\n\t"
        "2: sub %eax, %ecx\n\t"
        "test %eax, (%ecx)\n\t"
        "mov %esp, %eax\n\t"
        "mov %ecx, %esp\n\t"
        "mov (%eax), %ecx\n\t"  // the caller's ecx
        "push 4(%eax)\n\t"      // the return address, on the new top
        "ret\n\t");
}
