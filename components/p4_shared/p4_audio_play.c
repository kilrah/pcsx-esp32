/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_audio_play.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Stretch from 90 ms down to two blocks, up to 6% slower. The level
   settles where the stretch matches the game's shortfall. */
#define STRETCH_START (AUDIO_RATE * 90 / 1000)
#define STRETCH_FULL (AUDIO_BLOCK * 2)
#define STRETCH_MAX (65536u * 6 / 100)

/* WSOLA ratio: real time against the input's time, corrected by up to
   +-50% toward a 60 ms level; from 1 to 2.5; changed by at most 0.1 per
   block. */
#define RATIO_ONE 65536u
#define RATIO_MAX (65536u * 5 / 2)
#define RATIO_SLEW (65536u * 10 / 100)
#ifndef RATIO_LEVEL
#define RATIO_LEVEL (AUDIO_RATE * 60 / 1000)
#endif
#define OVERLAP AUDIO_WSOLA_OVERLAP
#define SEEK AUDIO_WSOLA_SEEK
/* The search starts at least this far past the last segment. */
#define SEEK_FLOOR 16
/* Samples needed past the last segment's end for a block, as the level
   below which play stops */
#define WSOLA_NEED (AUDIO_BLOCK + SEEK + 1)
#define COARSE AUDIO_WSOLA_COARSE

bool audio_slots_add(struct audio_slots *slots, const int16_t *mono)
{
    int16_t *to = slots->frames + 2 * slots->count;

    for (unsigned i = 0; i < AUDIO_BLOCK; i++)
        to[2 * i] = to[2 * i + 1] = mono[i];
    slots->count += AUDIO_BLOCK;
    return slots->count >= AUDIO_I2S_FRAMES;
}

bool audio_slots_take(struct audio_slots *slots)
{
    slots->count -= AUDIO_I2S_FRAMES;
    memmove(slots->frames, slots->frames + 2 * AUDIO_I2S_FRAMES,
            slots->count * 2 * sizeof(*slots->frames));
    return slots->count >= AUDIO_I2S_FRAMES;
}

void audio_queue_init(struct audio_queue *queue, int16_t *samples)
{
    queue->samples = samples;
    atomic_store(&queue->head, 0);
    atomic_store(&queue->tail, 0);
    atomic_store(&queue->smooth, 0);
    atomic_store(&queue->underruns, 0);
    atomic_store(&queue->flushes, 0);
    atomic_store(&queue->lookback, 0);
}

/* Tail first: head only grows, so the difference never goes negative even
   while both sides move. */
unsigned audio_queue_level(struct audio_queue *queue)
{
    unsigned tail = atomic_load(&queue->tail);
    unsigned level = atomic_load(&queue->head) - tail;

    return level < AUDIO_QUEUE ? level : AUDIO_QUEUE;
}

size_t audio_queue_write(struct audio_queue *queue, const int16_t *stereo, size_t frames)
{
    unsigned head = atomic_load(&queue->head);
    unsigned room = AUDIO_QUEUE - (head - atomic_load(&queue->tail));

    if (frames > room)
        frames = room;
    /* One speaker: mix both channels. */
    for (size_t i = 0; i < frames; i++)
        queue->samples[(head + i) & (AUDIO_QUEUE - 1)] =
                (int16_t)(((int32_t)stereo[2 * i] + stereo[2 * i + 1]) >> 1);
    atomic_store(&queue->head, head + (unsigned)frames);
    return frames;
}

void audio_queue_flush(struct audio_queue *queue)
{
    atomic_fetch_add(&queue->flushes, 1);
}

float audio_queue_balance(struct audio_queue *queue)
{
    float balance = ((float)atomic_load(&queue->smooth) - AUDIO_TARGET) / AUDIO_TARGET;

    return balance > 1.0f ? 1.0f : balance;
}

unsigned audio_queue_ahead(struct audio_queue *queue)
{
    unsigned level = audio_queue_level(queue), back = atomic_load(&queue->lookback);

    return level > back ? level - back : 0;
}

float audio_queue_fill(struct audio_queue *queue)
{
    return (float)audio_queue_ahead(queue) / AUDIO_TARGET;
}

