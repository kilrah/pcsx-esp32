/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <errno.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_err.h"
#include "miniz.h"

#define STATE_BYTES 0x440000
static uint8_t core[STATE_BYTES];
static unsigned saves, loads, allocations, live, peak, yields, writes;
static unsigned fail_alloc, fail_save, fail_load, fail_rename, rename_calls, fail_write_at;
static bool fail_write, fail_sync, save_past_end, load_past_end, reject_past_end, seek_in_save;
/* While the core restores: a read error, or one changed byte. */
static bool in_restore, fail_restore_read, change_restore_read, change_rereads, reread_first;
static bool change_always, read_on;
static long restore_end;
static void *last_alloc;
static unsigned restarts, restore_opens;
static jmp_buf restarted;

/* Picture work: rows, deflated rows, file */
#define PICTURE_WORK (2 * 57720 + 65536)

/* Memory: a load's 64 KiB buffer and chunk CRCs, a picture's work. */
void *heap_caps_malloc(size_t size, unsigned caps)
{
    assert(caps == 3 && (size == 65536 + STATE_BYTES / 65536 * 4 || size == PICTURE_WORK));
    allocations++;
    if (fail_alloc == allocations)
        return NULL;
    void *p = last_alloc = malloc(size);
    if (p && ++live > peak)
        peak = live;
    return p;
}

void heap_caps_free(void *p)
{
    if (p)
    {
        assert(live);
        live--;
        free(p);
    }
}

void vTaskDelay(unsigned ticks) { assert(ticks == 1); yields++; }
/* The state code yields with pcsx_sleep_us(). */
void pcsx_sleep_us(uint32_t us) { (void)us; yields++; }
void mock_log(const char *format, ...) { (void)format; }

/* The board restarts: the test goes on after the load, which leaves the
   core and its buffer as they are. */
/* The memory card is stored before each restart. */
/* The memory card is stored before each restore; a restart comes only
   after a store for that load. */
static unsigned card_commits, card_failures, card_stores, stores_at_restart;
esp_err_t pcsx_memcard_commit(void)
{
    card_commits++;
    if (card_failures)
    {
        card_failures--;
        return ESP_FAIL;
    }
    card_stores++;
    return ESP_OK;
}
void esp_restart(void)
{
    assert(card_stores > stores_at_restart);
    stores_at_restart = card_stores;
    restarts++;
    longjmp(restarted, 1);
}
/* The caller resets after a partly restored load (pcsx_control_wait()). */
void retro_reset(void) { abort(); }

/* CRC-32 as the ROM's, by table: loads take it twice over 4.25 MiB. */
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *p, uint32_t n)
{
    static uint32_t table[256];

    if (!table[1])
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;
            for (unsigned k = 0; k < 8; k++)
                c = (c >> 1) ^ (0xedb88320u & -(c & 1));
            table[i] = c;
        }
    crc = ~crc;
    while (n--)
        crc = table[(crc ^ *p++) & 0xff] ^ crc >> 8;
    return ~crc;
}

/* Picture tests: file operations of a save are counted while counting is
   set; at op cut_at the save stops there (a power cut), at fail_at (and
   fail_also) that operation fails. Of the writes to a file only the first
   counts: a cut or failure at a later one leaves the same files. */
static bool counting, written;
static unsigned ops, cut_at, fail_at, fail_also;
static jmp_buf cut;
static FILE *writing;

static bool op_fails(void)
{
    if (!counting)
        return false;
    ops++;
    if (ops == cut_at)
        longjmp(cut, 1);
    return ops == fail_at || ops == fail_also;
}

static size_t test_write(const void *p, size_t size, size_t count, FILE *f)
{
    bool first = f == writing && !written;
    if (f == writing)
        written = true;
    if (first && op_fails())
    {
        errno = EIO;
        return 0;
    }
    if (fail_write || ++writes == fail_write_at)
    {
        errno = ENOSPC;
        return 0;
    }
    return fwrite(p, size, count, f);
}

