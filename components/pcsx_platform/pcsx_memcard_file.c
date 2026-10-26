/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_memcard_file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_rom_crc.h"

/* "v" + 8 hex + "-" + 8 hex after "<name>." */
#define MARKER_CHARS 18
#define SET_ASIDE_MAX 999
#define VGS_HEADER 64
#define GME_HEADER 3904

static const char *TAG = "pcsx_mcd";

enum which
{
    PRIMARY,
    TMP,
    BAK,
    FILES
};

static const char *const suffixes[FILES] = {"", ".tmp", ".bak"};

struct candidate
{
    bool exists, checked;
    long size;
    struct pcsx_mcd_version version;
};

/* Every marker of a card; the list grows as needed. */
struct scan
{
    struct pcsx_mcd_version *markers;
    unsigned count, capacity;
    uint32_t highest;
};

static void file_name(char *out, const char *path, enum which which)
{
    snprintf(out, PCSX_MCD_PATH_BYTES + 32, "%s%s", path, suffixes[which]);
}

static void marker_name(char *out, const char *path, struct pcsx_mcd_version version)
{
    snprintf(out, PCSX_MCD_PATH_BYTES + 32, "%s.v%08x-%08x", path, (unsigned)version.gen,
            (unsigned)version.crc);
}

static bool parse_hex(const char *text, uint32_t *value)
{
    uint32_t v = 0;

    for (int i = 0; i < 8; i++)
    {
        char c = text[i];
        unsigned digit;

        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        else
            return false;
        v = v << 4 | digit;
    }
    *value = v;
    return true;
}

enum found
{
    FOUND_YES,
    FOUND_NO,
    FOUND_ERROR,    /* an I/O error: nothing may be changed */
};

/* A marker is an empty regular file. A name gone since the listing is no
   marker; other stat() errors are I/O errors. */
static enum found marker_file(const char *name)
{
    struct stat info;

    if (stat(name, &info) != 0)
        return errno == ENOENT ? FOUND_NO : FOUND_ERROR;
    return S_ISREG(info.st_mode) && info.st_size == 0 ? FOUND_YES : FOUND_NO;
}

static void free_scan(struct scan *scan)
{
    free(scan->markers);
    memset(scan, 0, sizeof(*scan));
}

/* Lists the markers of path. False on a listing or memory error. */
static bool scan_markers(const char *path, struct scan *scan)
{
    char dir[PCSX_MCD_PATH_BYTES], name[PCSX_MCD_PATH_BYTES + 32];
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    size_t base_length = strlen(base);
    struct dirent *entry;
    DIR *listing;

    memset(scan, 0, sizeof(*scan));
    snprintf(dir, sizeof(dir), "%.*s", slash ? (int)(slash - path) : 1, slash ? path : ".");
    errno = 0;
    listing = opendir(dir);
    if (!listing)
        return errno == ENOENT;
    while ((errno = 0, entry = readdir(listing)) != NULL)
    {
        const char *tail = entry->d_name + base_length;
        struct pcsx_mcd_version version;

        if (strlen(entry->d_name) != base_length + 1 + MARKER_CHARS
                || strncasecmp(entry->d_name, base, base_length) != 0
                || tail[0] != '.' || (tail[1] != 'v' && tail[1] != 'V') || tail[10] != '-'
                || !parse_hex(tail + 2, &version.gen) || !parse_hex(tail + 11, &version.crc)
                || !version.gen)
            continue;
        snprintf(name, sizeof(name), "%s/%s", dir, entry->d_name);
        enum found found = marker_file(name);
        if (found == FOUND_ERROR)
            break;
        if (found == FOUND_NO)
        {
            ESP_LOGW(TAG, "Not a marker: %s", name);
            continue;
        }
        if (scan->count == scan->capacity)
        {
            unsigned capacity = scan->capacity ? scan->capacity * 2 : 8;
            void *markers = realloc(scan->markers, capacity * sizeof(*scan->markers));
            if (!markers)
            {
                errno = ENOMEM;
                break;
            }
            scan->markers = markers;
            scan->capacity = capacity;
        }
        if (version.gen > scan->highest)
            scan->highest = version.gen;
        scan->markers[scan->count++] = version;
    }
    bool listed = errno == 0;
    if (closedir(listing) != 0)
        listed = false;
    if (!listed)
    {
        ESP_LOGE(TAG, "Cannot list the markers of %s", path);
        free_scan(scan);
    }
    return listed;
}

