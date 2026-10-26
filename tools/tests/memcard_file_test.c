/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/pcsx_platform/pcsx_memcard_file.c on the host file system in
   argv[1]. A cut stops every file change after a number of them, then a
   load runs as at the next boot. rename() fails when the target exists, as
   on FAT. */

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_err.h"

/* File changes allowed before the cut; -1: no cut. */
static int changes_left = -1;
/* The change with this number fails alone; 0: none. */
static unsigned fail_once;
static bool listing_fails, tmp_renames_fail, header_read_fails, header_close_fails;
static bool closedir_fails;
static const char *stat_fails;
static const char *read_fails;
/* Or this file only; reads of it that still work first */
static const char *read_fails_name;
static unsigned read_fail_skip;
static unsigned changes;

static bool change(void)
{
    changes++;
    if (fail_once && changes == fail_once)
        return false;
    if (changes_left == 0)
        return false;
    if (changes_left > 0)
        changes_left--;
    return true;
}

static int t_rename(const char *from, const char *to)
{
    struct stat info;

    if (!change() || (tmp_renames_fail && strstr(from, ".tmp")))
        return errno = EIO, -1;
    if (stat(to, &info) == 0)
        return errno = EEXIST, -1;
    return rename(from, to);
}

static int t_remove(const char *name)
{
    return change() ? remove(name) : (errno = EIO, -1);
}

static int t_mkdir(const char *name, mode_t mode)
{
    return change() ? mkdir(name, mode) : (errno = EIO, -1);
}

static int t_open(const char *name, int flags, int mode)
{
    return change() ? open(name, flags, mode) : (errno = EIO, -1);
}

static struct
{
    FILE *file;
    char name[600];
    bool write, header;
} files_open[8];

static FILE *t_fopen(const char *name, const char *mode)
{
    bool write = mode[0] == 'w';

    if (write && !change())
        return errno = EIO, NULL;
    FILE *file = fopen(name, mode);
    for (int i = 0; file && i < 8; i++)
        if (!files_open[i].file)
        {
            files_open[i].file = file;
            snprintf(files_open[i].name, sizeof(files_open[i].name), "%s", name);
            files_open[i].write = write;
            files_open[i].header = false;
            break;
        }
    return file;
}

static int slot_of(FILE *file)
{
    for (int i = 0; i < 8; i++)
        if (files_open[i].file == file)
            return i;
    assert(0);
    return -1;
}

static int t_fclose(FILE *file)
{
    int i = slot_of(file);
    bool ok = (!files_open[i].write || change())
            && !(header_close_fails && files_open[i].header);

    files_open[i].file = NULL;
    return fclose(file) == 0 && ok ? 0 : EOF;
}

static size_t t_fwrite(const void *data, size_t size, size_t count, FILE *file)
{
    return change() ? fwrite(data, size, count, file) : 0;
}

static int t_stat(const char *name, struct stat *info)
{
    if (stat_fails && strstr(name, stat_fails))
        return errno = EIO, -1;
    return stat(name, info);
}

static size_t t_fread(void *data, size_t size, size_t count, FILE *file)
{
    /* Header reads are short; card reads are whole. */
    if (size * count < 64)
        files_open[slot_of(file)].header = true;
    if (header_read_fails && size * count < 64)
        return 0;
    const char *name = files_open[slot_of(file)].name;
    if ((read_fails && strstr(name, read_fails)) || (read_fails_name && !strcmp(name,
            read_fails_name)))
    {
        if (!read_fail_skip)
            return 0;
        read_fail_skip--;
    }
    return fread(data, size, count, file);
}

static unsigned syncs;
static int t_fsync(int fd)
{
    syncs++;
    return change() ? fsync(fd) : -1;
}

static int t_closedir(DIR *dir)
{
    int result = closedir(dir);
    return closedir_fails ? (errno = EIO, -1) : result;
}

static DIR *t_opendir(const char *name)
{
    if (listing_fails)
        return errno = EIO, NULL;
    return opendir(name);
}

uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *data, uint32_t length)
{
    crc = ~crc;
    while (length--)
    {
        crc ^= *data++;
        for (int k = 0; k < 8; k++)
            crc = crc >> 1 ^ (0xedb88320u & -(crc & 1));
    }
    return ~crc;
}