static size_t test_read(void *p, size_t size, size_t count, FILE *f)
{
    if (in_restore && fail_restore_read)
        return 0;
    long at = ftell(f);
    size_t n = fread(p, size, count, f);
    /* Bytes read from the file again while restoring differ, or every read
       does. */
    if (in_restore && n && ((change_rereads && at < restore_end) || change_always))
        ((uint8_t *)p)[0] ^= 1;
    if (in_restore && at + (long)(n * size) > restore_end)
        restore_end = at + (long)(n * size);
    if (in_restore && change_restore_read && n)
    {
        ((uint8_t *)p)[0] ^= 1;
        change_restore_read = false;
    }
    return n;
}

static FILE *test_fopen(const char *path, const char *mode)
{
    restore_opens += in_restore;
    if (mode[0] == 'w' && op_fails())
        return NULL;
    FILE *f = fopen(path, mode);
    if (mode[0] == 'w')
    {
        writing = f;
        written = false;
    }
    return f;
}

static int test_sync(int fd)
{
    return fail_sync || op_fails() ? -1 : fsync(fd);
}

static int test_flush(FILE *f)
{
    return op_fails() ? EOF : fflush(f);
}

static int test_close(FILE *f)
{
    bool failed = op_fails();
    if (f == writing)
        writing = NULL;
    return fclose(f) || failed ? EOF : 0;
}

static int test_remove(const char *path)
{
    return op_fails() ? -1 : remove(path);
}

static int test_rename(const char *a, const char *b)
{
    if (++rename_calls == fail_rename || op_fails())
        return -1;
    /* FAT refuses an existing destination. */
    struct stat st;
    if (stat(b, &st) == 0)
    {
        errno = EEXIST;
        return -1;
    }
    return rename(a, b);
}

static int test_mkdir(const char *path, mode_t mode)
{
    /* FAT rejects mkdir on the mounted root with EINVAL. */
    if (path[0] == '/' && !strchr(path + 1, '/'))
    {
        errno = EINVAL;
        return -1;
    }
    return mkdir(path, mode);
}

#define fwrite test_write
#define fread test_read
#define fopen test_fopen
#define fsync test_sync
#define rename test_rename
#define mkdir test_mkdir
#define fflush test_flush
#define fclose test_close
#define remove test_remove
#include "pcsx_state.c"
#undef fwrite
#undef fread
#undef fopen
#undef fsync
#undef rename
#undef mkdir
#undef fflush
#undef fclose
#undef remove

/* The board's slot files and pictures (p4_board.c) */
#include "pcsx_control.h"
#define TAG "test"
#define PATH_BYTES 512
static char game_cue[PATH_BYTES] = "/sdcard/roms/MR/MR.cue";
/* The board's /sdcard is under the test directory. */
static char board_root[512];

static const char *board_file(const char *path, char *mapped, size_t size)
{
    snprintf(mapped, size, "%s%s", board_root, path);
    return mapped;
}

static FILE *board_fopen(const char *path, const char *mode)
{
    char mapped[1100];
    return fopen(board_file(path, mapped, sizeof(mapped)), mode);
}

static int board_stat(const char *path, struct stat *info)
{
    char mapped[1100];
    return stat(board_file(path, mapped, sizeof(mapped)), info);
}

#define fopen board_fopen
#define stat(path, info) board_stat(path, info)
#include "board_path.h"
#undef fopen
#undef stat

/* The board's deflater: raw deflate when smaller, as p4_deflate() */
static bool no_deflate;
size_t pcsx_board_deflate(const uint8_t *data, size_t size, uint8_t *out)
{
    size_t n = no_deflate ? 0 : tdefl_compress_mem_to_mem(out, size, data, size,
            TDEFL_GREEDY_PARSING_FLAG | 6);
    return n < size ? n : 0;
}

/* The core's buffer functions and its state size (frontend/libretro.c) */
typedef uint32_t u32;
#define LogErr(...) abort()
#include "core_save.inc"

/* The core's state code: writes and reads through SaveFuncs in steps that
   end on, start on and cross 64 KiB, and leaves the rest to the close. */
static const uint32_t steps[] = {32, 4, 1, 36864, 0x200000, 0x80000, 0x10000, 7, 65529,
                                 65536, 65535, 2, 0x100000, 196613};
#define STEPS (sizeof(steps) / sizeof(steps[0]))
static size_t used;

