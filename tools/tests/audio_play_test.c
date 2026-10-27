/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_audio_play.c: the mono mix and queue room; start
   at the target, shortages and restart; read speed by queue level, phase
   rounding back at full speed, linear interpolation; flushes; balance and
   fill; volume steps. WSOLA: unchanged samples at r = 1, input used per
   block at each ratio, pitch and joins of a sine, the search against a full
   search and against fresh energies at each start, the dot product's reads
   as the PIE one makes them, fades at a shortage and a start. With
   "threads", a writer and the
   player run on two threads (built with TSan) and every played sample must
   follow the last. I2S frames: whole DMA buffers only, every sample once
   and in order, left = right. High-pass: gain against the Butterworth
   curve, DC removal, saturation at full-scale steps and reset; at the
   supported corners, 10 s of +-DC and then silence settle within 1 LSB.
   Mute keeps the DAC muted while sound plays and holds volume writes until
   it ends. */

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Every queue read must be a queued sample: counted, then checked at the
   end of each test. */
static atomic_uint bad_reads;
#define AUDIO_PLAY_CHECK(queue, index) \
    ((unsigned)((index) - atomic_load(&(queue)->tail)) \
            >= atomic_load(&(queue)->head) - atomic_load(&(queue)->tail) \
            ? (void)atomic_fetch_add(&bad_reads, 1) : (void)0)

#include "p4_audio_play.c"

static int16_t samples[AUDIO_QUEUE];
static struct audio_queue queue;
static int16_t block[AUDIO_BLOCK];
static uint16_t counter;

/* Queues frames with left a, right b, and a sample counter as the mix */
static size_t write_counter(size_t frames)
{
    static int16_t stereo[2 * AUDIO_QUEUE];

    for (size_t i = 0; i < frames; i++)
    {
        int16_t value = (int16_t)(uint16_t)(counter + i) & 0x3fff;
        stereo[2 * i] = (int16_t)(value - 100);
        stereo[2 * i + 1] = (int16_t)(value + 100);
    }
    size_t taken = audio_queue_write(&queue, stereo, frames);
    counter += (uint16_t)taken;
    return taken;
}

/* The tail after one block at a steady level: the average stays there. */
static unsigned consumed_at(struct audio_player *player, unsigned level)
{
    audio_queue_init(&queue, samples);
    counter = 0;
    write_counter(level);
    player->playing = true;
    player->average = level << 4;
    player->fraction = 0;
    player->flushes = 0;
    assert(audio_player_block(player, &queue, block) == AUDIO_PLAY_SOUND);
    return atomic_load(&queue.tail);
}

static void test_queue(void)
{
    const int16_t stereo[] = {100, 300, -100, -301, 32767, 32767, -32768, -32768};

    audio_queue_init(&queue, samples);
    assert(audio_queue_write(&queue, stereo, 4) == 4);
    assert(samples[0] == 200 && samples[1] == -201 && samples[2] == 32767
            && samples[3] == -32768);
    assert(audio_queue_level(&queue) == 4);
    /* A full queue takes what fits. */
    counter = 0;
    assert(write_counter(AUDIO_QUEUE) == AUDIO_QUEUE - 4);
    assert(write_counter(10) == 0 && audio_queue_level(&queue) == AUDIO_QUEUE);
    assert(audio_queue_fill(&queue) == (float)AUDIO_QUEUE / AUDIO_TARGET);
}

static void test_start_and_shortage(void)
{
    struct audio_player player;

    audio_queue_init(&queue, samples);
    audio_player_init(&player, AUDIO_STRETCH_OFF);
    counter = 0;
    /* Below the target: silence, the raw level as balance. */
    write_counter(AUDIO_TARGET - 1);
    memset(block, 1, sizeof(block));
    assert(audio_player_block(&player, &queue, block) == 0);
    for (unsigned i = 0; i < AUDIO_BLOCK; i++)
        assert(block[i] == 0);
    assert(atomic_load(&queue.tail) == 0 && !player.playing);
    assert(atomic_load(&queue.smooth) == AUDIO_TARGET - 1);
    /* At the target: the samples, unchanged. */
    write_counter(1);
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_SOUND);
    for (unsigned i = 0; i < AUDIO_BLOCK; i++)
        assert(block[i] == (int16_t)(i & 0x3fff));
    assert(atomic_load(&queue.tail) == AUDIO_BLOCK);
    /* Plays on without writes until fewer than a block and two are left. */
    unsigned played = 1;
    while (audio_player_block(&player, &queue, block) & AUDIO_PLAY_SOUND)
        played++;
    assert(played == (AUDIO_TARGET - AUDIO_BLOCK - 2) / AUDIO_BLOCK + 1);
    assert(audio_queue_level(&queue) < AUDIO_BLOCK + 2);
    assert(atomic_load(&queue.underruns) == 1 && !player.playing);
    /* The restart waits for the target again. */
    write_counter(AUDIO_TARGET - audio_queue_level(&queue) - 1);
    assert(audio_player_block(&player, &queue, block) == 0);
    write_counter(1);
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_SOUND);
    assert(atomic_load(&queue.underruns) == 1);
}