/* Highest generation with this CRC, or 0. */
static uint32_t checked_gen(const struct scan *scan, uint32_t crc)
{
    uint32_t gen = 0;

    for (unsigned i = 0; i < scan->count; i++)
        if (scan->markers[i].crc == crc && scan->markers[i].gen > gen)
            gen = scan->markers[i].gen;
    return gen;
}

/* Reads a whole file of up to PCSX_MCD_BYTES + GME_HEADER bytes into data
   (which holds PCSX_MCD_BYTES): only its last PCSX_MCD_BYTES are kept.
   ESP_ERR_NOT_FOUND when missing, ESP_ERR_INVALID_SIZE for other sizes. */
static esp_err_t read_file(const char *name, uint8_t *data, long *size)
{
    struct stat info;
    FILE *file;

    if (stat(name, &info) != 0)
        return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    *size = info.st_size;
    if (*size != PCSX_MCD_BYTES && *size != PCSX_MCD_BYTES + VGS_HEADER
            && *size != PCSX_MCD_BYTES + GME_HEADER)
        return ESP_ERR_INVALID_SIZE;
    file = fopen(name, "rb");
    if (!file)
        return ESP_FAIL;
    bool read = fseek(file, *size - PCSX_MCD_BYTES, SEEK_SET) == 0
            && fread(data, 1, PCSX_MCD_BYTES, file) == PCSX_MCD_BYTES;
    if (fclose(file) != 0)
        read = false;
    return read ? ESP_OK : ESP_FAIL;
}

/* An import: raw, VGS or DexDrive form, card data starting with "MC". The
   directory checksums are not checked (HLE delete leaves them stale). */
static enum found import_form(const char *name, long size, const uint8_t *data)
{
    static const char vgs[] = "VgsM", gme[] = "123-456-STD";
    char header[sizeof(gme)];
    bool ok = size == PCSX_MCD_BYTES;

    if (!ok)
    {
        const char *magic = size == PCSX_MCD_BYTES + VGS_HEADER ? vgs : gme;
        size_t length = strlen(magic);
        FILE *file = fopen(name, "rb");

        if (!file)
            return FOUND_ERROR;
        bool read = fread(header, 1, length, file) == length;
        if (fclose(file) != 0 || !read)
            return FOUND_ERROR;
        ok = memcmp(header, magic, length) == 0;
    }
    return ok && data[0] == 'M' && data[1] == 'C' ? FOUND_YES : FOUND_NO;
}

/* Moves a file to <path>.<kind>-N with the first free N. */
static bool set_aside(const char *path, enum which which, const char *kind)
{
    char from[PCSX_MCD_PATH_BYTES + 32], to[PCSX_MCD_PATH_BYTES + 48];
    struct stat info;

    file_name(from, path, which);
    for (unsigned n = 1; n <= SET_ASIDE_MAX; n++)
    {
        snprintf(to, sizeof(to), "%s.%s-%u", path, kind, n);
        if (stat(to, &info) == 0)
            continue;
        if (errno != ENOENT)
            break;
        if (rename(from, to) == 0)
        {
            ESP_LOGW(TAG, "Set aside: %s", to);
            return true;
        }
        if (errno != EEXIST)
            break;
    }
    ESP_LOGE(TAG, "Cannot set aside %s", from);
    return false;
}

static bool move(const char *path, enum which from, enum which to)
{
    char a[PCSX_MCD_PATH_BYTES + 32], b[PCSX_MCD_PATH_BYTES + 32];

    file_name(a, path, from);
    file_name(b, path, to);
    return rename(a, b) == 0;
}

static bool remove_file(const char *name)
{
    return remove(name) == 0 || errno == ENOENT;
}

/* A tmp a cut commit left that the load does not use: removed when it holds
   the data of the primary or the bak kept, else it replaces <path>.cut, so
   repeated cuts keep one file. */
static bool drop_tmp(const char *path, const struct candidate *c)
{
    char tmp[PCSX_MCD_PATH_BYTES + 32], cut[PCSX_MCD_PATH_BYTES + 32];
    const struct candidate *t = &c[TMP];

    file_name(tmp, path, TMP);
    for (int i = PRIMARY; i < FILES; i++)
        if (i != TMP && t->checked && c[i].exists && c[i].checked
                && c[i].version.crc == t->version.crc)
            return remove_file(tmp);
    snprintf(cut, sizeof(cut), "%s.cut", path);
    if (!remove_file(cut) || rename(tmp, cut) != 0)
    {
        ESP_LOGE(TAG, "Cannot keep %s as %s", tmp, cut);
        return false;
    }
    ESP_LOGW(TAG, "Kept: %s", cut);
    return true;
}