#define rename t_rename
#define remove t_remove
#define mkdir t_mkdir
#define open t_open
#define fopen t_fopen
#define fclose t_fclose
#define fwrite t_fwrite
#define fread t_fread
#define fsync t_fsync
#define opendir t_opendir
#define closedir t_closedir
#define stat(name, info) t_stat(name, info)
#include "../../components/pcsx_platform/pcsx_memcard_file.c"
#undef rename
#undef remove
#undef mkdir
#undef open
#undef fopen
#undef fclose
#undef fwrite
#undef fread
#undef fsync
#undef opendir
#undef closedir
#undef stat

static char root[400], path[500];
static uint8_t card[PCSX_MCD_BYTES], work[PCSX_MCD_BYTES], data[4][PCSX_MCD_BYTES];

static void make_card(uint8_t *c, unsigned seed)
{
    for (size_t i = 0; i < PCSX_MCD_BYTES; i++)
        c[i] = (uint8_t)(i * 7 + seed * 31 + (i >> 9));
    c[0] = 'M';
    c[1] = 'C';
}

static bool exists(const char *suffix)
{
    char name[600];
    struct stat info;

    snprintf(name, sizeof(name), "%s%s", path, suffix);
    return stat(name, &info) == 0;
}

static bool same_file(const char *suffix, const uint8_t *expected)
{
    char name[600];
    FILE *file;

    snprintf(name, sizeof(name), "%s%s", path, suffix);
    file = fopen(name, "rb");
    if (!file)
        return false;
    bool same = fread(work, 1, PCSX_MCD_BYTES, file) == PCSX_MCD_BYTES && fgetc(file) == EOF
            && memcmp(work, expected, PCSX_MCD_BYTES) == 0;
    fclose(file);
    return same;
}

static void write_file(const char *suffix, const void *header, size_t header_size,
        const uint8_t *c)
{
    char name[600];
    FILE *file;

    snprintf(name, sizeof(name), "%s%s", path, suffix);
    file = fopen(name, "wb");
    assert(file);
    assert(fwrite(header, 1, header_size, file) == header_size);
    assert(!c || fwrite(c, 1, PCSX_MCD_BYTES, file) == PCSX_MCD_BYTES);
    fclose(file);
}

static unsigned markers(void)
{
    struct scan scan;

    assert(scan_markers(path, &scan));
    unsigned count = scan.count;
    free_scan(&scan);
    return count;
}

static void clear(void)
{
    char command[600];

    snprintf(command, sizeof(command), "rm -rf '%s'/saves && mkdir -p '%s'/saves/ps1/Game",
            root, root);
    assert(system(command) == 0);
    changes_left = -1;
    read_fails = NULL;
    stat_fails = NULL;
    listing_fails = header_read_fails = header_close_fails = closedir_fails = false;
}

/* A load as at boot into a card the core formatted (all 0xee here). */
static esp_err_t boot(struct pcsx_mcd_files *f, enum pcsx_mcd_loaded *loaded)
{
    memset(f, 0, sizeof(*f));
    memset(card, 0xee, sizeof(card));
    changes_left = -1;
    read_fails = NULL;
    return pcsx_mcd_file_load(f, path, card, work, loaded);
}

static void assert_card(const uint8_t *expected)
{
    assert(memcmp(card, expected, PCSX_MCD_BYTES) == 0);
}

static void assert_formatted(void)
{
    for (size_t i = 0; i < PCSX_MCD_BYTES; i++)
        assert(card[i] == 0xee);
}

static void first_use_and_rotation(void)
{
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;

    clear();
    assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_FORMATTED && f.next == 1);
    assert_formatted();
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
    assert(same_file("", data[0]) && !exists(".bak") && !exists(".tmp") && markers() == 1);
    assert(f.primary.gen == 1 && !f.bak.gen && f.next == 2);
    /* The same bytes again: nothing is written. */
    unsigned before = changes;
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK && changes == before);
    /* The new file reaches storage before it is published. */
    unsigned synced = syncs;
    assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK && syncs == synced + 1);
    assert(same_file("", data[1]) && same_file(".bak", data[0]) && markers() == 2);
    assert(pcsx_mcd_file_commit(&f, data[2], work) == ESP_OK);
    assert(same_file("", data[2]) && same_file(".bak", data[1]) && markers() == 2);
    assert(f.primary.gen == 3 && f.bak.gen == 2 && f.next == 4);
    assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_CHECKED && f.primary.gen == 3);
    assert_card(data[2]);
    /* A, B, A: the third generation has the first one's bytes. */
    assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[2], work) == ESP_OK && f.primary.gen == 5);
    assert(boot(&f, &loaded) == ESP_OK && f.primary.gen == 5 && f.bak.gen == 4);
    assert_card(data[2]);
}