static void test_stretch(void)
{
    struct audio_player off, rate;

    audio_player_init(&off, AUDIO_STRETCH_OFF);
    audio_player_init(&rate, AUDIO_STRETCH_RATE);
    /* Unchanged at and above 90 ms; 6% slower at two blocks; between,
       linear in the level. */
    assert(consumed_at(&rate, AUDIO_TARGET) == AUDIO_BLOCK);
    assert(consumed_at(&rate, AUDIO_RATE * 90 / 1000) == AUDIO_BLOCK);
    unsigned full = consumed_at(&rate, AUDIO_BLOCK * 2);
    assert(full == (uint32_t)(AUDIO_BLOCK * (65536 - 65536 * 6 / 100)) >> 16);
    assert(consumed_at(&rate, AUDIO_BLOCK + 2) == full);
    unsigned middle = consumed_at(&rate, (AUDIO_RATE * 90 / 1000 + AUDIO_BLOCK * 2) / 2);
    assert(middle > full && middle < AUDIO_BLOCK && middle >= (full + AUDIO_BLOCK) / 2 - 1
            && middle <= (full + AUDIO_BLOCK) / 2 + 1);
    assert(consumed_at(&off, AUDIO_BLOCK * 2 + 2) == AUDIO_BLOCK);

    /* Interpolated samples lie between their neighbours on the ramp. */
    unsigned tail = consumed_at(&rate, 1000);
    assert(tail < AUDIO_BLOCK && rate.fraction);
    assert(block[0] == 0);
    for (unsigned i = 1; i < AUDIO_BLOCK; i++)
    {
        uint32_t position = (uint32_t)i * (65536 - 65536 * 6 / 100 * (3969 - 1000)
                / (3969 - 882));
        int expected = (int)(position >> 16);
        assert(block[i] >= expected && block[i] <= expected + 1);
        assert(block[i] >= block[i - 1]);
    }
    /* Back at full speed: half a sample or more of phase rounds up. */
    uint32_t fraction = rate.fraction;
    write_counter(AUDIO_TARGET);
    rate.average = audio_queue_level(&queue) << 4;
    assert(audio_player_block(&rate, &queue, block) == AUDIO_PLAY_SOUND);
    unsigned skip = fraction >> 15;
    assert(atomic_load(&queue.tail) == tail + skip + AUDIO_BLOCK && !rate.fraction);
    assert(block[0] == (int16_t)((tail + skip) & 0x3fff));
}

static void test_flush(void)
{
    struct audio_player player;

    audio_queue_init(&queue, samples);
    audio_player_init(&player, AUDIO_STRETCH_RATE);
    counter = 0;
    write_counter(AUDIO_TARGET * 2);
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_SOUND);
    /* The next block drops the queue, is silent and reports the flush once. */
    audio_queue_flush(&queue);
    memset(block, 1, sizeof(block));
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_FLUSHED);
    assert(!player.playing && !audio_queue_level(&queue) && !block[0]
            && !block[AUDIO_BLOCK - 1]);
    assert(atomic_load(&queue.underruns) == 0);
    assert(audio_queue_balance(&queue) == -1.0f);
    /* New sound plays only at the target, from its first sample. */
    write_counter(AUDIO_TARGET - 1);
    assert(audio_player_block(&player, &queue, block) == 0);
    audio_queue_flush(&queue);
    audio_queue_flush(&queue);
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_FLUSHED);
    uint16_t first = counter;
    write_counter(AUDIO_TARGET);
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_SOUND);
    assert(block[0] == (int16_t)(first & 0x3fff));
}

static void test_balance(void)
{
    struct audio_player player;

    audio_queue_init(&queue, samples);
    audio_player_init(&player, AUDIO_STRETCH_RATE);
    assert(audio_queue_balance(&queue) == -1.0f && audio_queue_fill(&queue) == 0.0f);
    write_counter(AUDIO_TARGET);
    assert(audio_queue_fill(&queue) == 1.0f);
    audio_player_block(&player, &queue, block);
    /* While playing, the average moves by 1/16 of the change per block. */
    assert(audio_queue_balance(&queue) == 0.0f);
    write_counter(AUDIO_TARGET * 2 - audio_queue_level(&queue) + AUDIO_BLOCK);
    audio_player_block(&player, &queue, block);
    float balance = audio_queue_balance(&queue);
    assert(balance > 0.0f && balance < 0.1f);
    for (int i = 0; i < 64; i++)
    {
        write_counter(AUDIO_BLOCK);
        audio_player_block(&player, &queue, block);
    }
    /* Above twice the target it stays at 1. */
    assert(audio_queue_balance(&queue) == 1.0f);
}

static void test_volume(void)
{
    int db = 99;

    assert(audio_volume_add(-6, 1) == -3 && audio_volume_add(-6, -2) == -12);
    assert(audio_volume_add(-3, 2) == 0 && audio_volume_add(-57, -2) == -60);
    assert(audio_volume_add(0, 0) == 0);
    assert(audio_volume_parse("-9", &db) && db == -9);
    assert(audio_volume_parse("-10", &db) && db == -9);
    assert(audio_volume_parse("0", &db) && db == 0);
    assert(audio_volume_parse("-60", &db) && db == -60);
    db = 99;
    const char *invalid[] = {"", "-61", "1", "x", "-6 ", "-6dB", "--6"};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
        assert(!audio_volume_parse(invalid[i], &db) && db == 99);
}

/* A codec model: a call fails before its write, or writes and then fails
   its check read, as scripted; otherwise it works. */
enum fault
{
    FAULT_NONE,
    FAULT_BEFORE,
    FAULT_AFTER
};

static struct
{
    bool muted;
    int db;
    enum fault next[16];
    unsigned calls, mutes, unmutes;
} codec;

static enum fault codec_step(void)
{
    enum fault f = codec.next[codec.calls < 16 ? codec.calls : 15];
    codec.calls++;
    return f;
}

static bool fake_mute(bool on)
{
    enum fault f = codec_step();
    if (f != FAULT_BEFORE)
        codec.muted = on;
    codec.mutes += on;
    codec.unmutes += !on;
    return f == FAULT_NONE;
}

static bool fake_volume(int db)
{
    enum fault f = codec_step();
    if (f != FAULT_BEFORE)
        codec.db = db;
    return f == FAULT_NONE;
}

static const struct audio_dac_ops fake_ops = {fake_mute, fake_volume, fake_volume};

/* The Mute setting the blocks run with */
static bool dac_mute_setting;

/* Runs blocks with these flags; only the first carries a flush. */
static void dac_blocks(struct audio_dac *dac, unsigned count, unsigned played, bool off, int db)
{
    for (unsigned i = 0; i < count; i++)
        audio_dac_update(dac, &fake_ops, i ? played & ~AUDIO_PLAY_FLUSHED : played, off,
                dac_mute_setting, db);
}

