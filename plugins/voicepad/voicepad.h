#pragma once
/* voicepad: voice chat with modern pads, as the original Xbox Communicator.
 *
 * usbpad shows the title a Communicator in a player's controller (api.h,
 * version 2) and calls voicepad with its samples; voicepad decides when a
 * player has one (the pad has sound, a headset is in, or the settings say
 * so) and moves the sound between the title and the pad:
 *   USB DualSense: usbpad streams its microphone and output (48 kHz PCM);
 *     voicepad only resamples, in usbpad's timer DPC.
 *   Bluetooth DualSense (Modxo, btpad_mailbox.h): the pad sends Opus (CELT)
 *     frames; voicepad's thread codes them (codec.c) and moves them over LPC.
 *
 * Settings in plugins.ini: see voicepad.c. */
#include <xboxkrnl/xboxkrnl.h>
#include <stdbool.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int16_t s16;

// log.c: a line to E:\Cerbios\voicepad.log (and DbgPrint). %s %u %x, width digits.
void note(const char *text, ...);

/* codec.c: Opus packets of CELT frames, 48 kHz, 10 ms (480 samples).
 * Both in memory of their own; passive level, from one thread at a time
 * (CELT keeps its scratch on the stack: give that thread a big one). */
void *mic_decoder_new(void);
// samples decoded into pcm (mono, room for 960), 0 if the packet is not one it knows
u32 mic_decode(void *decoder, const u8 *packet, u32 length, s16 *pcm);
void *speaker_encoder_new(void);
// 480 stereo frames (interleaved) into a 200-byte packet, as the DualSense takes them
bool speaker_encode(void *encoder, const s16 *stereo, u8 *packet);
void codec_free(void *state);

// state.c: E:\Cerbios\voicepad.state, each front port's mute across titles. Passive level.
void state_load(bool muted[4]);
void state_save(const bool muted[4]);