/* Creates a marker; an existing empty one with the same name is reused. */
static bool make_marker(const char *path, struct pcsx_mcd_version version)
{
    char name[PCSX_MCD_PATH_BYTES + 32];
    int fd;

    marker_name(name, path, version);
    fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0)
        return errno == EEXIST && marker_file(name) == FOUND_YES;
    return close(fd) == 0;
}

/* Removes the markers other than keep[0] and keep[1] (gen 0: none). */
static void clean_markers(const char *path, const struct scan *scan,
        const struct pcsx_mcd_version keep[2])
{
    char name[PCSX_MCD_PATH_BYTES + 32];

    for (unsigned i = 0; i < scan->count; i++)
    {
        const struct pcsx_mcd_version *m = &scan->markers[i];

        if ((m->gen == keep[0].gen && m->crc == keep[0].crc)
                || (m->gen == keep[1].gen && m->crc == keep[1].crc))
            continue;
        marker_name(name, path, *m);
        if (!remove_file(name))
            ESP_LOGW(TAG, "Marker kept: %s", name);
    }
}

/* Writes data to <path>.tmp and reads it back into work. */
static bool write_tmp(const char *path, const uint8_t *data, uint8_t *work, uint32_t crc)
{
    char name[PCSX_MCD_PATH_BYTES + 32];
    FILE *file;
    long size;

    file_name(name, path, TMP);
    file = fopen(name, "wb");
    bool written = file && fwrite(data, 1, PCSX_MCD_BYTES, file) == PCSX_MCD_BYTES
            && fflush(file) == 0 && fsync(fileno(file)) == 0;
    if (file && fclose(file) != 0)
        written = false;
    written = written && read_file(name, work, &size) == ESP_OK && size == PCSX_MCD_BYTES
            && esp_rom_crc32_le(0, work, PCSX_MCD_BYTES) == crc;
    if (!written)
        remove_file(name);
    return written;
}

/* Makes the folders of path; the first component is the mounted volume. */
static bool make_dirs(const char *path)
{
    char dir[PCSX_MCD_PATH_BYTES];
    char *p;

    snprintf(dir, sizeof(dir), "%s", path);
    p = strchr(dir + 1, '/');
    if (!p)
        return false;
    for (p++; *p; p++)
    {
        if (*p != '/')
            continue;
        *p = 0;
        if (mkdir(dir, 0777) != 0 && errno != EEXIST)
            return false;
        *p = '/';
    }
    return true;
}

static void next_generation(struct pcsx_mcd_files *files, uint32_t highest)
{
    files->next = highest == UINT32_MAX ? 0 : highest + 1;
}

/* No markers: an import, an upload, or the first use. */
static esp_err_t bootstrap(struct pcsx_mcd_files *files, struct candidate c[FILES],
        uint8_t *card, uint8_t *work, enum pcsx_mcd_loaded *loaded)
{
    const char *path = files->path;
    char name[PCSX_MCD_PATH_BYTES + 32];
    long size;

    enum found form = FOUND_NO;

    *loaded = PCSX_MCD_FORMATTED;
    memset(&files->primary, 0, sizeof(files->primary));
    memset(&files->bak, 0, sizeof(files->bak));
    files->next = 1;
    /* The primary is read and checked before any file moves. */
    file_name(name, path, PRIMARY);
    if (c[PRIMARY].exists)
    {
        esp_err_t result = read_file(name, work, &size);
        if (result == ESP_FAIL)
            return ESP_FAIL;
        form = result == ESP_OK ? import_form(name, size, work) : FOUND_NO;
        if (form == FOUND_ERROR)
            return ESP_FAIL;
    }
    if ((c[TMP].exists && !drop_tmp(path, c))
            || (c[BAK].exists && !set_aside(path, BAK, "old")))
        return ESP_FAIL;
    if (!c[PRIMARY].exists)
        return ESP_OK;
    if (form == FOUND_NO)
    {
        ESP_LOGW(TAG, "Not a memory card: %s", name);
        return set_aside(path, PRIMARY, "bad") ? ESP_OK : ESP_FAIL;
    }
    struct pcsx_mcd_version version = {1, esp_rom_crc32_le(0, work, PCSX_MCD_BYTES)};
    if (card)
        memcpy(card, work, PCSX_MCD_BYTES);
    *loaded = PCSX_MCD_IMPORTED;
    if (size != PCSX_MCD_BYTES)
    {
        /* A header form becomes raw generation 1; the original is kept. */
        if (!write_tmp(path, card ? card : work, work, version.crc)
                || !make_marker(path, version) || !set_aside(path, PRIMARY, "old")
                || !move(path, TMP, PRIMARY))
            return ESP_FAIL;
    }
    else if (!make_marker(path, version))
        return ESP_FAIL;
    files->primary = version;
    files->next = 2;
    ESP_LOGI(TAG, "Imported %s", name);
    return ESP_OK;
}