static void dac_case(enum fault mute_fault, enum fault unmute_fault)
{
    struct audio_dac dac;

    memset(&codec, 0, sizeof(codec));
    codec.muted = true;
    audio_dac_init(&dac);
    /* Silence keeps the start-up mute; sound sets the volume and unmutes. */
    dac_blocks(&dac, 3, 0, false, -6);
    assert(codec.muted && !codec.calls);
    dac_blocks(&dac, 2, AUDIO_PLAY_SOUND, false, -6);
    assert(!codec.muted && codec.db == -6 && codec.unmutes == 1);
    /* A volume change while playing */
    dac_blocks(&dac, 1, AUDIO_PLAY_SOUND, false, -9);
    assert(codec.db == -9);
    /* A flush mutes; a failed mute is retried while silent. */
    unsigned first = codec.calls;
    codec.next[first] = mute_fault;
    dac_blocks(&dac, 1, AUDIO_PLAY_FLUSHED, false, -9);
    assert(codec.mutes == 1 && codec.muted == (mute_fault != FAULT_BEFORE));
    dac_blocks(&dac, 3, 0, false, -9);
    assert(codec.muted && codec.mutes == (mute_fault == FAULT_NONE ? 1u : 2u));
    /* Sound again unmutes, whatever the mute's result; a failed unmute is
       retried on the next sound block. */
    codec.next[codec.calls + 1] = unmute_fault;
    dac_blocks(&dac, 1, AUDIO_PLAY_SOUND, false, -9);
    dac_blocks(&dac, 2, AUDIO_PLAY_SOUND, false, -9);
    assert(!codec.muted && codec.unmutes == (unmute_fault == FAULT_NONE ? 2u : 3u));
    /* Off: muted until on again, then unmuted with the next sound */
    dac_blocks(&dac, 3, 0, true, -9);
    assert(codec.muted);
    dac_blocks(&dac, 2, 0, false, -12);
    assert(codec.muted);
    dac_blocks(&dac, 1, AUDIO_PLAY_SOUND, false, -12);
    assert(!codec.muted && codec.db == -12);
    /* Mute while sound plays: muted at once and kept so; volume changes
       wait. Unmuted, the next sound block sets the volume and unmutes. */
    dac_mute_setting = true;
    dac_blocks(&dac, 4, AUDIO_PLAY_SOUND, false, -12);
    assert(codec.muted);
    dac_blocks(&dac, 2, AUDIO_PLAY_SOUND, false, -15);
    assert(codec.muted && codec.db == -12);
    dac_blocks(&dac, 1, AUDIO_PLAY_FLUSHED, false, -15);
    dac_blocks(&dac, 1, AUDIO_PLAY_SOUND, true, -15);
    assert(codec.muted);
    dac_mute_setting = false;
    dac_blocks(&dac, 1, AUDIO_PLAY_SOUND, false, -15);
    dac_blocks(&dac, 1, AUDIO_PLAY_SOUND, false, -15);
    assert(!codec.muted && codec.db == -15);
}

static void test_dac(void)
{
    static const enum fault faults[] = {FAULT_NONE, FAULT_BEFORE, FAULT_AFTER};
    struct audio_dac dac;

    for (unsigned m = 0; m < 3; m++)
        for (unsigned u = 0; u < 3; u++)
            dac_case(faults[m], faults[u]);
    /* An unmute that wrote but failed its check, then silence: muted again */
    memset(&codec, 0, sizeof(codec));
    codec.muted = true;
    audio_dac_init(&dac);
    codec.next[1] = FAULT_AFTER;
    dac_blocks(&dac, 1, AUDIO_PLAY_SOUND, false, -6);
    assert(!codec.muted);
    dac_blocks(&dac, 2, 0, true, -6);
    assert(codec.muted);
}

/* A test signal: two tones and a little noise */
static int16_t tone(unsigned n)
{
    static uint32_t noise = 1;

    noise = noise * 1664525u + 1013904223u;
    return (int16_t)(6000.0 * sin(n * 2 * M_PI * 441 / AUDIO_RATE)
            + 2500.0 * sin(n * 2 * M_PI * 137 / AUDIO_RATE) + (int)(noise >> 24) - 128);
}

static unsigned tone_count;

static void write_tone(size_t frames)
{
    int16_t stereo[2 * 1024];

    while (frames)
    {
        size_t count = frames < 1024 ? frames : 1024;
        for (size_t i = 0; i < count; i++)
            stereo[2 * i] = stereo[2 * i + 1] = tone(tone_count + (unsigned)i);
        assert(audio_queue_write(&queue, stereo, count) == count);
        tone_count += (unsigned)count;
        frames -= count;
    }
}

static void test_wsola_unchanged(void)
{
    struct audio_player player;

    audio_queue_init(&queue, samples);
    audio_player_init(&player, AUDIO_STRETCH_WSOLA);
    counter = 0;
    write_counter(AUDIO_TARGET - 1);
    assert(audio_player_block(&player, &queue, block) == 0);
    write_counter(AUDIO_BLOCK + 1);
    /* The start fades in; then samples are unchanged at r = 1. */
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_SOUND);
    for (unsigned i = 0; i < AUDIO_BLOCK; i++)
        assert(block[i] == (i < AUDIO_WSOLA_OVERLAP ? (int16_t)((i * weight(i)) >> 15)
                : (int16_t)i));
    for (unsigned b = 1; b < 60; b++)
    {
        write_counter(AUDIO_BLOCK);
        assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_SOUND);
        for (unsigned i = 0; i < AUDIO_BLOCK; i++)
            assert(block[i] == (int16_t)((b * AUDIO_BLOCK + i) & 0x3fff));
    }
    assert(player.ratio == 65536 && atomic_load(&queue.tail) == 59 * AUDIO_BLOCK);
}

/* The game at a fixed speed, 735-sample frames, the player every 10 ms:
   the ratio settles at 1 / speed (2.5 at most), input and output balance,
   the pitch stays, joins have no steps. */