bool retro_serialize(void *data, size_t size)
{
    assert(size == sizeof(core));
    saves++;
    if (fail_save == saves)
        return false;
    void *f = SaveFuncs.open(data, "wb");
    const uint8_t *p = core;
    for (unsigned i = 0; i < STEPS; i++)
    {
        int n = SaveFuncs.write(f, p, steps[i]);
        assert(n == (int)steps[i] || (n == -1 && fail_write_at));
        p += steps[i];
    }
    if (save_past_end)
        assert(SaveFuncs.write(f, core, size) == -1);
    if (seek_in_save)
        assert(SaveFuncs.seek(f, 0, SEEK_CUR) == -1);
    SaveFuncs.close(f);
    return true;
}

/* A rejected state leaves the guest state unchanged: the core rejects only
   before it restores. */
bool retro_unserialize(const void *data, size_t size)
{
    uint8_t probe[8];

    assert(size == sizeof(core));
    void *f = SaveFuncs.open(data, "rb");
    if (reject_past_end)
    {
        assert(SaveFuncs.seek(f, size, SEEK_SET) == (long)size);
        SaveFuncs.read(f, probe, 1);
        read_on = true;
    }
    if (fail_load == ++loads || reject_past_end)
    {
        SaveFuncs.close(f);
        return false;
    }
    in_restore = true;
    restore_end = 0;
    /* A read that cannot be checked does not come back. */
    if (fail_restore_read || change_always)
    {
        SaveFuncs.read(f, core, 8);
        read_on = true;
    }
    long pos = 0;
    for (unsigned i = 0; i < STEPS; i++)
    {
        /* A read ahead and a seek back, a skip and a seek to the place */
        assert(SaveFuncs.read(f, probe, sizeof(probe)) == sizeof(probe));
        assert(SaveFuncs.seek(f, -(long)sizeof(probe), SEEK_CUR) == pos);
        assert(SaveFuncs.seek(f, steps[i], SEEK_CUR) == pos + (long)steps[i]);
        assert(SaveFuncs.seek(f, pos, SEEK_SET) == pos);
        assert(SaveFuncs.read(f, core + pos, steps[i]) == (int)steps[i]);
        pos += steps[i];
    }
    uint8_t *rest = malloc(size - used);
    assert(rest && SaveFuncs.read(f, rest, size - used) == (int)(size - used));
    for (size_t i = 0; i < size - used; i++)
        assert(!rest[i]);
    free(rest);
    if (load_past_end)
    {
        SaveFuncs.read(f, probe, 1);
        read_on = true;
    }
    /* Back to the first chunk: read and checked again */
    if (reread_first)
    {
        assert(SaveFuncs.seek(f, 0, SEEK_SET) == 0 && SaveFuncs.read(f, probe, 8) == 8);
        assert(!memcmp(probe, core, 8));
    }
    SaveFuncs.close(f);
    in_restore = false;
    return true;
}

static struct PcsxSaveFuncs core_funcs;

/* Saves and loads give back the core's SaveFuncs and all memory. */
static esp_err_t save(unsigned slot)
{
    unsigned before = allocations, yielded = yields;
    esp_err_t result = pcsx_state_save(slot, NULL);
    assert(!memcmp(&SaveFuncs, &core_funcs, sizeof(SaveFuncs)) && !live && allocations == before);
    /* Other tasks run once per 64 KiB written. */
    assert(result != ESP_OK || yields - yielded >= STATE_BYTES / 65536);
    return result;
}

static esp_err_t load(unsigned slot)
{
    esp_err_t result = pcsx_state_load(slot);
    assert(!memcmp(&SaveFuncs, &core_funcs, sizeof(SaveFuncs)) && !live && !in_restore);
    return result;
}

static uint8_t pattern(size_t i, uint8_t seed)
{
    return (uint8_t)((i * 0x9e3779b1u) >> 24) ^ seed;
}

static void fill(uint8_t seed)
{
    for (size_t i = 0; i < sizeof(core); i++)
        core[i] = pattern(i, seed);
}

/* A load takes one buffer, restores the state part of the guest state and
   does not serialize the running state. */
static void load_fill(unsigned slot, uint8_t seed)
{
    unsigned before = allocations, saved = saves;

    memset(core, 0xab, sizeof(core));
    peak = 0;
    assert(load(slot) == ESP_OK);
    for (size_t i = 0; i < sizeof(core); i++)
        assert(core[i] == (i < used ? pattern(i, seed) : 0xab));
    assert(peak == 1 && allocations == before + 1 && saves == saved);
}