/* Every cut of a commit of B over A (bak Z): the next boot loads A or B
   and leaves the files normal with a checked bak or none. */
static void commit_cuts(bool first_use)
{
    for (int cut = 0;; cut++)
    {
        struct pcsx_mcd_files f;
        enum pcsx_mcd_loaded loaded;

        clear();
        assert(boot(&f, &loaded) == ESP_OK);
        if (!first_use)
        {
            assert(pcsx_mcd_file_commit(&f, data[3], work) == ESP_OK);
            assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
        }
        unsigned start = changes;
        changes_left = cut;
        esp_err_t result = pcsx_mcd_file_commit(&f, data[1], work);
        bool complete = changes - start <= (unsigned)cut;
        changes_left = -1;

        result = boot(&f, &loaded);
        assert(result == ESP_OK);
        if (first_use)
        {
            assert(loaded == PCSX_MCD_FORMATTED || loaded == PCSX_MCD_CHECKED);
            if (loaded == PCSX_MCD_FORMATTED)
                assert_formatted();
            else
                assert_card(data[1]);
        }
        else
        {
            assert(loaded == PCSX_MCD_CHECKED);
            assert(memcmp(card, data[0], PCSX_MCD_BYTES) == 0
                    || memcmp(card, data[1], PCSX_MCD_BYTES) == 0);
            /* A checked bak: the older card or none. */
            assert(f.bak.gen ? same_file(".bak", memcmp(card, data[1], PCSX_MCD_BYTES)
                    ? data[3] : data[0]) : !exists(".bak"));
            assert(f.primary.gen && !exists(".tmp"));
        }
        /* Normal again: two more commits work and keep a checked bak. */
        assert(pcsx_mcd_file_commit(&f, data[2], work) == ESP_OK);
        assert(pcsx_mcd_file_commit(&f, data[3], work) == ESP_OK);
        assert(same_file("", data[3]) && same_file(".bak", data[2]));
        assert(boot(&f, &loaded) == ESP_OK && f.primary.gen && f.bak.gen);
        assert_card(data[3]);
        if (complete)
            break;
    }
}

/* A failed step in a running commit: files normal, the next commit works. */
static void commit_failures(void)
{
    for (int fail = 0;; fail++)
    {
        struct pcsx_mcd_files f;
        enum pcsx_mcd_loaded loaded;

        clear();
        assert(boot(&f, &loaded) == ESP_OK);
        assert(pcsx_mcd_file_commit(&f, data[3], work) == ESP_OK);
        assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
        unsigned start = changes;
        fail_once = start + fail + 1;
        esp_err_t result = pcsx_mcd_file_commit(&f, data[1], work);
        bool done = changes - start <= (unsigned)fail;
        fail_once = 0;
        /* Only the one step failed: the files are normal again. */
        assert(result == ESP_OK || result == ESP_FAIL);
        assert(!exists(".tmp") && f.primary.gen);
        /* A failed commit may still be finished by making the files normal. */
        assert(same_file("", data[1]) || (result == ESP_FAIL && same_file("", data[0])));
        assert(pcsx_mcd_file_commit(&f, data[2], work) == ESP_OK);
        assert(same_file("", data[2]) && f.bak.gen);
        if (done)
            break;
    }
}

/* The files cannot be made normal after a failed commit: no more commits
   this boot; the next boot finishes the commit. */
static void unsettled_commit(void)
{
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;

    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
    tmp_renames_fail = true;
    assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_ERR_INVALID_STATE);
    assert(exists(".tmp") && !exists(""));
    tmp_renames_fail = false;
    assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_CHECKED);
    assert_card(data[1]);
    assert(same_file("", data[1]) && same_file(".bak", data[0]));
}