void audio_player_init(struct audio_player *player, enum audio_stretch stretch)
{
    memset(player, 0, sizeof(*player));
    player->dot = audio_dot;
    player->stretch = stretch;
    player->on = true;
    player->ratio = RATIO_ONE;
    player->input = AUDIO_BLOCK << 16;
}

bool audio_player_select(struct audio_player *player, struct audio_queue *queue, bool on,
        enum audio_stretch stretch)
{
    if (on == player->on && stretch == player->stretch)
        return false;
    player->on = on;
    player->stretch = stretch;
    audio_queue_flush(queue);
    return true;
}

/* The read speed for the averaged level, 65536 for unchanged samples */
static uint32_t player_step(const struct audio_player *player, unsigned smooth)
{
    if (player->stretch != AUDIO_STRETCH_RATE || smooth >= STRETCH_START)
        return 65536;
    unsigned depth = STRETCH_START - smooth;
    if (depth > STRETCH_START - STRETCH_FULL)
        depth = STRETCH_START - STRETCH_FULL;
    return 65536 - STRETCH_MAX * depth / (STRETCH_START - STRETCH_FULL);
}

/* Host tests define AUDIO_PLAY_CHECK to check each read against the
   queued samples. */
#ifndef AUDIO_PLAY_CHECK
#define AUDIO_PLAY_CHECK(queue, index) ((void)0)
#endif

static int16_t sample(const struct audio_queue *queue, unsigned index)
{
    AUDIO_PLAY_CHECK(queue, index);
    return queue->samples[index & (AUDIO_QUEUE - 1)];
}

/* Crossfade weight of overlap sample i, Q15 */
static int32_t weight(unsigned i)
{
    return (int32_t)((2 * i + 1) * (32768 / (2 * OVERLAP)));
}

static uint32_t wsola_ratio(const struct audio_player *player, unsigned smooth)
{
    /* A block of output for the input of one block, then the level
       correction: 1.5 times when empty, 1 at RATIO_LEVEL, 0.5 at twice it.
       At full speed with the queue above RATIO_LEVEL this stays at 1. */
    uint64_t speed = ((uint64_t)AUDIO_BLOCK << 32) / (player->input > 65536 ? player->input
            : 65536);
    int64_t correction = 65536 + 32768 * ((int64_t)RATIO_LEVEL - smooth) / RATIO_LEVEL;
    if (correction < 32768)
        correction = 32768;
    uint64_t ratio = speed * (uint64_t)correction >> 16;
    uint32_t target = ratio > RATIO_MAX ? RATIO_MAX : ratio < RATIO_ONE ? RATIO_ONE
            : (uint32_t)ratio;
    if (target > player->ratio + RATIO_SLEW)
        return player->ratio + RATIO_SLEW;
    if (target + RATIO_SLEW < player->ratio)
        return player->ratio - RATIO_SLEW;
    return target;
}

int32_t audio_dot(const int16_t *a, const int16_t *b, unsigned n)
{
    int32_t sum = 0;

    for (unsigned i = 0; i < n; i++)
        sum += a[i] * b[i];
    return sum;
}

/* Normalized match of the template, larger is better: c * |c| / e. */
static float score(int32_t c, int32_t e)
{
    return (float)c * (float)(c < 0 ? -c : c) / (float)(e > 0 ? e : 1);
}

/* The start in player->range, from first to last, that matches
   player->match best: a search on 4x decimated samples, then +-3 around
   the best at full rate. Ties keep the one nearest to nominal. Each
   start's energy comes from the last one's: the sample entering is added,
   the one leaving taken off. */