/* What the core's buffer functions make of the state, as a slot file:
   header, game path, state. */
static size_t slot_bytes(uint8_t *out, uint8_t seed)
{
    static uint8_t flat[STATE_BYTES];
    size_t name_size = strlen(game_path);

    fill(seed);
    memset(flat, 0xee, sizeof(flat));
    assert(retro_serialize(flat, sizeof(flat)));
    memset(out, 0, HEADER_BYTES);
    memcpy(out, magic, sizeof(magic));
    put32(out + 8, 1);
    put32(out + 12, sizeof(flat));
    put32(out + 16, name_size);
    put32(out + 20, esp_rom_crc32_le(0, flat, sizeof(flat)));
    memcpy(out + HEADER_BYTES, game_path, name_size);
    memcpy(out + HEADER_BYTES + name_size, flat, sizeof(flat));
    return HEADER_BYTES + name_size + sizeof(flat);
}

static bool file_is(const char *path, const uint8_t *data, size_t size)
{
    static uint8_t buf[HEADER_BYTES + 512 + STATE_BYTES + 1];
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(buf, 1, sizeof(buf), f) : 0;

    if (f)
        fclose(f);
    return n == size && !memcmp(buf, data, size);
}

/* Back from the restart stand-in: the load's buffer, the core's SaveFuncs. */
static void after_restart(void)
{
    free(last_alloc);
    live--;
    in_restore = false;
    SaveFuncs = core_funcs;
}

/* The load does not come back to its caller (nor to the core's code after
   the read), and the next boot learns why, once. */
static void expect_restart(const char *reason)
{
    unsigned before = restarts;

    read_on = false;
    if (!setjmp(restarted))
    {
        pcsx_state_load(0);
        assert(!"the load came back");
    }
    assert(restarts == before + 1 && !read_on);
    after_restart();
    const char *why = pcsx_state_restarted();
    assert(why && !strcmp(why, reason) && !pcsx_state_restarted());
}

/* Pictures: what a load and the menu read after any cut or failure of a
   save of state B (picture B) over state A (picture A) */
static uint8_t rgb_a[PCSX_PNG_RGB_BYTES], rgb_b[PCSX_PNG_RGB_BYTES], work[300000];
static char st[PCSX_STATE_PATH_BYTES + 16], st_bak[sizeof(st) + 4], st_tmp[sizeof(st) + 4];
static char png[sizeof(st) + 4], png_bak[sizeof(st) + 8], png_tmp[sizeof(st) + 8];
static uint32_t crc_a, crc_b;

static esp_err_t save_picture_of(unsigned slot, const uint8_t *rgb)
{
    esp_err_t result = pcsx_state_save(slot, rgb);
    assert(!memcmp(&SaveFuncs, &core_funcs, sizeof(SaveFuncs)) && !live);
    return result;
}

static void picture_fill(uint8_t *rgb, unsigned seed)
{
    for (size_t i = 0; i < PCSX_PNG_RGB_BYTES; i++)
        rgb[i] = (uint8_t)(i / 480 * seed + i % 7);
}

static uint32_t header_crc(const char *path)
{
    uint8_t header[HEADER_BYTES];
    FILE *f = fopen(path, "rb");
    assert(f && fread(header, 1, sizeof(header), f) == sizeof(header));
    fclose(f);
    return get32(header + 20);
}

static void clean(void)
{
    const char *files[] = {st, st_bak, st_tmp, png, png_bak, png_tmp};
    for (unsigned i = 0; i < sizeof(files) / sizeof(*files); i++)
        remove(files[i]);
}

/* State A with picture A, as a complete save leaves it */
static void start_a(void)
{
    clean();
    fill(0x21);
    assert(save_picture_of(0, rgb_a) == ESP_OK);
    assert(exists(st) && exists(png) && !exists(st_bak) && !exists(png_bak));
}

/* The state a load reads is A or B and loads; a picture shown is that
   state's. Returns 'A' or 'B', lower case without a picture. */