static void bad_primary(void)
{
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;
    char name[600];

    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK);
    /* One changed byte: the checked bak loads; the primary is kept aside. */
    memcpy(card, data[1], PCSX_MCD_BYTES);
    card[5000] ^= 1;
    write_file("", "", 0, card);
    assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_CHECKED);
    assert_card(data[0]);
    assert(!exists("") && same_file(".bak", data[0]) && exists(".bad-1"));
    assert(!f.primary.gen && f.bak.gen == 1);
    /* The next commit keeps the bak; the one after replaces it. */
    assert(pcsx_mcd_file_commit(&f, data[2], work) == ESP_OK);
    assert(same_file("", data[2]) && same_file(".bak", data[0]));
    assert(pcsx_mcd_file_commit(&f, data[3], work) == ESP_OK);
    assert(same_file("", data[3]) && same_file(".bak", data[2]));
    /* A second bad file does not replace the first one kept aside. */
    write_file("", "x", 1, NULL);
    assert(boot(&f, &loaded) == ESP_OK);
    assert_card(data[2]);
    assert(exists(".bad-1") && exists(".bad-2"));
    /* A bad bak with a good primary is kept aside too. */
    assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK);
    snprintf(name, sizeof(name), "%s.bak", path);
    write_file(".bak", "y", 1, NULL);
    assert(boot(&f, &loaded) == ESP_OK);
    assert_card(data[1]);
    assert(!exists(".bak") && exists(".bad-3"));
}

/* Primary unchecked, bak checked C, tmp checked B: B loads, C stays. */
static void recovery_keeps_bak(void)
{
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;

    for (int cut = 0; cut < 6; cut++)
    {
        clear();
        assert(boot(&f, &loaded) == ESP_OK);
        assert(pcsx_mcd_file_commit(&f, data[2], work) == ESP_OK);
        assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
        /* C as bak, B as a checked tmp, a damaged primary. */
        write_file(".tmp", "", 0, data[1]);
        assert(make_marker(path, (struct pcsx_mcd_version){3,
                esp_rom_crc32_le(0, data[1], PCSX_MCD_BYTES)}));
        memcpy(card, data[0], PCSX_MCD_BYTES);
        card[7] ^= 0x40;
        write_file("", "", 0, card);
        /* A cut in the recovery itself: the next boot finishes it. */
        changes_left = cut;
        memset(&f, 0, sizeof(f));
        pcsx_mcd_file_load(&f, path, card, work, &loaded);
        assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_CHECKED);
        assert_card(data[1]);
        assert(same_file("", data[1]) && same_file(".bak", data[2]) && exists(".bad-1"));
        assert(!exists(".bad-2") && !exists(".tmp"));
        assert(f.primary.gen == 3 && f.bak.gen == 1);
        /* Later the new primary goes bad: the kept bak C loads. */
        write_file("", "z", 1, NULL);
        assert(boot(&f, &loaded) == ESP_OK);
        assert_card(data[2]);
    }
}

/* Tmps that cut commits left: one the kept primary or bak already holds is
   removed; any other replaces .cut. Repeated cuts leave one .cut and no
   .old-N. */
static void cut_leftovers(void)
{
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;

    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK);
    for (int i = 0; i < 5; i++)
    {
        /* An unconfirmed tmp (no marker of its own) */
        write_file(".tmp", "", 0, data[2 + i % 2]);
        assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_CHECKED);
        assert_card(data[1]);
        assert(same_file(".cut", data[2 + i % 2]) && !exists(".tmp") && !exists(".old-1"));
    }
    /* A tmp equal to the checked bak or primary goes; .cut stays as it was. */
    for (int i = 0; i < 2; i++)
    {
        write_file(".tmp", "", 0, data[i]);
        assert(boot(&f, &loaded) == ESP_OK);
        assert_card(data[1]);
        assert(!exists(".tmp") && same_file(".cut", data[2]) && !exists(".old-1"));
    }
    assert(same_file("", data[1]) && same_file(".bak", data[0]));
}