static void test_wsola_ratio(void)
{
    static const double speeds[] = {0.8, 2.0 / 3, 0.5, 0.4};

    for (unsigned r = 0; r < sizeof(speeds) / sizeof(speeds[0]); r++)
    {
        struct audio_player player;
        unsigned used = 0, written = 0, searched = 0, crossings = 0, out = 0, under = 0;
        int last = 0, step = 0;
        double match = 0, ratios = 0, low = 9, high = 0, game_ms = 0;
        double want = speeds[r] < 0.4 ? 2.5 : 1 / speeds[r];

        audio_queue_init(&queue, samples);
        audio_player_init(&player, AUDIO_STRETCH_WSOLA);
        tone_count = 0;
        for (unsigned b = 0; b < 400; b++)
        {
            unsigned head = atomic_load(&queue.head);
            for (; game_ms <= b * 10.0; game_ms += 16.683 / speeds[r])
                write_tone(735);
            unsigned tail = atomic_load(&queue.tail), before = player.ratio;
            unsigned flags = audio_player_block(&player, &queue, block);
            /* The ratio moves by at most 0.1 per block. */
            assert(player.ratio <= before + 65536 / 10 && player.ratio + 65536 / 10 >= before);
            if (b < 200)
                continue;
            under += !(flags & AUDIO_PLAY_SOUND);
            written += atomic_load(&queue.head) - head;
            used += atomic_load(&queue.tail) - tail;
            searched += !!(flags & AUDIO_PLAY_SEARCHED);
            /* How well the next segment matches the continuation it fades
               from: normalized correlation over the overlap */
            double c = 0, e1 = 0, e2 = 0;
            for (unsigned i = 0; i < AUDIO_WSOLA_OVERLAP; i++)
            {
                double x = samples[(tail + AUDIO_BLOCK + i) & (AUDIO_QUEUE - 1)];
                double y = samples[(atomic_load(&queue.tail) + i) & (AUDIO_QUEUE - 1)];
                c += x * y;
                e1 += x * x;
                e2 += y * y;
            }
            match += c / sqrt(e1 * e2 + 1);
            double ratio = player.ratio / 65536.0;
            ratios += ratio;
            low = ratio < low ? ratio : low;
            high = ratio > high ? ratio : high;
            for (unsigned i = 0; i < AUDIO_BLOCK; i++, out++)
            {
                int value = block[i];
                if (out && (value < 0) != (last < 0))
                    crossings++;
                if (out && abs(value - last) > step)
                    step = abs(value - last);
                last = value;
            }
        }
        double mean = ratios / 200, rate = crossings * 100.0 / out;
        printf("wsola speed %.2f: ratio %.3f (%.2f-%.2f), used %u of %u written, %.3f "
                "crossings per 100, step %d, match %.3f, %u silent\n", speeds[r], mean, low,
                high, used, written, rate, step, match / 200, under);
        assert(fabs(mean - want) < want * 0.05 && high - low < 0.5);
        assert(!under && searched == 200);
        assert(abs((int)used - (int)written) < 1500);
        /* 441 Hz gives 2 crossings per 100 samples; the 137 Hz tone and the
           noise add a few. */
        assert(rate > 1.9 && rate < 2.2);
        /* The largest step of the signal is about 600; matched segments
           crossfade without cancelling. */
        assert(step < 900 && match / 200 > 0.95);
    }
}

/* With a 2.5 kHz tone a few samples off lose much of the match. */
static int16_t bright(unsigned n)
{
    return (int16_t)(tone(n) / 2 + 6000.0 * sin(n * 2 * M_PI * 2500 / AUDIO_RATE));
}

static void test_wsola_search(void)
{
    struct audio_player player;
    unsigned worse = 0;

    audio_player_init(&player, AUDIO_STRETCH_WSOLA);
    for (unsigned t = 0; t < 400; t++)
    {
        unsigned base = t * 997;
        int16_t (*signal)(unsigned) = t < 200 ? tone : bright;
        for (unsigned i = 0; i < AUDIO_WSOLA_OVERLAP; i++)
            player.match[i] = (int16_t)(signal(base + i) >> 4);
        for (unsigned i = 0; i < 2 * AUDIO_WSOLA_SEEK + AUDIO_WSOLA_OVERLAP; i++)
            player.range[i] = (int16_t)(signal(base + 77 + i) >> 4);
        unsigned last = 2 * AUDIO_WSOLA_SEEK, found = best_start(&player, 0, last, last / 2);
        float top = -1e30f, at = 0;
        for (unsigned start = 0; start <= last; start++)
        {
            int32_t c = 0, e = 0;
            for (unsigned i = 0; i < AUDIO_WSOLA_OVERLAP; i++)
            {
                c += player.match[i] * player.range[start + i];
                e += player.range[start + i] * player.range[start + i];
            }
            float value = score(c, e);
            top = value > top ? value : top;
            if (start == found)
                at = value;
        }
        /* Equal to the full search, or within 2% of it */
        worse += at < top;
        assert(at >= top * 0.98f);
    }
    printf("wsola search: %u of 400 below the full search\n", worse);
}

/* best_start with each energy summed afresh, as before running sums */
static unsigned fresh_start(const struct audio_player *player, unsigned first, unsigned last,
        unsigned nominal)
{
    int16_t match4[OVERLAP / COARSE], range4[(2 * SEEK + OVERLAP) / COARSE];
    const int16_t *match = player->match, *range = player->range;
    unsigned best = nominal, count = (last + OVERLAP) / COARSE;
    float top = -1e30f;

    for (unsigned i = 0; i < OVERLAP / COARSE; i++)
        match4[i] = (int16_t)((match[4 * i] + match[4 * i + 1] + match[4 * i + 2]
                + match[4 * i + 3]) >> 2);
    for (unsigned i = 0; i < count; i++)
        range4[i] = (int16_t)((range[4 * i] + range[4 * i + 1] + range[4 * i + 2]
                + range[4 * i + 3]) >> 2);
    for (unsigned k = (first + COARSE - 1) / COARSE; k * COARSE <= last; k++)
    {
        int32_t c = 0, e = 0;
        for (unsigned i = 0; i < OVERLAP / COARSE; i++)
        {
            c += match4[i] * range4[k + i];
            e += range4[k + i] * range4[k + i];
        }
        float value = score(c, e);
        unsigned start = k * COARSE;
        if (value > top || (value == top
                && (start > nominal ? start - nominal : nominal - start)
                < (best > nominal ? best - nominal : nominal - best)))
        {
            top = value;
            best = start;
        }
    }
    unsigned center = best;
    top = -1e30f;
    for (unsigned start = center > first + 3 ? center - 3 : first;
            start <= center + 3 && start <= last; start++)
    {
        int32_t c = 0, e = 0;
        for (unsigned i = 0; i < OVERLAP; i++)
        {
            c += match[i] * range[start + i];
            e += range[start + i] * range[start + i];
        }
        float value = score(c, e);
        if (value > top || (value == top
                && (start > nominal ? start - nominal : nominal - start)
                < (best > nominal ? best - nominal : nominal - best)))
        {
            top = value;
            best = start;
        }
    }
    return best;
}