static char outcome(void)
{
    struct stat info;
    char path[sizeof(st) + 16];

    char mapped[1100];
    assert(state_file(0, path, sizeof(path), &info));
    uint32_t crc = header_crc(board_file(path, mapped, sizeof(mapped)));
    assert(crc == crc_a || crc == crc_b);
    bool b = crc == crc_b;
    load_fill(0, b ? 0x43 : 0x21);
    const uint8_t *rows = p4_state_picture(0, work);
    if (rows)
        for (int y = 0; y < PCSX_PNG_HEIGHT; y++)
            assert(!memcmp(rows + y * PCSX_PNG_ROW_BYTES + 1,
                    (b ? rgb_b : rgb_a) + y * PCSX_PNG_WIDTH * 3, PCSX_PNG_WIDTH * 3));
    return (b ? 'B' : 'A') + (rows ? 0 : 'a' - 'A');
}

/* Back from a cut: the core's SaveFuncs, the file and memory of the save */
static void after_cut(void)
{
    SaveFuncs = core_funcs;
    if (writing)
        fclose(writing);
    writing = NULL;
    if (live)
    {
        free(last_alloc);
        live--;
    }
}

static bool file_bytes(const char *path, uint8_t *out, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    *size = fread(out, 1, PCSX_PNG_FILE_MAX + 1, f);
    fclose(f);
    return true;
}