static unsigned best_start(struct audio_player *player, unsigned first, unsigned last,
        unsigned nominal)
{
    int16_t *match4 = player->match4, *range4 = player->range4;
    const int16_t *match = player->match, *range = player->range;
    unsigned best = nominal, count = (last + OVERLAP) / COARSE;
    unsigned k = (first + COARSE - 1) / COARSE;
    float top = -1e30f;
    int32_t e = 0;

    for (unsigned i = 0; i < OVERLAP / COARSE; i++)
        match4[i] = (int16_t)((match[4 * i] + match[4 * i + 1] + match[4 * i + 2]
                + match[4 * i + 3]) >> 2);
    for (unsigned i = 0; i < count; i++)
        range4[i] = (int16_t)((range[4 * i] + range[4 * i + 1] + range[4 * i + 2]
                + range[4 * i + 3]) >> 2);
    if (k * COARSE <= last)
        for (unsigned i = 0; i < OVERLAP / COARSE; i++)
            e += range4[k + i] * range4[k + i];
    for (; k * COARSE <= last; k++)
    {
        float value = score(player->dot(match4, range4 + k, OVERLAP / COARSE), e);
        unsigned start = k * COARSE;
        if (value > top || (value == top
                && (start > nominal ? start - nominal : nominal - start)
                < (best > nominal ? best - nominal : nominal - best)))
        {
            top = value;
            best = start;
        }
        if ((k + 1) * COARSE <= last)
            e += range4[k + OVERLAP / COARSE] * range4[k + OVERLAP / COARSE]
                    - range4[k] * range4[k];
    }
    unsigned center = best, start = center > first + 3 ? center - 3 : first;
    top = -1e30f;
    e = 0;
    for (unsigned i = 0; i < OVERLAP; i++)
        e += range[start + i] * range[start + i];
    for (; start <= center + 3 && start <= last; start++)
    {
        float value = score(player->dot(match, range + start, OVERLAP), e);
        if (value > top || (value == top
                && (start > nominal ? start - nominal : nominal - start)
                < (best > nominal ? best - nominal : nominal - best)))
        {
            top = value;
            best = start;
        }
        if (start + 1 <= center + 3 && start + 1 <= last)
            e += range[start + OVERLAP] * range[start + OVERLAP] - range[start] * range[start];
    }
    return best;
}

/* While playing, tail is the start of the segment that played last, so
   the search can look back into it; the level that counts starts past it.
   r = 1 plays samples unchanged. */
static unsigned wsola_block(struct audio_player *player, struct audio_queue *queue,
        int16_t block[AUDIO_BLOCK])
{
    unsigned raw = audio_queue_level(queue), tail = atomic_load(&queue->tail);
    unsigned level = !player->playing ? raw : raw > AUDIO_BLOCK ? raw - AUDIO_BLOCK : 0;

    if (!player->playing && level >= AUDIO_TARGET)
    {
        /* A start fades in over the overlap. The ratio and the input speed
           carry over a shortage: the game's speed has not changed. */
        player->playing = true;
        player->average = level << 4;
        player->lag = 0;
        player->head_seen = atomic_load(&queue->head);
        atomic_store(&queue->lookback, AUDIO_BLOCK);
        for (unsigned i = 0; i < AUDIO_BLOCK; i++)
        {
            int32_t x = sample(queue, tail + i);
            block[i] = (int16_t)(i < OVERLAP ? (x * weight(i)) >> 15 : x);
        }
        atomic_store(&queue->smooth, raw - AUDIO_BLOCK);
        return AUDIO_PLAY_SOUND;
    }
    if (player->playing && level < WSOLA_NEED)
    {
        /* A shortage fades out what is left of the continuation; silence
           follows until the target is queued. tail never passes head. */
        unsigned fade = level < OVERLAP ? level : OVERLAP;
        player->playing = false;
        atomic_fetch_add(&queue->underruns, 1);
        for (unsigned i = 0; i < AUDIO_BLOCK; i++)
            block[i] = (int16_t)(i < fade ? (sample(queue, tail + AUDIO_BLOCK + i)
                    * (32768 - weight(i * OVERLAP / fade))) >> 15 : 0);
        atomic_store(&queue->tail, tail + (raw < AUDIO_BLOCK + fade ? raw : AUDIO_BLOCK + fade));
        atomic_store(&queue->lookback, 0);
        atomic_store(&queue->smooth, level - fade);
        return AUDIO_PLAY_SOUND;
    }
    if (!player->playing)
    {
        atomic_store(&queue->smooth, level);
        memset(block, 0, AUDIO_BLOCK * sizeof(*block));
        return 0;
    }

    player->average += level - (player->average >> 4);
    unsigned smooth = player->average >> 4;
    atomic_store(&queue->smooth, smooth);
    unsigned head = atomic_load(&queue->head);
    int64_t written = (int64_t)(head - player->head_seen) << 16;
    player->head_seen = head;
    player->input += (int32_t)((written - player->input) / 8);
    player->ratio = wsola_ratio(player, smooth);
    unsigned result = AUDIO_PLAY_SOUND, next = AUDIO_BLOCK;
    if (player->ratio == RATIO_ONE)
        player->lag = 0;
    else
    {
        /* lag is the nominal start of the next segment past tail before this
           block's advance; it keeps the mean advance at block / r and stays
           within +-SEEK of the last advance. The search stays past the last
           segment and within the samples queued (WSOLA_NEED). */
        player->lag += (int32_t)(((uint64_t)AUDIO_BLOCK << 32) / player->ratio);
        int nominal = player->lag >> 16;
        int low = nominal - SEEK > SEEK_FLOOR ? nominal - SEEK : SEEK_FLOOR;
        int top = (int)(AUDIO_BLOCK + SEEK);
        int high = nominal + SEEK < top ? nominal + SEEK : top;
        if (low > high)
            low = high;
        nominal = nominal < low ? low : nominal > high ? high : nominal;
        for (unsigned i = 0; i < OVERLAP; i++)
            player->match[i] = (int16_t)(sample(queue, tail + AUDIO_BLOCK + i) >> 4);
        for (int i = 0; i < high - low + OVERLAP; i++)
            player->range[i] = (int16_t)(sample(queue, tail + low + i) >> 4);
        next = low + best_start(player, 0, high - low, nominal - low);
        player->lag -= (int32_t)(next << 16);
        result |= AUDIO_PLAY_SEARCHED;
    }
    /* Crossfade from the continuation of the last segment into the next. */
    for (unsigned i = 0; i < AUDIO_BLOCK; i++)
    {
        int32_t b = sample(queue, tail + next + i);
        if (i < OVERLAP && next != AUDIO_BLOCK)
        {
            int32_t a = sample(queue, tail + AUDIO_BLOCK + i);
            b = a + (((b - a) * weight(i)) >> 15);
        }
        block[i] = (int16_t)b;
    }
    atomic_store(&queue->tail, tail + next);
    return result;
}