/* audio_dot reading b as the PIE dot product does: aligned 16-byte blocks
   from the one holding b[0] to the one after b[n - 1]. Each block must lie
   in the player's array and its padding; a is match or match4. */
static const struct audio_player *dot_player;
static unsigned dot_calls;

static int32_t block_dot(const int16_t *a, const int16_t *b, unsigned n)
{
    const struct audio_player *p = dot_player;
    const int16_t *array = a == p->match ? p->range : p->range4;
    size_t size = a == p->match ? sizeof(p->range) : sizeof(p->range4);
    uintptr_t first = (uintptr_t)b & ~(uintptr_t)15, end = first + 16 * (n / 8 + 1);

    assert(a == p->match || a == p->match4);
    assert(!((uintptr_t)a & 15) && !((uintptr_t)array & 15) && n && !(n % 16));
    assert(first >= (uintptr_t)array && end <= (uintptr_t)array + size);
    dot_calls++;
    return audio_dot(a, b, n);
}

/* Running energies pick the same start as fresh sums: tones, noise, full
   scale and silence, over random search spans, with the reads of the PIE
   dot product. */
static void test_wsola_search_energies(void)
{
    struct audio_player player;

    audio_player_init(&player, AUDIO_STRETCH_WSOLA);
    player.dot = block_dot;
    dot_player = &player;
    dot_calls = 0;
    srand(7);
    for (unsigned t = 0; t < 4000; t++)
    {
        unsigned kind = t % 4, base = t * 331;
        for (unsigned i = 0; i < AUDIO_WSOLA_OVERLAP; i++)
            player.match[i] = (int16_t)((kind == 0 ? tone(base + i) : kind == 1
                    ? bright(base + i) : kind == 2 ? (rand() & 0xffff) - 32768 : 0) >> 4);
        for (unsigned i = 0; i < 2 * AUDIO_WSOLA_SEEK + AUDIO_WSOLA_OVERLAP; i++)
            player.range[i] = (int16_t)((kind == 0 ? tone(base + 50 + i) : kind == 1
                    ? bright(base + 50 + i) : kind == 2 ? (rand() & 1 ? 32767 : -32768)
                    : 0) >> 4);
        unsigned last = (unsigned)rand() % (2 * AUDIO_WSOLA_SEEK + 1);
        unsigned first = (unsigned)rand() % (last + 1);
        unsigned nominal = first + (unsigned)rand() % (last - first + 1);
        assert(best_start(&player, first, last, nominal)
                == fresh_start(&player, first, last, nominal));
    }
    assert(dot_calls >= 4000);
}

/* Two tones without noise, so both runs below get the same input */
static void write_tones(unsigned *n, size_t frames)
{
    int16_t stereo[2 * AUDIO_BLOCK];

    assert(frames <= AUDIO_BLOCK);
    for (size_t i = 0; i < frames; i++, (*n)++)
        stereo[2 * i] = stereo[2 * i + 1] = (int16_t)(6000.0 * sin(*n * 2 * M_PI * 441
                / AUDIO_RATE) + 2500.0 * sin(*n * 2 * M_PI * 137 / AUDIO_RATE));
    assert(audio_queue_write(&queue, stereo, frames) == frames);
}

/* A run at half speed with the PIE reads plays the same samples as with
   audio_dot. */
static void test_wsola_dot_blocks(void)
{
    uint64_t hashes[2];

    for (unsigned run = 0; run < 2; run++)
    {
        struct audio_player player;
        uint64_t hash = 14695981039346656037u;

        audio_queue_init(&queue, samples);
        audio_player_init(&player, AUDIO_STRETCH_WSOLA);
        if (run)
            player.dot = block_dot;
        dot_player = &player;
        dot_calls = 0;
        unsigned n = 0;
        while (n < AUDIO_TARGET + AUDIO_BLOCK)
            write_tones(&n, AUDIO_BLOCK);
        for (unsigned b = 0; b < 300; b++)
        {
            write_tones(&n, b < 50 ? AUDIO_BLOCK : AUDIO_BLOCK / 2);
            audio_player_block(&player, &queue, block);
            for (unsigned i = 0; i < AUDIO_BLOCK; i++)
                hash = (hash ^ (uint16_t)block[i]) * 1099511628211u;
        }
        hashes[run] = hash;
        assert(run ? dot_calls > 1000 : !dot_calls);
    }
    assert(hashes[0] == hashes[1]);
}

static void test_wsola_fades(void)
{
    struct audio_player player;

    audio_queue_init(&queue, samples);
    audio_player_init(&player, AUDIO_STRETCH_WSOLA);
    tone_count = 0;
    write_tone(AUDIO_TARGET + AUDIO_BLOCK);
    int16_t last[AUDIO_BLOCK];
    unsigned played = 0;
    while (audio_player_block(&player, &queue, block) & AUDIO_PLAY_SOUND)
    {
        memcpy(last, block, sizeof(last));
        played++;
    }
    /* Without writes, a shortage block fades out over at most the overlap,
       then silence. */
    assert(atomic_load(&queue.underruns) == 1 && !player.playing && played >= 10);
    int start = 0;
    for (unsigned i = 0; i < 64; i++)
        start = abs(last[i]) > start ? abs(last[i]) : start;
    assert(start > 500);
    /* The fade runs over what was left: its last quarter is much quieter
       than its first. */
    unsigned length = AUDIO_WSOLA_OVERLAP;
    while (length && !last[length - 1])
        length--;
    double head = 0, end = 0;
    for (unsigned i = 0; i < length / 4; i++)
    {
        head += (double)last[i] * last[i];
        end += (double)last[length - 1 - i] * last[length - 1 - i];
    }
    printf("wsola shortage fade: %u samples, end/start energy %.3f\n", length, end / head);
    assert(length >= 32 && end < head * 0.2);
    for (unsigned i = AUDIO_WSOLA_OVERLAP; i < AUDIO_BLOCK; i++)
        assert(!last[i]);
    assert(abs(last[AUDIO_WSOLA_OVERLAP - 1]) < 100);
    assert(audio_player_block(&player, &queue, block) == 0 && !block[0]);
    /* A restart fades in from 0. */
    audio_queue_init(&queue, samples);
    write_tone(AUDIO_TARGET);
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_SOUND);
    assert(abs(block[0]) < 200 && abs(block[1]) < 400);
}

