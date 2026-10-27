/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Speaker queue and player, without driver calls. One task writes the
   game's sound; the player task reads it. */

#ifndef P4_AUDIO_PLAY_H
#define P4_AUDIO_PLAY_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The SPU's output rate; the I2S clock runs at the same rate. */
#define AUDIO_RATE 44100u
/* The player moves blocks of 10 ms. */
#define AUDIO_BLOCK (AUDIO_RATE / 100)
/* Mono queue (power of two), 371 ms. Play starts at the target. The
   frontend keeps the level near it by pacing frames (audio_queue_balance),
   and the target covers the frames that run late when a game changes
   scenes. */
#define AUDIO_QUEUE 16384u
#define AUDIO_TARGET (AUDIO_RATE / 10)
/* Stereo frames per I2S DMA buffer: 10.2 ms, a multiple of 16 frames
   (64-byte cache lines). The I2S takes only whole buffers: the driver gives
   up a part-filled buffer when the next one is free, and the DMA then plays
   its cleared rest. */
#define AUDIO_I2S_FRAMES 448u

/* What the player does when the game cannot keep up. */
enum audio_stretch
{
    /* Plays samples unchanged; after a shortage it waits for the target. */
    AUDIO_STRETCH_OFF,
    /* Below 90 ms queued, reads up to 6% slower two blocks above a
       shortage, so pitch falls instead of sound stopping. */
    AUDIO_STRETCH_RATE,
    /* Plays the sound up to 2.5 times longer with the pitch kept (WSOLA)
       when the game runs slower than real time, with a fade at each start
       and shortage. */
    AUDIO_STRETCH_WSOLA,
};

/* WSOLA: the crossfade and match length, the search range, and the
   decimation of the first search stage */
#define AUDIO_WSOLA_OVERLAP 256
#define AUDIO_WSOLA_SEEK 160
#define AUDIO_WSOLA_COARSE 4
/* Samples past the search arrays that a dot product may read */
#define AUDIO_WSOLA_PAD 8

/* Sum of a[i] * b[i] for i < n. Samples are 12-bit and n is a positive
   multiple of 16 up to 256, so the sum fits in 32 bits. a is 16-byte
   aligned; the bytes from b rounded down to 16 bytes and AUDIO_WSOLA_PAD
   samples past b[n - 1] are readable. */
typedef int32_t audio_dot_fn(const int16_t *a, const int16_t *b, unsigned n);
int32_t audio_dot(const int16_t *a, const int16_t *b, unsigned n);

struct audio_queue
{
    int16_t *samples;
    atomic_uint head, tail;
    /* Running average of the level while playing; the raw level otherwise */
    atomic_uint smooth;
    atomic_uint underruns;
    /* Flush requests; the player drops the queue once for each. */
    atomic_uint flushes;
    /* Samples before the next one to play that the player keeps (WSOLA) */
    atomic_uint lookback;
};

struct audio_player
{
    enum audio_stretch stretch;
    /* The speaker is on; off plays silence. */
    bool on;
    bool playing;
    unsigned average;
    /* Read position past tail, 16-bit fraction of a sample */
    uint32_t fraction;
    unsigned flushes;
    /* WSOLA: output against input time (16.16), and the nominal start of
       the next segment past tail (16.16). The search works on samples
       scaled to 12 bits. */
    uint32_t ratio;
    int32_t lag;
    /* Samples written per block, averaged over about 8 blocks while
       playing (16.16), and the head at the last block */
    uint32_t input;
    unsigned head_seen;
    /* The search's dot product: audio_dot, or a vector one that passed its
       check */
    audio_dot_fn *dot;
    /* 16-byte aligned for the dot product */
    int16_t match[AUDIO_WSOLA_OVERLAP] __attribute__((aligned(16)));
    int16_t range[2 * AUDIO_WSOLA_SEEK + AUDIO_WSOLA_OVERLAP + AUDIO_WSOLA_PAD]
            __attribute__((aligned(16)));
    int16_t match4[AUDIO_WSOLA_OVERLAP / AUDIO_WSOLA_COARSE] __attribute__((aligned(16)));
    int16_t range4[(2 * AUDIO_WSOLA_SEEK + AUDIO_WSOLA_OVERLAP) / AUDIO_WSOLA_COARSE
            + AUDIO_WSOLA_PAD] __attribute__((aligned(16)));
};

/* Stereo frames for the I2S, written in whole DMA buffers. frames holds
   2 * AUDIO_I2S_FRAMES stereo frames. */
struct audio_slots
{
    int16_t *frames;
    unsigned count;
};