void audio_player_idle(struct audio_player *player, struct audio_queue *queue)
{
    player->flushes = atomic_load(&queue->flushes);
    atomic_store(&queue->tail, atomic_load(&queue->head));
    atomic_store(&queue->lookback, 0);
    atomic_store(&queue->smooth, 0);
    player->playing = false;
}

unsigned audio_player_block(struct audio_player *player, struct audio_queue *queue,
        int16_t block[AUDIO_BLOCK])
{
    unsigned flushes = atomic_load(&queue->flushes);
    unsigned result = 0;

    if (flushes != player->flushes)
    {
        player->flushes = flushes;
        atomic_store(&queue->tail, atomic_load(&queue->head));
        atomic_store(&queue->lookback, 0);
        player->playing = false;
        result = AUDIO_PLAY_FLUSHED;
    }
    if (player->stretch == AUDIO_STRETCH_WSOLA)
        return result | wsola_block(player, queue, block);
    unsigned level = audio_queue_level(queue);

    /* Start, or restart after a shortage, only with the target queued, so
       the next frame never finds an almost empty queue. */
    if (!player->playing && level >= AUDIO_TARGET)
    {
        player->playing = true;
        player->average = level << 4;
        player->fraction = 0;
    }
    else if (player->playing && level < AUDIO_BLOCK + 2)
    {
        player->playing = false;
        atomic_fetch_add(&queue->underruns, 1);
    }
    if (!player->playing)
    {
        atomic_store(&queue->smooth, level);
        memset(block, 0, AUDIO_BLOCK * sizeof(*block));
        return result;
    }

    player->average += level - (player->average >> 4);
    unsigned smooth = player->average >> 4;
    atomic_store(&queue->smooth, smooth);
    uint32_t step = player_step(player, smooth);
    unsigned tail = atomic_load(&queue->tail);

    if (step == 65536 && player->fraction)
    {
        /* Back at full speed: round to the nearest sample (at most half a
           sample of phase) and copy samples unchanged again. */
        tail += player->fraction >> 15;
        player->fraction = 0;
    }
    if (step == 65536)
    {
        for (unsigned i = 0; i < AUDIO_BLOCK; i++)
            block[i] = sample(queue, tail + i);
        tail += AUDIO_BLOCK;
    }
    else
    {
        /* Read at a 16.16 position; 15 fraction bits keep the product
           within 32 bits. */
        uint32_t position = player->fraction;
        for (unsigned i = 0; i < AUDIO_BLOCK; i++, position += step)
        {
            unsigned index = tail + (position >> 16);
            int32_t a = sample(queue, index);
            int32_t b = sample(queue, index + 1);
            int32_t f = (position & 0xffff) >> 1;
            block[i] = (int16_t)(a + (((b - a) * f) >> 15));
        }
        tail += position >> 16;
        player->fraction = position & 0xffff;
    }
    atomic_store(&queue->tail, tail);
    return result | AUDIO_PLAY_SOUND;
}