static esp_err_t load_files(struct pcsx_mcd_files *files, const char *path, uint8_t *card,
        uint8_t *work, enum pcsx_mcd_loaded *loaded, struct scan *scan)
{
    struct candidate c[FILES] = {0};
    int best = -1;

    /* The best checked candidate stays in card while later ones are read
       into work; the order breaks ties. */
    for (int i = 0; i < FILES; i++)
    {
        char name[PCSX_MCD_PATH_BYTES + 32];
        esp_err_t result;

        file_name(name, path, i);
        result = read_file(name, work, &c[i].size);
        if (result == ESP_ERR_NOT_FOUND)
            continue;
        c[i].exists = true;
        if (result == ESP_FAIL)
        {
            ESP_LOGE(TAG, "Cannot read %s", name);
            return ESP_FAIL;
        }
        if (result != ESP_OK || c[i].size != PCSX_MCD_BYTES)
            continue;
        c[i].version.crc = esp_rom_crc32_le(0, work, PCSX_MCD_BYTES);
        c[i].version.gen = checked_gen(scan, c[i].version.crc);
        c[i].checked = c[i].version.gen != 0;
        if (c[i].checked && (best < 0 || c[i].version.gen > c[best].version.gen))
        {
            best = i;
            if (card)
                memcpy(card, work, PCSX_MCD_BYTES);
        }
    }
    if (!scan->count)
        return bootstrap(files, c, card, work, loaded);

    next_generation(files, scan->highest);
    memset(&files->primary, 0, sizeof(files->primary));
    memset(&files->bak, 0, sizeof(files->bak));
    if (best < 0)
    {
        /* Nothing checked: everything is kept aside; the core's card stays. */
        for (int i = 0; i < FILES; i++)
            if (c[i].exists && !set_aside(path, i, "bad"))
                return ESP_FAIL;
        clean_markers(path, scan, (struct pcsx_mcd_version[2]){{0}});
        return ESP_OK;
    }
    *loaded = PCSX_MCD_CHECKED;
    if (best == TMP)
    {
        if (c[PRIMARY].checked)
        {
            /* A cut during a commit: rotate as the commit would. */
            char bak[PCSX_MCD_PATH_BYTES + 32];

            file_name(bak, path, BAK);
            if (!remove_file(bak) || !move(path, PRIMARY, BAK))
                return ESP_FAIL;
            c[BAK] = c[PRIMARY];
        }
        else if (c[PRIMARY].exists && !set_aside(path, PRIMARY, "bad"))
            return ESP_FAIL;
        if (!move(path, TMP, PRIMARY))
            return ESP_FAIL;
        c[PRIMARY] = c[TMP];
        c[TMP].exists = false;
    }
    else if (best == BAK)
    {
        if (c[PRIMARY].exists && !set_aside(path, PRIMARY, "bad"))
            return ESP_FAIL;
        c[PRIMARY].exists = c[PRIMARY].checked = false;
    }
    if (c[TMP].exists && !drop_tmp(path, c))
        return ESP_FAIL;
    if (c[BAK].exists && !c[BAK].checked && !set_aside(path, BAK, "bad"))
        return ESP_FAIL;
    if (c[PRIMARY].checked)
        files->primary = c[PRIMARY].version;
    if (c[BAK].exists && c[BAK].checked)
        files->bak = c[BAK].version;
    clean_markers(path, scan, (struct pcsx_mcd_version[2]){files->primary, files->bak});
    return ESP_OK;
}