static void pictures(const char *dir)
{
    static uint8_t old_png[PCSX_PNG_FILE_MAX + 1], now_png[PCSX_PNG_FILE_MAX + 1];
    struct stat info;
    unsigned seen[256] = {0};

    snprintf(board_root, sizeof(board_root), "%s/board", dir);
    snprintf(st, sizeof(st), "%s/sdcard/states/ps1/MR/MR.state", board_root);
    snprintf(st_bak, sizeof(st_bak), "%s.bak", st);
    snprintf(st_tmp, sizeof(st_tmp), "%s.tmp", st);
    snprintf(png, sizeof(png), "%s.png", st);
    snprintf(png_bak, sizeof(png_bak), "%s.bak", png);
    snprintf(png_tmp, sizeof(png_tmp), "%s.tmp", png);
    assert(pcsx_state_init("/sdcard/roms/MR/MR.cue", st) == ESP_OK);
    picture_fill(rgb_a, 3);
    picture_fill(rgb_b, 5);
    fill(0x43);
    assert(save_picture_of(0, rgb_b) == ESP_OK);
    crc_b = header_crc(st);
    start_a();
    crc_a = header_crc(st);
    assert(crc_a != crc_b && outcome() == 'A');
    assert(p4_state_picture_bytes() <= sizeof(work));

    /* A cut at every file operation of the save */
    bool done = false;
    for (unsigned k = 1; !done; k++)
    {
        start_a();
        fill(0x43);
        counting = true;
        ops = 0;
        cut_at = k;
        if (!setjmp(cut))
        {
            assert(pcsx_state_save(0, rgb_b) == ESP_OK);
            done = true;
        }
        else
            after_cut();
        counting = false;
        cut_at = 0;
        seen[(unsigned char)outcome()]++;
        /* The next save is complete whatever the cut left. */
        fill(0x21);
        assert(save_picture_of(0, rgb_a) == ESP_OK && outcome() == 'A');
        assert(!exists(st_tmp) && !exists(png_tmp) && !exists(st_bak) && !exists(png_bak));
    }
    /* State temp written or old state in its backup: A with its picture;
       new state in place: B, no picture until the new one is in place;
       then B with its picture (the cut at the last removal, and none) */
    printf("picture cuts: %u A, %u B without picture, %u B, %u A without picture\n", seen['A'],
            seen['b'], seen['B'], seen['a']);
    assert(seen['A'] && seen['b'] && seen['B'] == 2 && !seen['a']);

    /* Each operation failing, once and with the next one (a failed
       rollback): a failed save leaves A and its picture file as they were;
       a saved state shows its own picture or none. */
    for (int twice = 0; twice < 2; twice++)
        for (unsigned k = 1;; k++)
        {
            size_t old_size, now_size;
            start_a();
            assert(file_bytes(png, old_png, &old_size));
            fill(0x43);
            counting = true;
            ops = 0;
            fail_at = k;
            fail_also = twice ? k + 1 : 0;
            esp_err_t result = pcsx_state_save(0, rgb_b);
            assert(!memcmp(&SaveFuncs, &core_funcs, sizeof(SaveFuncs)) && !live);
            counting = false;
            unsigned total = ops;
            fail_at = fail_also = 0;
            char seen_now = outcome();
            if (result != ESP_OK)
            {
                assert(seen_now == 'A');
                assert(file_bytes(png, now_png, &now_size) && now_size == old_size
                        && !memcmp(old_png, now_png, old_size));
            }
            else
                assert(seen_now == 'B' || seen_now == 'b');
            /* Files a failed removal left do not stay after the next save. */
            fill(0x21);
            assert(save_picture_of(0, rgb_a) == ESP_OK && outcome() == 'A');
            assert(!exists(st_tmp) && !exists(png_tmp) && !exists(st_bak) && !exists(png_bak));
            if (k > total)
                break;
        }

    /* Stored rows when the deflater gives nothing */
    start_a();
    no_deflate = true;
    fill(0x43);
    assert(save_picture_of(0, rgb_b) == ESP_OK && outcome() == 'B');
    no_deflate = false;
    assert(stat(png, &info) == 0 && info.st_size > 57720 && info.st_size <= PCSX_PNG_FILE_MAX);
    /* No memory for the picture: the state is saved, the old picture goes. */
    start_a();
    fail_alloc = allocations + 1;
    fill(0x43);
    assert(save_picture_of(0, rgb_b) == ESP_OK && outcome() == 'b' && !exists(png));
    fail_alloc = 0;
    /* A save without a picture removes the old one. */
    start_a();
    fill(0x43);
    assert(save_picture_of(0, NULL) == ESP_OK && outcome() == 'b' && !exists(png));
    /* A picture of another state is not shown. */
    start_a();
    size_t size;
    assert(file_bytes(png, old_png, &size));
    fill(0x43);
    assert(save_picture_of(0, NULL) == ESP_OK);
    FILE *f = fopen(png, "wb");
    assert(f && fwrite(old_png, 1, size, f) == size && fclose(f) == 0);
    assert(outcome() == 'b');
    /* Backups only: the state and its picture are read from them. */
    start_a();
    assert(rename(st, st_bak) == 0 && rename(png, png_bak) == 0);
    assert(outcome() == 'A' && p4_state_size(0) > 0);
    /* A malformed primary is read, not its backup: no load, no picture. */
    for (int length = 10; length <= 30; length += 20)
    {
        start_a();
        assert(rename(st, st_bak) == 0);
        f = fopen(st, "wb");
        assert(f && fwrite(old_png, 1, length, f) == (size_t)length && fclose(f) == 0);
        assert(load(0) == ESP_ERR_INVALID_RESPONSE && !p4_state_picture(0, work));
    }
    /* A picture that does not decode is not shown. */
    start_a();
    f = fopen(png, "r+b");
    assert(f && fseek(f, 60, SEEK_SET) == 0 && fputc(0, f) != EOF && fclose(f) == 0);
    assert(outcome() == 'a');

    /* The auto slot: <slot 0 file>.auto and its picture */
    clean();
    char auto_path[sizeof(st) + 8], auto_png[sizeof(st) + 12];
    snprintf(auto_path, sizeof(auto_path), "%s.auto", st);
    snprintf(auto_png, sizeof(auto_png), "%s.png", auto_path);
    assert(p4_state_size(PCSX_STATE_AUTO_SLOT) < 0 && load(PCSX_STATE_AUTO_SLOT) == ESP_ERR_NOT_FOUND);
    fill(0x43);
    assert(save_picture_of(PCSX_STATE_AUTO_SLOT, rgb_b) == ESP_OK);
    assert(exists(auto_path) && exists(auto_png) && !exists(st) && !exists(png));
    assert(p4_state_size(PCSX_STATE_AUTO_SLOT) > 0 && p4_state_size(0) < 0);
    const uint8_t *rows = p4_state_picture(PCSX_STATE_AUTO_SLOT, work);
    assert(rows && !memcmp(rows + 1, rgb_b, PCSX_PNG_WIDTH * 3) && !p4_state_picture(0, work));
    load_fill(PCSX_STATE_AUTO_SLOT, 0x43);
    remove(auto_path);
    remove(auto_png);
    puts("state pictures OK");
}