void audio_dac_init(struct audio_dac *dac)
{
    dac->unmuted = false;
    dac->muted = true;
    dac->db = 0;
}

void audio_dac_update(struct audio_dac *dac, const struct audio_dac_ops *ops,
        unsigned played, bool off, bool mute, int db)
{
    if ((played & AUDIO_PLAY_FLUSHED) || off || mute)
    {
        if (dac->unmuted)
            dac->muted = false;
        dac->unmuted = false;
    }
    if (off || mute || !(played & AUDIO_PLAY_SOUND))
    {
        if (!dac->unmuted && !dac->muted)
            dac->muted = ops->mute(true);
        return;
    }
    if (!dac->unmuted)
    {
        /* Any attempt may change the codec; a failed one leaves it unknown. */
        dac->db = db;
        dac->muted = false;
        dac->unmuted = ops->volume(db) && ops->mute(false);
    }
    else if (dac->db != db && ops->quick_volume(db))
        dac->db = db;
}

void audio_high_pass_init(struct audio_high_pass *filter, unsigned hz)
{
    double w = 2 * M_PI * hz / AUDIO_RATE, c = cos(w), alpha = sin(w) / sqrt(2), a0 = 1 + alpha;

    /* b2 equals b0. */
    filter->b0 = (int32_t)lround((1 + c) / 2 / a0 * (1 << 28));
    filter->b1 = (int32_t)lround(-(1 + c) / a0 * (1 << 28));
    filter->a1 = (int32_t)lround(-2 * c / a0 * (1 << 28));
    filter->a2 = (int32_t)lround((1 - alpha) / a0 * (1 << 28));
    audio_high_pass_reset(filter);
}

void audio_high_pass_reset(struct audio_high_pass *filter)
{
    filter->x1 = filter->x2 = filter->y1 = filter->y2 = filter->error = 0;
}

void audio_high_pass_block(struct audio_high_pass *filter, int16_t *samples, unsigned n)
{
    int32_t x1 = filter->x1, x2 = filter->x2, y1 = filter->y1, y2 = filter->y2;
    int32_t error = filter->error;

    for (unsigned i = 0; i < n; i++)
    {
        int32_t x = samples[i] * 256;
        int64_t sum = (int64_t)filter->b0 * (x + x2) + (int64_t)filter->b1 * x1
                - (int64_t)filter->a1 * y1 - (int64_t)filter->a2 * y2 + error;
        int32_t y = (int32_t)(sum >> 28);
        error = (int32_t)(sum - (int64_t)y * (1 << 28));
        int32_t out = (y + 128) >> 8;

        samples[i] = (int16_t)(out > 32767 ? 32767 : out < -32768 ? -32768 : out);
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
    }
    filter->x1 = x1;
    filter->x2 = x2;
    filter->y1 = y1;
    filter->y2 = y2;
    filter->error = error;
}

int audio_volume_add(int db, int steps)
{
    int next = db + steps * AUDIO_VOLUME_STEP_DB;

    if (next > 0)
        next = 0;
    if (next < AUDIO_VOLUME_MIN_DB)
        next = AUDIO_VOLUME_MIN_DB;
    return next;
}

bool audio_volume_parse(const char *text, int *db)
{
    char *end;
    long value = strtol(text, &end, 10);

    if (end == text || *end || value < AUDIO_VOLUME_MIN_DB || value > 0)
        return false;
    *db = (int)value / AUDIO_VOLUME_STEP_DB * AUDIO_VOLUME_STEP_DB;
    return true;
}