/* A speaker or stretch change flushes and restarts at the target. */
static void test_select(void)
{
    struct audio_player player;

    audio_queue_init(&queue, samples);
    audio_player_init(&player, AUDIO_STRETCH_WSOLA);
    assert(!audio_player_select(&player, &queue, true, AUDIO_STRETCH_WSOLA));
    tone_count = 0;
    write_tone(AUDIO_TARGET * 2);
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_SOUND);
    assert(audio_player_select(&player, &queue, true, AUDIO_STRETCH_RATE));
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_FLUSHED);
    assert(!audio_queue_level(&queue) && !block[0]);
    write_tone(AUDIO_TARGET);
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_SOUND);
    assert(atomic_load(&queue.tail) == AUDIO_TARGET * 2 + AUDIO_BLOCK);
    /* Off and on again: one change each, then a flush. While off, each
       idle block drops what is queued and the pending flush. */
    assert(audio_player_select(&player, &queue, false, AUDIO_STRETCH_RATE) && !player.on);
    audio_player_idle(&player, &queue);
    assert(!audio_queue_level(&queue) && !player.playing && !atomic_load(&queue.smooth));
    write_tone(AUDIO_TARGET);
    audio_player_idle(&player, &queue);
    assert(!audio_queue_level(&queue) && !audio_queue_ahead(&queue));
    assert(player.flushes == atomic_load(&queue.flushes));
    assert(!audio_player_select(&player, &queue, false, AUDIO_STRETCH_RATE));
    assert(audio_player_select(&player, &queue, true, AUDIO_STRETCH_OFF) && player.on);
    assert(audio_player_block(&player, &queue, block) == AUDIO_PLAY_FLUSHED);
    assert(player.stretch == AUDIO_STRETCH_OFF && !player.playing);
}

/* Writer and player on two threads: each played sample follows the last,
   also across shortages, since the queue never drops samples here. */
#define THREAD_SAMPLES 400000u

static void *writer_main(void *arg)
{
    int16_t stereo[2 * 64];
    unsigned sent = 0;

    (void)arg;
    while (sent < THREAD_SAMPLES)
    {
        unsigned count = (unsigned)rand() % 64 + 1;
        if (count > THREAD_SAMPLES - sent)
            count = THREAD_SAMPLES - sent;
        for (unsigned i = 0; i < count; i++)
            stereo[2 * i] = stereo[2 * i + 1] = (int16_t)((sent + i) & 0x3fff);
        sent += (unsigned)audio_queue_write(&queue, stereo, count);
        sched_yield();
    }
    return NULL;
}

/* Drains a queue with WSOLA from a start level for up to a number of
   blocks, with input at a given rate (per mille of full speed). Queued
   samples are small; the other ring cells hold a sentinel, so a read past
   head shows in the output too. */
static void drain(unsigned start, unsigned permille, unsigned base, unsigned blocks)
{
    static int16_t stereo[2 * AUDIO_QUEUE];
    struct audio_player player;
    unsigned written = 0, wanted = 0;

    for (unsigned i = 0; i < AUDIO_QUEUE; i++)
        samples[i] = 30000;
    audio_queue_init(&queue, samples);
    atomic_store(&queue.head, base);
    atomic_store(&queue.tail, base);
    audio_player_init(&player, AUDIO_STRETCH_WSOLA);
    for (unsigned i = 0; i < 2 * AUDIO_QUEUE; i++)
        stereo[i] = (int16_t)((int)(i * 7919 % 2001) - 1000);
    assert(audio_queue_write(&queue, stereo, start) == start);
    bool started = false;
    for (unsigned b = 0; b < blocks; b++)
    {
        wanted += AUDIO_BLOCK * permille;
        unsigned count = wanted / 1000 - written;
        written += (unsigned)audio_queue_write(&queue, stereo, count);
        unsigned tail = atomic_load(&queue.tail);
        bool was_playing = player.playing;
        unsigned played = audio_player_block(&player, &queue, block);
        /* The first stretched block after a start advances about block / r. */
        if (!was_playing && player.playing)
            started = true;
        else if (started && (played & AUDIO_PLAY_SEARCHED))
        {
            unsigned used = atomic_load(&queue.tail) - tail;
            assert(used <= AUDIO_BLOCK * 65536 / player.ratio + AUDIO_WSOLA_SEEK + 1);
            started = false;
        }
        for (unsigned i = 0; i < AUDIO_BLOCK; i++)
            assert(abs(block[i]) <= 1000);
        unsigned level = atomic_load(&queue.head) - atomic_load(&queue.tail);
        assert(level <= AUDIO_QUEUE);
        if (player.playing)
            assert(audio_queue_ahead(&queue) + AUDIO_BLOCK == level);
        if (!permille && !(played & AUDIO_PLAY_SOUND))
            break;
    }
    assert(!atomic_load(&bad_reads));
}

/* Every start level, empty input and slow input, the counters near their
   wrap, and a change from full speed to half speed. */