/* Appends one block of mono as stereo frames (left = right). Returns true
   when a whole buffer is ready at frames. */
bool audio_slots_add(struct audio_slots *slots, const int16_t *mono);
/* Drops the buffer at frames after its write. Returns true when another
   whole buffer is ready. */
bool audio_slots_take(struct audio_slots *slots);

void audio_queue_init(struct audio_queue *queue, int16_t *samples);
unsigned audio_queue_level(struct audio_queue *queue);
/* Queues the mono mix of interleaved stereo frames. Returns the frames
   taken; a full queue drops the rest. */
size_t audio_queue_write(struct audio_queue *queue, const int16_t *stereo, size_t frames);
/* Drops the queued sound at the player's next block. Play restarts once
   the target is queued again. */
void audio_queue_flush(struct audio_queue *queue);
/* Level against the target: -1 empty, 0 on target, at most +1. While
   playing, averaged over 16 blocks, since sound arrives a frame at a time. */
float audio_queue_balance(struct audio_queue *queue);
/* Samples queued that have not played; below the level while WSOLA keeps
   the last segment for its search */
unsigned audio_queue_ahead(struct audio_queue *queue);
/* audio_queue_ahead right now as a multiple of the target */
float audio_queue_fill(struct audio_queue *queue);

void audio_player_init(struct audio_player *player, enum audio_stretch stretch);
/* The block came from the queue (not silence). */
#define AUDIO_PLAY_SOUND 1u
/* A flush was taken: the speaker stays muted until sound plays again. */
#define AUDIO_PLAY_FLUSHED 2u
/* WSOLA searched for the block: its time is the stretch cost. */
#define AUDIO_PLAY_SEARCHED 4u
/* Takes the requested speaker state and stretch before a block. A change
   flushes the queue, so play restarts muted at the target. Returns true
   on a change. */
bool audio_player_select(struct audio_player *player, struct audio_queue *queue, bool on,
        enum audio_stretch stretch);
/* Fills one block for the speaker and returns AUDIO_PLAY_ flags. */
unsigned audio_player_block(struct audio_player *player, struct audio_queue *queue,
        int16_t block[AUDIO_BLOCK]);
/* In place of a block while the speaker is off: drops what is queued, also
   a pending flush, so the queue stays empty. */
void audio_player_idle(struct audio_player *player, struct audio_queue *queue);

/* The DAC's mute and volume as the codec confirmed them. Mute is wanted
   after a flush and while the speaker is off; it is retried every silent
   block until confirmed. The first sound after any mute sets the volume and
   unmutes again, whether or not the mute was confirmed (a write can apply
   while its check read fails). */
struct audio_dac
{
    bool unmuted, muted;
    int db;
};

/* Codec calls; each returns true when the codec confirmed the setting.
   quick_volume is one short write while sound plays. */
struct audio_dac_ops
{
    bool (*mute)(bool on);
    bool (*volume)(int db);
    bool (*quick_volume)(int db);
};

/* The codec starts muted. */
void audio_dac_init(struct audio_dac *dac);
/* After each block written: played is its AUDIO_PLAY_ flags, off the
   speaker turned off, mute the Mute setting (the DAC muted while sound
   plays on), db the wanted volume. */
void audio_dac_update(struct audio_dac *dac, const struct audio_dac_ops *ops,
        unsigned played, bool off, bool mute, int db);

/* Second-order Butterworth high-pass, direct form I: coefficients in Q28,
   history in sample units times 256. The rounding remainder of each output
   is added to the next sum. */
struct audio_high_pass
{
    int32_t b0, b1, a1, a2;
    int32_t x1, x2, y1, y2;
    int32_t error;
};

/* Corners the tests cover */
#define AUDIO_HIGH_PASS_MIN_HZ 100
#define AUDIO_HIGH_PASS_MAX_HZ 1000

/* Corner hz (AUDIO_HIGH_PASS_MIN_HZ..MAX_HZ), with a clear history. */
void audio_high_pass_init(struct audio_high_pass *filter, unsigned hz);
/* Clears the history. */
void audio_high_pass_reset(struct audio_high_pass *filter);
/* Filters n samples in place, saturated to 16 bits. */
void audio_high_pass_block(struct audio_high_pass *filter, int16_t *samples, unsigned n);

#define AUDIO_VOLUME_STEP_DB 3
#define AUDIO_VOLUME_MIN_DB (-60)
/* The volume after steps of 3 dB, between -60 and 0 dB */
int audio_volume_add(int db, int steps);
/* A stored volume in dB, rounded to a step toward 0 dB. False if the text
   is no number from -60 to 0. */
bool audio_volume_parse(const char *text, int *db);

#endif