esp_err_t pcsx_mcd_file_load(struct pcsx_mcd_files *files, const char *path, uint8_t *card,
        uint8_t *work, enum pcsx_mcd_loaded *loaded)
{
    struct scan scan;

    *loaded = PCSX_MCD_FORMATTED;
    if (path != files->path)
    {
        if (strlen(path) >= sizeof(files->path))
            return ESP_ERR_INVALID_SIZE;
        strcpy(files->path, path);
    }
    if (!scan_markers(path, &scan))
        return ESP_FAIL;
    esp_err_t result = load_files(files, path, card, work, loaded, &scan);
    free_scan(&scan);
    return result;
}

esp_err_t pcsx_mcd_file_commit(struct pcsx_mcd_files *files, const uint8_t *card,
        uint8_t *work)
{
    const char *path = files->path;
    char name[PCSX_MCD_PATH_BYTES + 32];
    struct pcsx_mcd_version version = {files->next, esp_rom_crc32_le(0, card, PCSX_MCD_BYTES)};
    enum pcsx_mcd_loaded loaded;
    struct scan scan;

    if (files->primary.gen && files->primary.crc == version.crc)
        return ESP_OK;
    if (!version.gen)
    {
        ESP_LOGE(TAG, "No card generation left: %s", path);
        return ESP_ERR_INVALID_STATE;
    }
    if (!make_dirs(path) || !write_tmp(path, card, work, version.crc))
        return ESP_FAIL;
    bool done = make_marker(path, version);
    if (!done)
    {
        file_name(name, path, TMP);
        remove_file(name);
        return ESP_FAIL;
    }
    /* Only a checked primary replaces the checked backup. */
    if (files->primary.gen)
    {
        file_name(name, path, BAK);
        done = remove_file(name) && move(path, PRIMARY, BAK);
    }
    done = done && move(path, TMP, PRIMARY);
    if (!done)
    {
        /* Make the files normal again; the RAM is not touched. */
        ESP_LOGE(TAG, "Card commit stopped: %s", path);
        return pcsx_mcd_file_load(files, path, NULL, work, &loaded) == ESP_OK
                ? ESP_FAIL : ESP_ERR_INVALID_STATE;
    }
    if (files->primary.gen)
        files->bak = files->primary;
    files->primary = version;
    next_generation(files, version.gen);
    if (scan_markers(path, &scan))
    {
        clean_markers(path, &scan, (struct pcsx_mcd_version[2]){files->primary, files->bak});
        free_scan(&scan);
    }
    return ESP_OK;
}

esp_err_t pcsx_mcd_file_forget(const char *path, uint8_t *work)
{
    char name[PCSX_MCD_PATH_BYTES + 32];
    struct pcsx_mcd_version primary = {0};
    struct pcsx_mcd_files files = {0};
    enum pcsx_mcd_loaded loaded;
    struct scan scan;
    bool done = true;
    long size;

    if (strlen(path) >= PCSX_MCD_PATH_BYTES)
        return ESP_ERR_INVALID_SIZE;
    /* First the files are made normal as a load would (a cut commit is
       finished), and the card a load picks becomes the primary: the markers
       then go only once nothing newer than the primary is left. */
    if (pcsx_mcd_file_load(&files, path, NULL, work, &loaded) != ESP_OK)
        return ESP_FAIL;
    if (!files.primary.gen && files.bak.gen && !move(path, BAK, PRIMARY))
        return ESP_FAIL;
    /* Nothing more changes until the primary's CRC is known. */
    file_name(name, path, PRIMARY);
    esp_err_t result = read_file(name, work, &size);
    if (result == ESP_OK && size == PCSX_MCD_BYTES)
        primary.crc = esp_rom_crc32_le(0, work, PCSX_MCD_BYTES);
    else if (result == ESP_FAIL)
        return ESP_FAIL;
    /* Without markers the card must still load: as an import, which needs
       "MC". A checked card without it keeps its markers; the change is
       refused. */
    if (result == ESP_OK && (work[0] != 'M' || work[1] != 'C'))
        return ESP_ERR_INVALID_RESPONSE;
    if (!scan_markers(path, &scan))
        return ESP_FAIL;
    /* The primary's markers go last: until then a cut loads the primary
       as checked, and after that as an import. */
    for (int pass = 0; pass < 2 && done; pass++)
        for (unsigned i = 0; i < scan.count && done; i++)
        {
            bool own = result == ESP_OK && scan.markers[i].crc == primary.crc;

            if (own != (pass == 1))
                continue;
            marker_name(name, path, scan.markers[i]);
            done = remove_file(name);
        }
    free_scan(&scan);
    /* Without markers the next load keeps tmp as .cut and sets bak aside (.old-N). */
    return done ? ESP_OK : ESP_FAIL;
}