static void imports(void)
{
    static const char vgs[64] = "VgsM", gme[3904] = "123-456-STD";
    static const struct
    {
        const char *header;
        size_t size;
    } forms[] = {{"", 0}, {vgs, sizeof(vgs)}, {gme, sizeof(gme)}};
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;

    for (unsigned i = 0; i < 3; i++)
    {
        clear();
        assert(boot(&f, &loaded) == ESP_OK);
        write_file("", forms[i].header, forms[i].size, data[0]);
        write_file(".tmp", "", 0, data[2]);
        assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_IMPORTED);
        assert_card(data[0]);
        assert(same_file("", data[0]) && markers() == 1 && f.primary.gen == 1 && f.next == 2);
        assert(same_file(".cut", data[2]) && !exists(".tmp"));
        /* A header form's original is kept as .old-1. */
        assert(exists(".old-1") == (i != 0) && !exists(".old-2"));
        /* The first changed save keeps the import as a checked bak. */
        assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK);
        assert(same_file(".bak", data[0]));
        write_file("", "bad", 3, NULL);
        assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_CHECKED);
        assert_card(data[0]);
    }

    /* Not a card: kept aside, the core's card stays. */
    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    memcpy(card, data[0], PCSX_MCD_BYTES);
    card[0] = 'X';
    write_file("", "", 0, card);
    assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_FORMATTED);
    assert_formatted();
    assert(exists(".bad-1") && !exists(""));
    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    static const char bad_vgs[64] = "VgsX";
    write_file("", bad_vgs, sizeof(bad_vgs), data[0]);
    assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_FORMATTED && exists(".bad-1"));

    /* Each cut of a header import: the next boot ends imported. */
    for (int cut = 0; cut < 8; cut++)
    {
        clear();
        assert(boot(&f, &loaded) == ESP_OK);
        write_file("", vgs, sizeof(vgs), data[0]);
        changes_left = cut;
        memset(&f, 0, sizeof(f));
        pcsx_mcd_file_load(&f, path, card, work, &loaded);
        assert(boot(&f, &loaded) == ESP_OK);
        assert(loaded == PCSX_MCD_IMPORTED || loaded == PCSX_MCD_CHECKED);
        assert_card(data[0]);
        assert(same_file("", data[0]) && f.primary.gen == 1);
        assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK);
        assert(same_file(".bak", data[0]));
    }
}

/* HLE delete: flag 0x51 -> 0xa1, the frame XOR not updated. */
static void hle_delete(void)
{
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;
    uint8_t *c = data[3];

    make_card(c, 9);
    memset(c + 128, 0, 128);
    c[128] = 0x51;
    for (int i = 0; i < 127; i++)
        c[128 + 127] ^= c[128 + i];
    c[128] = 0xa1;
    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    write_file("", "", 0, c);
    assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_IMPORTED);
    assert_card(c);
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
    write_file("", "", 0, data[1]);
    assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_CHECKED);
    assert_card(c);
    make_card(data[3], 3);
}

static void marker_rules(void)
{
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;
    uint32_t crc0 = esp_rom_crc32_le(0, data[0], PCSX_MCD_BYTES);
    uint32_t crc1 = esp_rom_crc32_le(0, data[1], PCSX_MCD_BYTES);
    char name[600];

    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
    /* Upper case is read; a bad name and a non-empty marker are not. */
    snprintf(name, sizeof(name), ".V00000002-%08X", (unsigned)crc0);
    write_file(name, "", 0, NULL);
    write_file(".v0000000g-00000000", "", 0, NULL);
    snprintf(name, sizeof(name), ".v00000009-%08x", (unsigned)crc1);
    write_file(name, "x", 1, NULL);
    write_file(".v00000000-00000000", "", 0, NULL);
    assert(markers() == 2);
    assert(boot(&f, &loaded) == ESP_OK && f.primary.gen == 2 && f.next == 3 && markers() == 1);
    /* The generation is above every marker, orphans included. */
    snprintf(name, sizeof(name), ".v00000007-%08x", 0x1234u);
    write_file(name, "", 0, NULL);
    assert(boot(&f, &loaded) == ESP_OK && f.next == 8);
    assert(!exists(name));
    /* An empty marker of the same name is reused; a non-empty one fails. */
    snprintf(name, sizeof(name), ".v00000008-%08x", (unsigned)crc1);
    write_file(name, "", 0, NULL);
    assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK && f.primary.gen == 8);
    snprintf(name, sizeof(name), ".v00000009-%08x", (unsigned)
            esp_rom_crc32_le(0, data[2], PCSX_MCD_BYTES));
    write_file(name, "x", 1, NULL);
    assert(pcsx_mcd_file_commit(&f, data[2], work) == ESP_FAIL);
    assert(same_file("", data[1]) && !exists(".tmp"));
    /* No generation left. */
    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
    snprintf(name, sizeof(name), ".vffffffff-%08x", (unsigned)crc0);
    write_file(name, "", 0, NULL);
    assert(boot(&f, &loaded) == ESP_OK && f.primary.gen == UINT32_MAX && f.next == 0);
    assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_ERR_INVALID_STATE);
    assert(same_file("", data[0]));
}