int main(int argc, char **argv)
{
    static uint8_t expected[HEADER_BYTES + 512 + STATE_BYTES];
    assert(argc == 2);
    char path[PCSX_STATE_PATH_BYTES], bak[PCSX_STATE_PATH_BYTES + 4], slot7[sizeof(path) + 1];
    assert(pcsx_board_state_path("/sdcard/roms/MR/MR.cue", path, sizeof(path)) == ESP_OK);
    assert(!strcmp(path, "/sdcard/states/ps1/MR/MR.state"));
    assert(pcsx_board_state_path("/sdcard/roms/GT2.CUE", path, sizeof(path)) == ESP_OK);
    assert(!strcmp(path, "/sdcard/states/ps1/GT2.state"));
    assert(pcsx_board_state_path("/sdcard/roms/../bad.cue", path, sizeof(path)) != ESP_OK);
    assert(pcsx_board_state_path("/sdcard/roms/x//bad.cue", path, sizeof(path)) != ESP_OK);
    assert(pcsx_board_state_path("/sdcard/roms/bad.bin", path, sizeof(path)) != ESP_OK);
    assert(pcsx_board_state_path("/host/game.cue", path, sizeof(path)) != ESP_OK);
    assert(pcsx_board_state_path("/sdcard/roms/a.cue", path, 5) != ESP_OK);
    assert(pcsx_board_card_path("/sdcard/roms/MR/MR.cue", path, sizeof(path)) == ESP_OK);
    assert(!strcmp(path, "/sdcard/saves/ps1/MR/MR.mcd"));
    assert(pcsx_board_card_path("/sdcard/roms/x//bad.cue", path, sizeof(path)) != ESP_OK);
    assert(pcsx_board_card_path("/sdcard/roms/a.cue", path, 18) != ESP_OK);

    core_funcs = SaveFuncs;
    assert(!pcsx_state_restarted());
    for (unsigned i = 0; i < STEPS; i++)
        used += steps[i];
    assert(used < sizeof(core) - 8);

    snprintf(path, sizeof(path), "%s/states/MR/MR.state", argv[1]);
    snprintf(bak, sizeof(bak), "%s.bak", path);
    snprintf(slot7, sizeof(slot7), "%s7", path);
    assert(save(0) == ESP_ERR_NOT_SUPPORTED);
    assert(pcsx_state_init("/sdcard/roms/MR/MR.cue", path) == ESP_OK);
    assert(save(11) == ESP_ERR_INVALID_ARG);
    assert(load(0) == ESP_ERR_NOT_FOUND);
    fill(0x12);
    assert(save(0) == ESP_OK);
    load_fill(0, 0x12);
    fill(0x34);
    assert(save(9) == ESP_OK);
    load_fill(9, 0x34);
    load_fill(0, 0x12);

    /* The file is as from one buffer of the whole size, and such a file
       loads and saves again byte for byte. */
    size_t size = slot_bytes(expected, 0x5c);
    assert(save(7) == ESP_OK && file_is(slot7, expected, size));
    size = slot_bytes(expected, 0x6d);
    FILE *f = fopen(slot7, "wb");
    assert(f && fwrite(expected, 1, size, f) == size && fclose(f) == 0);
    load_fill(7, 0x6d);
    assert(save(7) == ESP_OK && file_is(slot7, expected, size));

    /* I/O failures keep the old slot and leave no temporary file. */
    char temp[sizeof(path) + 4];
    snprintf(temp, sizeof(temp), "%s.tmp", path);
    fill(0x56);
    fail_write = true;
    assert(save(0) != ESP_OK && !exists(temp));
    fail_write = false;
    load_fill(0, 0x12);
    /* A write that fails in the middle of the state, and in the zeros */
    for (unsigned at = 5; at <= 60; at += 55)
    {
        fill(0x57);
        fail_write_at = writes + at;
        assert(save(0) == ESP_FAIL && !exists(temp));
        fail_write_at = 0;
        load_fill(0, 0x12);
    }
    /* A seek while saving */
    seek_in_save = true;
    assert(save(0) == ESP_FAIL && !exists(temp));
    seek_in_save = false;
    load_fill(0, 0x12);
    fail_sync = true;
    assert(save(0) != ESP_OK);
    fail_sync = false;
    load_fill(0, 0x12);
    for (unsigned step = 1; step <= 2; step++)
    {
        fail_rename = rename_calls + step;
        assert(save(0) != ESP_OK);
        fail_rename = 0;
        load_fill(0, 0x12);
    }
    assert(rename(path, bak) == 0);
    load_fill(0, 0x12);
    fill(0x78);
    assert(save(0) == ESP_OK && !exists(bak));
    load_fill(0, 0x78);

    unsigned before = loads;
    assert(pcsx_state_init("/sdcard/roms/other.cue", path) == ESP_OK);
    assert(load(0) == ESP_ERR_INVALID_RESPONSE && loads == before);
    assert(pcsx_state_init("/sdcard/roms/MR/MR.cue", path) == ESP_OK);
    f = fopen(path, "r+b");
    assert(f && fseek(f, -1, SEEK_END) == 0);
    fputc(0xff, f);
    assert(fclose(f) == 0);
    assert(load(0) == ESP_ERR_INVALID_RESPONSE && loads == before);
    assert(save(0) == ESP_OK);
    f = fopen(path, "ab");
    assert(f);
    fputc(0, f);
    fclose(f);
    assert(load(0) == ESP_ERR_INVALID_RESPONSE && loads == before);
    assert(save(0) == ESP_OK);
    assert(truncate(path, 30) == 0);
    assert(load(0) == ESP_ERR_INVALID_RESPONSE && loads == before);
    assert(save(0) == ESP_OK);

    /* No buffer for a load: nothing read, nothing restored. */
    fail_alloc = allocations + 1;
    assert(load(0) == ESP_ERR_NO_MEM && loads == before);
    fail_alloc = 0;
    load_fill(0, 0x78);
    fail_save = saves + 1;
    assert(save(0) == ESP_FAIL);
    fail_save = 0;
    /* A state past the size: the save fails and the old slot stays. */
    fill(0x89);
    save_past_end = true;
    assert(save(0) == ESP_FAIL);
    save_past_end = false;
    load_fill(0, 0x78);
    /* The core rejects the state: the running game stays as it was. */
    memset(core, 0x9a, sizeof(core));
    before = loads;
    fail_load = loads + 1;
    assert(load(0) == ESP_FAIL && loads == before + 1);
    for (unsigned i = 0; i < sizeof(core); i++)
        assert(core[i] == 0x9a);
    /* A read past the size, also before a rejection: the board restarts. */
    reject_past_end = true;
    expect_restart("a read past the state size");
    reject_past_end = false;
    load_past_end = true;
    expect_restart("a read past the state size");
    load_past_end = false;
    /* A byte that differs from the first pass once: read again, loads. */
    change_restore_read = true;
    load_fill(0, 0x78);
    assert(!change_restore_read);
    /* A read error, or a chunk that keeps differing, while the core
       restores: three tries, the last two with the file opened again, then
       the board restarts and the core gets nothing more. */
    for (int k = 0; k < 2; k++)
    {
        restore_opens = 0;
        fail_restore_read = !k;
        change_always = k;
        expect_restart("a chunk was unreadable");
        assert(restore_opens == 2);
        fail_restore_read = change_always = false;
    }
    /* Bytes read again: from the checked chunk, or after a check again. A
       file that changes at those reads restarts or loads as saved. */
    reread_first = true;
    load_fill(0, 0x78);
    reread_first = false;
    unsigned before_restarts = restarts;
    change_rereads = true;
    if (!setjmp(restarted))
        load_fill(0, 0x78);
    else
    {
        assert(restarts == before_restarts + 1);
        after_restart();
        assert(!strcmp(pcsx_state_restarted(), "a chunk was unreadable"));
    }
    change_rereads = false;
    /* A card that cannot be stored: no restore and no restart; the game
       goes on as it was. */
    unsigned restores = loads, commits = card_commits, stopped = restarts;
    memset(core, 0xcd, sizeof(core));
    card_failures = 1;
    assert(load(0) == PCSX_MEMCARD_NOT_SAVED);
    assert(loads == restores && restarts == stopped && card_commits == commits + 1);
    for (size_t i = 0; i < sizeof(core); i++)
        assert(core[i] == 0xcd);
    /* Each load that restores stored the card first. */
    commits = card_commits;
    load_fill(0, 0x78);
    assert(card_commits == commits + 1);
    assert(!pcsx_state_restarted());
    load_fill(0, 0x78);
    assert(yields > 100);
    pictures(argv[1]);
    puts("state files OK");
    return 0;
}