static void test_wsola_bounds(void)
{
    unsigned runs = 0;

    for (unsigned start = AUDIO_TARGET; start <= AUDIO_QUEUE; start += 37, runs++)
    {
        drain(start, 0, 0, 400);
        /* With input, every 4th level, until the ratio settles */
        if (runs % 4 == 0)
            drain(start, 450, 0, 120);
    }
    drain(AUDIO_QUEUE, 0, 0, 400);
    drain(AUDIO_TARGET, 900, 0xfffff000u, 400);
    drain(AUDIO_QUEUE - 1, 380, 0xffffffffu - AUDIO_QUEUE, 400);
    /* Full speed, then half: the first stretched block starts near block / r. */
    struct audio_player player;
    audio_queue_init(&queue, samples);
    audio_player_init(&player, AUDIO_STRETCH_WSOLA);
    tone_count = 0;
    write_tone(AUDIO_TARGET + AUDIO_BLOCK);
    bool stretched = false;
    for (unsigned b = 0; b < 300; b++)
    {
        write_tone(b < 50 ? AUDIO_BLOCK : AUDIO_BLOCK / 2);
        unsigned tail = atomic_load(&queue.tail), ratio = player.ratio;
        unsigned played = audio_player_block(&player, &queue, block);
        assert(played & AUDIO_PLAY_SOUND);
        if ((played & AUDIO_PLAY_SEARCHED) && !stretched)
        {
            unsigned used = atomic_load(&queue.tail) - tail;
            stretched = true;
            assert(ratio == 65536);
            assert(used >= AUDIO_BLOCK * 65536 / player.ratio - AUDIO_WSOLA_SEEK
                    && used <= AUDIO_BLOCK * 65536 / player.ratio + AUDIO_WSOLA_SEEK);
        }
    }
    assert(stretched && player.ratio > 65536 * 3 / 2 && !atomic_load(&bad_reads));

    /* Guards, from states the player does not reach itself: a shortage with
       less than a block queued never moves tail past head; a nominal start
       past the search range still searches within it. */
    audio_queue_init(&queue, samples);
    audio_player_init(&player, AUDIO_STRETCH_WSOLA);
    write_tone(300);
    player.playing = true;
    player.average = 300 << 4;
    audio_player_block(&player, &queue, block);
    assert(!player.playing && atomic_load(&queue.tail) == atomic_load(&queue.head));
    audio_queue_init(&queue, samples);
    write_tone(AUDIO_QUEUE);
    player.playing = true;
    player.average = 1000 << 4;
    player.ratio = 2 * 65536;
    player.input = AUDIO_BLOCK << 15;
    player.head_seen = atomic_load(&queue.head);
    player.lag = 900 << 16;
    assert(audio_player_block(&player, &queue, block) & AUDIO_PLAY_SEARCHED);
    assert(atomic_load(&queue.tail) <= AUDIO_BLOCK + AUDIO_WSOLA_SEEK);
    assert(!atomic_load(&bad_reads));
    printf("wsola bounds: %u start levels, wraps and a change to half speed\n", runs);
}

/* With WSOLA the writer makes 735-sample frames at half the speed of the
   player's blocks (one block stands for 10 ms) and the output is stretched:
   only the reads and the queue are checked. */
static atomic_uint player_blocks;
static atomic_bool writer_done;

static void *slow_writer_main(void *arg)
{
    int16_t stereo[2 * 735];
    unsigned frames = 0;

    (void)arg;
    memset(stereo, 0, sizeof(stereo));
    while (frames < 600)
    {
        /* Frame n is due at n x 16.683 ms x 2 */
        if (frames * 33366u <= atomic_load(&player_blocks) * 10000u)
        {
            audio_queue_write(&queue, stereo, 735);
            frames++;
        }
        else
            sched_yield();
    }
    atomic_store(&writer_done, true);
    return NULL;
}

static void test_threads_wsola(void)
{
    struct audio_player player;
    pthread_t writer;
    unsigned blocks = 0, searched = 0;

    audio_queue_init(&queue, samples);
    audio_player_init(&player, AUDIO_STRETCH_WSOLA);
    assert(pthread_create(&writer, NULL, slow_writer_main, NULL) == 0);
    while (!atomic_load(&writer_done))
    {
        unsigned played = audio_player_block(&player, &queue, block);
        blocks += !!(played & AUDIO_PLAY_SOUND);
        searched += !!(played & AUDIO_PLAY_SEARCHED);
        atomic_fetch_add(&player_blocks, 1);
        /* Gives the writer time to make the frames due. */
        for (int i = 0; i < 20; i++)
            sched_yield();
    }
    pthread_join(writer, NULL);
    assert(!atomic_load(&bad_reads) && searched > blocks / 2);
    printf("threads wsola: %u blocks, %u stretched\n", blocks, searched);
}

static void test_threads(void)
{
    struct audio_player player;
    pthread_t writer;
    unsigned played = 0;

    audio_queue_init(&queue, samples);
    audio_player_init(&player, AUDIO_STRETCH_OFF);
    assert(pthread_create(&writer, NULL, writer_main, NULL) == 0);
    while (played + AUDIO_TARGET < THREAD_SAMPLES)
    {
        if (!(audio_player_block(&player, &queue, block) & AUDIO_PLAY_SOUND))
        {
            sched_yield();
            continue;
        }
        for (unsigned i = 0; i < AUDIO_BLOCK; i++)
            assert(block[i] == (int16_t)((played + i) & 0x3fff));
        played += AUDIO_BLOCK;
    }
    pthread_join(writer, NULL);
    printf("threads: %u samples played, %u shortages\n", played,
            atomic_load(&queue.underruns));
}

/* Peak of the settled output for a full-scale/4 sine at hz */
static double high_pass_gain(unsigned corner, double hz)
{
    struct audio_high_pass filter;
    static int16_t wave[AUDIO_RATE];
    double peak = 0;

    audio_high_pass_init(&filter, corner);
    for (unsigned i = 0; i < AUDIO_RATE; i++)
        wave[i] = (int16_t)lround(8192 * sin(2 * M_PI * hz * i / AUDIO_RATE));
    audio_high_pass_block(&filter, wave, AUDIO_RATE);
    for (unsigned i = AUDIO_RATE / 2; i < AUDIO_RATE; i++)
        peak = fmax(peak, abs(wave[i]));
    return peak / 8192;
}