/* More markers than any fixed list: the primary's is still found. */
static void many_markers(void)
{
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;
    char name[600];

    clear();
    for (unsigned i = 0; i < 40; i++)
    {
        snprintf(name, sizeof(name), ".v%08x-%08x", 100 + i, 0x1000 + i);
        write_file(name, "", 0, NULL);
    }
    assert(boot(&f, &loaded) == ESP_OK && f.next == 140);
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK && f.primary.gen == 140);
    for (unsigned i = 0; i < 40; i++)
    {
        snprintf(name, sizeof(name), ".v%08x-%08x", 200 + i, 0x2000 + i);
        write_file(name, "", 0, NULL);
    }
    assert(markers() == 41);
    assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_CHECKED && f.primary.gen == 140);
    assert_card(data[0]);
    assert(same_file("", data[0]) && !exists(".bad-1") && markers() == 1 && f.next == 240);
}

/* After the card file changed on the web: bak kept as .old-N, tmp and
   markers removed; a failed removal is reported. */
/* Card layouts before a web change, and the card a load picks:
   0 normal (primary A g2, bak B g1); 1 a cut commit (no primary, tmp A g3,
   bak B g1); 2 primary C g2 with a newer checked tmp A g3; 3 a checked bak
   A alone; 4 nothing checked (a garbage primary: no card to keep). */
static void forget_layout(int layout, struct pcsx_mcd_files *f)
{
    enum pcsx_mcd_loaded loaded;
    char name[600];

    clear();
    assert(boot(f, &loaded) == ESP_OK);
    if (layout == 4)
    {
        assert(pcsx_mcd_file_commit(f, data[0], work) == ESP_OK);
        write_file("", "junk", 4, NULL);
        return;
    }
    assert(pcsx_mcd_file_commit(f, data[1], work) == ESP_OK);
    assert(pcsx_mcd_file_commit(f, data[layout == 0 ? 0 : 2], work) == ESP_OK);
    if (layout == 0)
        return;
    /* A third generation A in tmp, as a commit cut before its rotation */
    write_file(".tmp", "", 0, data[0]);
    snprintf(name, sizeof(name), ".v00000003-%08x",
            (unsigned)esp_rom_crc32_le(0, data[0], PCSX_MCD_BYTES));
    write_file(name, "", 0, NULL);
    if (layout == 1)
    {
        snprintf(name, sizeof(name), "%s", path);
        assert(remove(name) == 0);
    }
    if (layout == 3)
    {
        snprintf(name, sizeof(name), "%s", path);
        assert(remove(name) == 0);
        snprintf(name, sizeof(name), "%s.tmp", path);
        assert(remove(name) == 0);
        /* bak = A, checked by the g3 marker */
        write_file(".bak", "", 0, data[0]);
    }
}

static void forget(void)
{
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;

    /* Before the card is replaced: every cut of the drop, from every layout,
       loads the card a load picked before it (checked, or as an import),
       never an older one or an empty card. */
    for (int layout = 0; layout < 5; layout++)
        for (int cut = 0;; cut++)
        {
            forget_layout(layout, &f);
            unsigned start = changes;
            changes_left = cut;
            esp_err_t result = pcsx_mcd_file_forget(path, work);
            bool whole = changes - start <= (unsigned)cut;
            changes_left = -1;
            assert(boot(&f, &loaded) == ESP_OK);
            if (layout == 4)
                assert_formatted();
            else
            {
                assert(loaded == PCSX_MCD_CHECKED || loaded == PCSX_MCD_IMPORTED);
                assert_card(data[0]);
            }
            if (whole)
            {
                assert(result == ESP_OK && cut >= 1);
                assert(layout == 4 || loaded == PCSX_MCD_IMPORTED);
                break;
            }
            assert(result == ESP_FAIL);
        }
    /* A checked card that would not load as an import (no "MC": a game may
       write sector 0): its markers stay and the change is refused, as the
       newest checked card, in the primary or in a newer tmp. */
    static uint8_t odd[PCSX_MCD_BYTES];
    memcpy(odd, data[0], PCSX_MCD_BYTES);
    odd[0] = 'X';
    for (int in_tmp = 0; in_tmp < 2; in_tmp++)
    {
        char name[600];

        clear();
        assert(boot(&f, &loaded) == ESP_OK);
        assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK);
        assert(pcsx_mcd_file_commit(&f, in_tmp ? data[2] : odd, work) == ESP_OK);
        if (in_tmp)
        {
            write_file(".tmp", "", 0, odd);
            snprintf(name, sizeof(name), ".v00000009-%08x",
                    (unsigned)esp_rom_crc32_le(0, odd, PCSX_MCD_BYTES));
            write_file(name, "", 0, NULL);
        }
        assert(pcsx_mcd_file_forget(path, work) == ESP_ERR_INVALID_RESPONSE);
        assert(markers() >= 2 && same_file("", odd));
        assert(boot(&f, &loaded) == ESP_OK && loaded == PCSX_MCD_CHECKED);
        assert_card(odd);
    }

    /* A primary that cannot be read: nothing changes. */
    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
    read_fails = "1).mcd";
    unsigned before = changes;
    assert(pcsx_mcd_file_forget(path, work) == ESP_FAIL && changes == before);
    read_fails = NULL;
    /* Also when only its second read (after the files are normal) fails */
    read_fails_name = path;
    read_fail_skip = 1;
    assert(pcsx_mcd_file_forget(path, work) == ESP_FAIL && changes == before);
    read_fail_skip = 0;
    read_fails_name = NULL;
    assert(markers() == 2 && exists(".bak"));
}

/* I/O errors change no file. */
static void io_errors(void)
{
    static const char vgs[64] = "VgsM";
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;
    char name[600];

    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
    snprintf(name, sizeof(name), ".v%08x-%08x", 1u,
            (unsigned)esp_rom_crc32_le(0, data[0], PCSX_MCD_BYTES));
    stat_fails = name;
    memset(&f, 0, sizeof(f));
    unsigned before = changes;
    assert(pcsx_mcd_file_load(&f, path, card, work, &loaded) == ESP_FAIL);
    assert(changes == before);
    stat_fails = NULL;
    assert(same_file("", data[0]) && markers() == 1 && !exists(".bad-1"));
    /* A header import with a tmp and a bak: a header that cannot be read or
       closed, a primary that cannot be read, a listing that cannot be
       closed. Nothing moves. */
    for (int k = 0; k < 4; k++)
    {
        clear();
        write_file("", vgs, sizeof(vgs), data[0]);
        write_file(".tmp", "", 0, data[1]);
        write_file(".bak", "", 0, data[2]);
        header_read_fails = k == 0;
        header_close_fails = k == 1;
        read_fails = k == 2 ? "1).mcd" : NULL;
        closedir_fails = k == 3;
        memset(&f, 0, sizeof(f));
        before = changes;
        assert(pcsx_mcd_file_load(&f, path, card, work, &loaded) == ESP_FAIL);
        assert(changes == before);
        header_read_fails = header_close_fails = closedir_fails = false;
        read_fails = NULL;
        assert(exists("") && same_file(".tmp", data[1]) && same_file(".bak", data[2]));
        assert(!exists(".bad-1") && !exists(".old-1") && !markers());
    }
}

static void read_errors(void)
{
    struct pcsx_mcd_files f;
    enum pcsx_mcd_loaded loaded;

    clear();
    assert(boot(&f, &loaded) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[0], work) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, data[1], work) == ESP_OK);
    /* The bak cannot be read after the primary: the primary's bytes stay. */
    memset(&f, 0, sizeof(f));
    memset(card, 0xee, sizeof(card));
    read_fails = ".bak";
    assert(pcsx_mcd_file_load(&f, path, card, work, &loaded) == ESP_FAIL);
    assert_card(data[1]);
    assert(same_file("", data[1]) && same_file(".bak", data[0]));
    read_fails = NULL;
    listing_fails = true;
    memset(card, 0xee, sizeof(card));
    assert(pcsx_mcd_file_load(&f, path, card, work, &loaded) == ESP_FAIL);
    assert_formatted();
    listing_fails = false;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    snprintf(root, sizeof(root), "%s", argv[1]);
    snprintf(path, sizeof(path), "%s/saves/ps1/Game/Game (Disc 1).mcd", root);
    for (unsigned i = 0; i < 4; i++)
        make_card(data[i], i);

    first_use_and_rotation();
    commit_cuts(false);
    commit_cuts(true);
    commit_failures();
    unsettled_commit();
    bad_primary();
    recovery_keeps_bak();
    cut_leftovers();
    imports();
    hle_delete();
    marker_rules();
    many_markers();
    forget();
    io_errors();
    read_errors();
    printf("PASS\n");
    return 0;
}