static void test_high_pass(void)
{
    static const double tones[] = {50, 100, 200, 400, 1000, 5000};
    struct audio_high_pass filter;
    int16_t data[AUDIO_BLOCK];

    for (unsigned corner = 200; corner <= 300; corner += 100)
        for (unsigned t = 0; t < sizeof(tones) / sizeof(tones[0]); t++)
        {
            double want = 1 / sqrt(1 + pow(corner / tones[t], 4));
            double got = high_pass_gain(corner, tones[t]);
            assert(fabs(20 * log10(got / want)) < 0.2);
        }
    /* -3 dB at the P4C5 corner */
    assert(fabs(20 * log10(high_pass_gain(300, 300)) + 3.01) < 0.2);
    /* DC goes to 0. */
    audio_high_pass_init(&filter, 200);
    for (unsigned b = 0; b < 20; b++)
    {
        for (unsigned i = 0; i < AUDIO_BLOCK; i++)
            data[i] = 10000;
        audio_high_pass_block(&filter, data, AUDIO_BLOCK);
    }
    for (unsigned i = 0; i < AUDIO_BLOCK; i++)
        assert(abs(data[i]) <= 1);
    /* A step from -32768 to 32767 overshoots: saturated, not wrapped. */
    audio_high_pass_init(&filter, 200);
    for (unsigned i = 0; i < AUDIO_BLOCK; i++)
        data[i] = i < AUDIO_BLOCK / 2 ? -32768 : 32767;
    audio_high_pass_block(&filter, data, AUDIO_BLOCK);
    assert(data[AUDIO_BLOCK / 2] == 32767);
    for (unsigned i = AUDIO_BLOCK / 2 + 1; i < AUDIO_BLOCK; i++)
        assert(abs(data[i] - data[i - 1]) < 4096);
    /* 10 s of DC (both signs, also full scale), then 1 s of silence: the
       last second of DC and the last half second of silence stay within
       1 LSB (full-scale DC at 100 Hz leaves +-1 from the output rounding). */
    static const unsigned corners[] = {AUDIO_HIGH_PASS_MIN_HZ, 150, 200, 300, 500,
        AUDIO_HIGH_PASS_MAX_HZ};
    static const int levels[] = {10000, -10000, 32767, -32768, 1, -1};
    for (unsigned c = 0; c < sizeof(corners) / sizeof(corners[0]); c++)
        for (unsigned l = 0; l < sizeof(levels) / sizeof(levels[0]); l++)
        {
            audio_high_pass_init(&filter, corners[c]);
            for (unsigned b = 0; b < 1100; b++)
            {
                for (unsigned i = 0; i < AUDIO_BLOCK; i++)
                    data[i] = (int16_t)(b < 1000 ? levels[l] : 0);
                /* Even blocks in two calls */
                unsigned first = b & 1 ? AUDIO_BLOCK : 7;
                audio_high_pass_block(&filter, data, first);
                audio_high_pass_block(&filter, data + first, AUDIO_BLOCK - first);
                if ((b >= 900 && b < 1000) || b >= 1050)
                    for (unsigned i = 0; i < AUDIO_BLOCK; i++)
                        assert(abs(data[i]) <= 1);
            }
        }
    /* Reset: after other sound, the same input gives the same output as a
       new filter. */
    audio_high_pass_init(&filter, 200);
    for (unsigned i = 0; i < AUDIO_BLOCK; i++)
        data[i] = (int16_t)(i & 1 ? 20000 : -20000);
    audio_high_pass_block(&filter, data, AUDIO_BLOCK);
    int16_t again[AUDIO_BLOCK];
    for (unsigned i = 0; i < AUDIO_BLOCK; i++)
        data[i] = again[i] = (int16_t)(i * 37);
    audio_high_pass_reset(&filter);
    audio_high_pass_block(&filter, data, AUDIO_BLOCK);
    struct audio_high_pass fresh;
    audio_high_pass_init(&fresh, 200);
    audio_high_pass_block(&fresh, again, AUDIO_BLOCK);
    assert(!memcmp(data, again, sizeof(data)));
}

static void test_slots(void)
{
    static int16_t frames[AUDIO_I2S_FRAMES * 2 * 2];
    struct audio_slots slots = {frames, 0};
    int16_t mono[AUDIO_BLOCK];
    unsigned in = 0, out = 0, writes = 0;

    for (unsigned b = 0; b < 1000; b++)
    {
        for (unsigned i = 0; i < AUDIO_BLOCK; i++)
            mono[i] = (int16_t)(in + i);
        in += AUDIO_BLOCK;
        for (bool ready = audio_slots_add(&slots, mono); ready; ready = audio_slots_take(&slots))
        {
            for (unsigned i = 0; i < AUDIO_I2S_FRAMES; i++)
            {
                assert(frames[2 * i] == (int16_t)(out + i));
                assert(frames[2 * i + 1] == frames[2 * i]);
            }
            out += AUDIO_I2S_FRAMES;
            writes++;
        }
        assert(slots.count < AUDIO_I2S_FRAMES);
        assert(in - out == slots.count);
    }
    /* 64-byte cache lines; one write per buffer: 441000 frames in 984 buffers */
    assert(AUDIO_I2S_FRAMES * 4 % 64 == 0);
    assert(writes == 1000 * AUDIO_BLOCK / AUDIO_I2S_FRAMES);
    printf("slots: %u frames in %u whole buffers, %u left\n", out, writes, slots.count);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "threads"))
    {
        test_threads();
        test_threads_wsola();
    }
    else
    {
        test_queue();
        test_start_and_shortage();
        test_stretch();
        test_flush();
        test_balance();
        test_volume();
        test_dac();
        test_wsola_unchanged();
        test_wsola_ratio();
        test_wsola_search();
        test_wsola_search_energies();
        test_wsola_dot_blocks();
        test_wsola_fades();
        test_wsola_bounds();
        test_select();
        test_slots();
        test_high_pass();
    }
    assert(!atomic_load(&bad_reads));
    printf("PASS\n");
    return 0;
}
