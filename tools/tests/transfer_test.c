/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_transfer.c on a host folder ("sdcard" in the
   working folder): path checks and escapes, the card's case and 8.3 names,
   the private work folder, list, download, upload with replace and
   recovery, rename, delete, the X-PCSX header, and the running game's disc
   folder, the files its CUE names elsewhere, and its states; a replace cut
   by failing renames stays pending until it is undone. */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TRANSFER_ROOT "sdcard"

/* Renames to one path fail on request, as a card error would. */
static const char *rename_fail_to;
/* A cut: after cut_after renames and removes in all, none works. A single
   error: change number fail_one fails, the others work. */
static unsigned changes, cut_after, fail_one;
int test_rename(const char *from, const char *to);
int test_remove(const char *path);
#define rename test_rename
#define remove test_remove
#include "p4_transfer.c"
/* The card files, through the memory card's own file layer */
#define TAG mcd_tag
#define read_file mcd_read_file
#include "../../components/pcsx_platform/pcsx_memcard_file.c"
#undef TAG
#undef read_file
#undef rename
#undef remove

static bool cut(void)
{
    if (fail_one)
        return ++changes == fail_one;
    return cut_after && ++changes > cut_after;
}

int test_rename(const char *from, const char *to)
{
    if (cut() || (rename_fail_to && !strcmp(to, rename_fail_to)))
    {
        errno = EIO;
        return -1;
    }
    return rename(from, to);
}

int test_remove(const char *path)
{
    if (cut())
    {
        errno = EIO;
        return -1;
    }
    return remove(path);
}

__asm__(".data\n"
        ".globl _binary_transfer_html_start\n_binary_transfer_html_start:\n"
        ".asciz \"<p>page</p>\"\n"
        ".globl _binary_transfer_html_end\n_binary_transfer_html_end:\n"
        ".text\n");

void mock_log(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}

/* The board */
bool p4_sd_ready(void)
{
    return true;
}

uint8_t p4_sd_drive(void)
{
    return 0;
}

static bool no_game;
const char *p4_game_path(void)
{
    if (no_game)
        return "";
    return "sdcard/Roms/Game One/Game One.cue";
}

esp_err_t pcsx_board_state_path(const char *game, char *path, size_t capacity)
{
    assert(!strcmp(game, p4_game_path()));
    snprintf(path, capacity, "sdcard/states/ps1/Game One/Game One.state");
    return ESP_OK;
}

#define CARD "sdcard/saves/ps1/Game One/Game One.mcd"
esp_err_t pcsx_board_card_path(const char *game, char *path, size_t capacity)
{
    assert(!strcmp(game, p4_game_path()));
    snprintf(path, capacity, CARD);
    return ESP_OK;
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

/* The card's older files go before a change, by the real file layer; a
   failure can be forced. */
static unsigned forgets;
static bool forget_fails;
esp_err_t pcsx_memcard_forget(const char *path)
{
    static uint8_t work[PCSX_MCD_BYTES];

    forgets++;
    return forget_fails ? ESP_FAIL : pcsx_mcd_file_forget(path, work);
}

void *heap_caps_malloc(size_t size, unsigned caps)
{
    assert(caps == MALLOC_CAP_SPIRAM);
    return malloc(size);
}

void heap_caps_free(void *p)
{
    free(p);
}

void *heap_caps_aligned_alloc(size_t alignment, size_t size, unsigned caps)
{
    assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA));
    return aligned_alloc(alignment, size);
}

static int locks;
SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    return &locks;
}

int xSemaphoreTake(SemaphoreHandle_t s, unsigned ticks)
{
    return 1;
}

int xSemaphoreGive(SemaphoreHandle_t s)
{
    return 1;
}

/* The server: handlers are called directly. */
static unsigned handlers, starts, stops;

bool httpd_uri_match_wildcard(const char *reference, const char *uri, size_t length)
{
    return false;
}

esp_err_t httpd_start(httpd_handle_t *server, const httpd_config_t *config)
{
    assert(config->stack_size == 8192 && config->max_open_sockets == TRANSFER_CLIENTS);
    assert(config->uri_match_fn == httpd_uri_match_wildcard && config->lru_purge_enable);
    assert(config->task_caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    *server = &handlers;
    starts++;
    return ESP_OK;
}

static bool stop_fails;
esp_err_t httpd_stop(httpd_handle_t server)
{
    stops++;
    return stop_fails ? ESP_FAIL : ESP_OK;
}

esp_err_t httpd_register_uri_handler(httpd_handle_t server, const httpd_uri_t *uri)
{
    handlers++;
    return ESP_OK;
}

esp_err_t httpd_resp_set_type(httpd_req_t *request, const char *type)
{
    snprintf(request->type, sizeof(request->type), "%s", type);
    return ESP_OK;
}

esp_err_t httpd_resp_set_status(httpd_req_t *request, const char *status)
{
    request->status = atoi(status);
    return ESP_OK;
}

static void answer(httpd_req_t *request, const char *data, size_t length)
{
    assert(!request->ended && request->out_length + length < sizeof(request->out));
    memcpy(request->out + request->out_length, data, length);
    request->out_length += length;
    request->out[request->out_length] = '\0';
}

esp_err_t httpd_resp_send(httpd_req_t *request, const char *data, ssize_t length)
{
    answer(request, data, length < 0 ? strlen(data) : (size_t)length);
    request->ended = true;
    return ESP_OK;
}

esp_err_t httpd_resp_send_chunk(httpd_req_t *request, const char *data, ssize_t length)
{
    if (!data)
        request->ended = true;
    else
        answer(request, data, length < 0 ? strlen(data) : (size_t)length);
    return ESP_OK;
}

esp_err_t httpd_resp_sendstr(httpd_req_t *request, const char *text)
{
    return httpd_resp_send(request, text, -1);
}

/* As the server: ESP_OK once the error is sent. */
esp_err_t httpd_resp_send_err(httpd_req_t *request, httpd_err_code_t code, const char *text)
{
    request->status = code;
    httpd_resp_send(request, text, -1);
    return ESP_OK;
}

esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *request, const char *field, char *value,
        size_t size)
{
    const char *text = !strcmp(field, "X-PCSX") ? request->marker
            : !strcmp(field, "Destination") ? request->destination : NULL;

    if (!text)
        return ESP_ERR_NOT_FOUND;
    snprintf(value, size, "%s", text);
    return ESP_OK;
}

esp_err_t httpd_req_get_url_query_str(httpd_req_t *request, char *query, size_t size)
{
    if (!request->query)
        return ESP_ERR_NOT_FOUND;
    snprintf(query, size, "%s", request->query);
    return ESP_OK;
}

esp_err_t httpd_query_key_value(const char *query, const char *key, char *value, size_t size)
{
    size_t length = strlen(key);

    if (strncmp(query, key, length) || query[length] != '=')
        return ESP_ERR_NOT_FOUND;
    snprintf(value, size, "%s", query + length + 1);
    return ESP_OK;
}

int httpd_req_recv(httpd_req_t *request, char *data, size_t size)
{
    size_t left = request->content_len - request->body_at;

    if (request->timeouts)
    {
        request->timeouts--;
        return HTTPD_SOCK_ERR_TIMEOUT;
    }
    if (request->fail_at && request->body_at >= request->fail_at)
        return -1;
    /* Three bytes at a time, to cross reads */
    size = size < left ? size : left;
    size = size < 3 ? size : 3;
    memcpy(data, request->body + request->body_at, size);
    request->body_at += size;
    return (int)size;
}

/* Files on the card */
static void put(const char *path, const char *text)
{
    FILE *file = fopen(path, "wb");

    assert(file && fputs(text, file) >= 0 && fclose(file) == 0);
}

static const char *read_file(const char *path)
{
    static char data[4096];
    FILE *file = fopen(path, "rb");

    if (!file)
        return NULL;
    size_t size = fread(data, 1, sizeof(data) - 1, file);
    fclose(file);
    data[size] = '\0';
    return data;
}

static bool exists(const char *path)
{
    struct stat info;

    return stat(path, &info) == 0;
}

static bool changed(void)
{
    struct p4_transfer_status status;

    p4_transfer_status(&status);
    return status.game_changed;
}

static httpd_req_t request(const char *uri)
{
    httpd_req_t r = {.uri = uri, .marker = "1"};

    return r;
}

static httpd_req_t *upload(const char *uri, const char *body)
{
    static httpd_req_t r;

    r = request(uri);
    r.body = body;
    r.content_len = strlen(body);
    return &r;
}

static void test_paths(void)
{
    char text[64], path[TRANSFER_PATH_MAX];

    strcpy(text, "/a%41%2fb%20c");
    assert(transfer_unescape(text) && !strcmp(text, "/aA/b c"));
    strcpy(text, "/a%zz");
    assert(!transfer_unescape(text));
    strcpy(text, "/a%00");
    assert(!transfer_unescape(text));
    strcpy(text, "/a%4");
    assert(!transfer_unescape(text));

    strcpy(text, "/a/b//");
    assert(transfer_relative_path(text) && !strcmp(text, "/a/b"));
    strcpy(text, "/");
    assert(transfer_relative_path(text) && !strcmp(text, "/"));
    static const char *const bad[] = {"a", "/a//b", "/../b", "/a/..", "/a./b", "/a /b",
        "/a:b", "/a\\b", "/a*", "/a?", "/a\"", "/a<", "/a>", "/a|", "/a\001", "/a\177"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        strcpy(text, bad[i]);
        assert(!transfer_relative_path(text));
    }

    /* Each part takes the card's case; a long name's alias resolves to it;
       a missing last part is kept as given. */
    put("sdcard/Roms/Game One/LongFileName.txt", "x");
    assert(transfer_path("/roms/GAME%20ONE/longfi~1.txt", path, sizeof(path)));
    assert(!strcmp(path, "sdcard/Roms/Game One/LongFileName.txt"));
    assert(transfer_path("/roms/new.bin", path, sizeof(path)));
    assert(!strcmp(path, "sdcard/Roms/new.bin"));
    assert(transfer_path("/", path, sizeof(path)) && !strcmp(path, "sdcard"));
    assert(!transfer_path("/missing/new.bin", path, sizeof(path)));
    /* The work folder stays private in any case. */
    assert(mkdir("sdcard/.pcsx-upload", 0700) == 0);
    assert(!transfer_path("/.PCSX-Upload", path, sizeof(path)));
    assert(!transfer_path("/.pcsx-upload/owner", path, sizeof(path)));
    assert(transfer_path("/.pcsx-uploads", path, sizeof(path)));
    assert(rmdir("sdcard/.pcsx-upload") == 0);
}

static void test_list_and_download(void)
{
    httpd_req_t r = request("/api/list");

    put("sdcard/a\"b.txt", "hello");
    put("sdcard/Hello.txt", "hello");
    put("sdcard/._a", "meta");
    r.query = "path=/";
    assert(transfer_list(&r) == ESP_OK && r.ended);
    assert(!strcmp(r.type, "application/json"));
    assert(strstr(r.out, "{\"name\":\"a\\\"b.txt\",\"dir\":false,\"size\":5}"));
    assert(strstr(r.out, "{\"name\":\"Roms\",\"dir\":true,\"size\":0}"));
    assert(!strstr(r.out, "._a") && r.out[0] == '[' && r.out[r.out_length - 1] == ']');
    r = request("/api/list");
    r.query = "path=/nothing";
    assert(transfer_list(&r) == ESP_OK && r.status == 404);
    r = request("/api/list");
    r.query = "path=/a%zz";
    assert(transfer_list(&r) == ESP_OK && r.status == 400);

    r = request("/files/HELLO.TXT");
    assert(transfer_download(&r) == ESP_OK && r.ended && !strcmp(r.out, "hello"));
    r = request("/files/Roms");
    assert(transfer_download(&r) == ESP_OK && r.status == 404);
    r = request("/");
    assert(transfer_page(&r) == ESP_OK && !strcmp(r.out, "<p>page</p>"));
}

static void test_upload(void)
{
    httpd_req_t *r;

    /* A new file, across reads and a receive timeout */
    r = upload("/files/Roms/new.bin", "0123456789");
    r->timeouts = 2;
    assert(transfer_upload(r) == ESP_OK && r->status == 201);
    assert(!strcmp(read_file("sdcard/Roms/new.bin"), "0123456789"));
    assert(!strcmp(read_file(TRANSFER_OWNER), "PCSX upload\n"));
    assert(!exists(TRANSFER_PART) && !exists(TRANSFER_TARGET) && !exists(TRANSFER_BACKUP));
    /* Replacing keeps the card's name. */
    r = upload("/files/roms/NEW.BIN", "abc");
    assert(transfer_upload(r) == ESP_OK);
    assert(!strcmp(read_file("sdcard/Roms/new.bin"), "abc") && !exists(TRANSFER_BACKUP));
    /* A cut upload keeps the old file. */
    r = upload("/files/Roms/new.bin", "0123456789");
    r->fail_at = 6;
    assert(transfer_upload(r) == ESP_FAIL && r->status == 500);
    assert(!strcmp(read_file("sdcard/Roms/new.bin"), "abc"));
    assert(!exists(TRANSFER_PART) && !exists(TRANSFER_BACKUP));
    /* Too many timeouts in a row */
    r = upload("/files/Roms/new.bin", "0123456789");
    r->timeouts = TRANSFER_RECV_RETRIES;
    assert(transfer_upload(r) == ESP_FAIL && !strcmp(read_file("sdcard/Roms/new.bin"), "abc"));

    /* The header, a folder, the root and the work folder */
    r = upload("/files/x.bin", "1");
    r->marker = NULL;
    assert(transfer_upload(r) == ESP_OK && r->status == 403 && !exists("sdcard/x.bin"));
    r = upload("/files/Roms", "1");
    assert(transfer_upload(r) == ESP_OK && r->status == 400);
    r = upload("/files/", "1");
    assert(transfer_upload(r) == ESP_OK && r->status == 400);
    r = upload("/files/.pcsx-upload/part", "1");
    assert(transfer_upload(r) == ESP_OK && r->status == 400);
    assert(!changed());
}

static void test_recover(void)
{
    /* A reset after the old file became the backup: it comes back. */
    put("sdcard/keep.bin", "old");
    assert(rename("sdcard/keep.bin", TRANSFER_BACKUP) == 0);
    put(TRANSFER_PART, "ne");
    FILE *file = fopen(TRANSFER_TARGET, "wb");
    assert(file && fwrite("sdcard/keep.bin", 1, 16, file) == 16 && fclose(file) == 0);
    assert(p4_transfer_recover() == ESP_OK);
    assert(!strcmp(read_file("sdcard/keep.bin"), "old"));
    assert(!exists(TRANSFER_PART) && !exists(TRANSFER_TARGET) && !exists(TRANSFER_BACKUP));
    /* A reset after the new file was in place: the backup goes. */
    put(TRANSFER_BACKUP, "older");
    file = fopen(TRANSFER_TARGET, "wb");
    assert(file && fwrite("sdcard/keep.bin", 1, 16, file) == 16 && fclose(file) == 0);
    assert(p4_transfer_recover() == ESP_OK && !strcmp(read_file("sdcard/keep.bin"), "old"));
    assert(!exists(TRANSFER_BACKUP));
    /* A bad record never drops the only original. */
    put(TRANSFER_BACKUP, "only");
    put(TRANSFER_TARGET, "sdcard/keep.bin");
    assert(p4_transfer_recover() == ESP_FAIL && !strcmp(read_file(TRANSFER_BACKUP), "only"));
    httpd_req_t r = request("/files/keep.bin");
    assert(transfer_delete(&r) == ESP_OK && r.status == 500 && exists("sdcard/keep.bin"));
    remove(TRANSFER_BACKUP);
    remove(TRANSFER_TARGET);
    /* A folder that is not ours is never used. */
    remove(TRANSFER_OWNER);
    put(TRANSFER_WORK_DIR "/user.txt", "mine");
    httpd_req_t *u = upload("/files/x.bin", "1");
    assert(transfer_upload(u) == ESP_OK && u->status == 404 && !exists("sdcard/x.bin"));
    assert(!strcmp(read_file(TRANSFER_WORK_DIR "/user.txt"), "mine"));
    assert(p4_transfer_recover() == ESP_OK);
    remove(TRANSFER_WORK_DIR "/user.txt");
    /* An empty folder or a cut marker is taken over. */
    put(TRANSFER_OWNER, "PCSX");
    u = upload("/files/x.bin", "1");
    assert(transfer_upload(u) == ESP_OK && !strcmp(read_file(TRANSFER_OWNER), "PCSX upload\n"));
}

static void test_rename_and_delete(void)
{
    httpd_req_t r = request("/files/x.bin");

    r.destination = "/files/Roms/y%20z.bin";
    assert(transfer_move(&r) == ESP_OK && exists("sdcard/Roms/y z.bin") && !exists("sdcard/x.bin"));
    r = request("/files/Roms/y%20z.bin");
    r.destination = "/files/Roms/new.bin";
    assert(transfer_move(&r) == ESP_OK && r.status == 400);
    r = request("/files/Roms/y%20z.bin");
    r.destination = "/other/x.bin";
    assert(transfer_move(&r) == ESP_OK && r.status == 400);
    r = request("/files/Roms/y%20z.bin");
    assert(transfer_move(&r) == ESP_OK && r.status == 400);
    r = request("/files/Roms/y%20z.bin");
    r.destination = "/files/.pcsx-upload/z";
    assert(transfer_move(&r) == ESP_OK && r.status == 400);
    r = request("/files/Roms/y%20z.bin");
    r.marker = NULL;
    assert(transfer_delete(&r) == ESP_OK && r.status == 403 && exists("sdcard/Roms/y z.bin"));
    r = request("/files/Roms/y%20z.bin");
    assert(transfer_delete(&r) == ESP_OK && !exists("sdcard/Roms/y z.bin"));
    r = request("/files/Roms/y%20z.bin");
    assert(transfer_delete(&r) == ESP_OK && r.status == 404);
    r = request("/files/Roms");
    assert(transfer_delete(&r) == ESP_OK && r.status == 404);
    assert(!changed());
}

static void test_game_files(void)
{
    httpd_req_t r;

    /* The disc folder: no rename or delete; an upload changes the game. */
    r = request("/files/roms/game%20one/game%20one.bin");
    assert(transfer_delete(&r) == ESP_OK && r.status == 403);
    r = request("/files/roms/game%20one/game%20one.bin");
    r.destination = "/files/Roms/moved.bin";
    assert(transfer_move(&r) == ESP_OK && r.status == 403);
    assert(!strcmp(read_file("sdcard/Roms/Game One/Game One.bin"), "disc") && !changed());
    assert(transfer_upload(upload("/files/Roms/Game%20One/Game%20One.bin", "new disc"))
            == ESP_OK);
    assert(!strcmp(read_file("sdcard/Roms/Game One/Game One.bin"), "new disc") && changed());

    /* A file the CUE names in another folder is kept the same way. */
    r = request("/files/shared/SHARED.BIN");
    assert(transfer_delete(&r) == ESP_OK && r.status == 403);
    r = request("/files/Shared/shared.bin");
    r.destination = "/files/Shared/other.bin";
    assert(transfer_move(&r) == ESP_OK && r.status == 403 && exists("sdcard/Shared/shared.bin"));
    put("sdcard/Shared/free.bin", "x");
    r = request("/files/Shared/free.bin");
    assert(transfer_delete(&r) == ESP_OK && !r.status && !exists("sdcard/Shared/free.bin"));

    /* A folder whose name starts the same is another game. States are
       found when the server starts. */
    assert(mkdir("sdcard/states", 0700) == 0 && mkdir("sdcard/states/ps1", 0700) == 0
            && mkdir("sdcard/states/ps1/Game One", 0700) == 0);
    p4_transfer_stop();
    assert(p4_transfer_start() == ESP_OK && !changed());
    assert(mkdir("sdcard/Roms/Game One 2", 0700) == 0);
    put("sdcard/Roms/Game One 2/a.bin", "x");
    r = request("/files/Roms/Game%20One%202/a.bin");
    assert(transfer_delete(&r) == ESP_OK && !r.status && !changed());
    assert(!exists("sdcard/Roms/Game One 2/a.bin"));

    /* States: every slot of the game; a rename into them counts too. */
    put("sdcard/states/ps1/Game One/Game One.state3", "s");
    r = request("/files/states/ps1/Game%20One/Game%20One.state3");
    assert(transfer_delete(&r) == ESP_OK && !r.status && changed());
    assert(!exists("sdcard/states/ps1/Game One/Game One.state3"));
    p4_transfer_stop();
    assert(p4_transfer_start() == ESP_OK && !changed());
    put("sdcard/s.bin", "s");
    r = request("/files/s.bin");
    r.destination = "/files/states/ps1/Game%20One/Game%20One.state";
    assert(transfer_move(&r) == ESP_OK && !r.status && changed() && !exists("sdcard/s.bin"));
    p4_transfer_stop();
    struct p4_transfer_status status;
    p4_transfer_status(&status);
    assert(status.game_changed && !status.uploads && !status.file[0]);
}

/* A card the file layer has committed twice: primary A (generation 2),
   bak B (1), a stale tmp. */
static uint8_t card_a[PCSX_MCD_BYTES], card_b[PCSX_MCD_BYTES], card_u[PCSX_MCD_BYTES];
/* A checked card without "MC" (a game wrote sector 0): not importable */
static uint8_t card_d[PCSX_MCD_BYTES];
static void card_history(const char *path)
{
    static uint8_t work[PCSX_MCD_BYTES];
    struct pcsx_mcd_files f = {0};
    enum pcsx_mcd_loaded loaded;

    assert(pcsx_mcd_file_load(&f, path, card_u, work, &loaded) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, card_b, work) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, card_a, work) == ESP_OK);
    char tmp[400];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *file = fopen(tmp, "wb");
    assert(file && fwrite(card_b, 1, 100, file) == 100 && fclose(file) == 0);
}

/* What the next boot loads for a card */
static enum pcsx_mcd_loaded card_load(const char *path, uint8_t *card)
{
    static uint8_t work[PCSX_MCD_BYTES];
    struct pcsx_mcd_files f = {0};
    enum pcsx_mcd_loaded loaded;

    assert(pcsx_mcd_file_load(&f, path, card, work, &loaded) == ESP_OK);
    return loaded;
}

static httpd_req_t *card_upload(const char *uri, const uint8_t *data)
{
    static httpd_req_t r;

    r = request(uri);
    r.body = (const char *)data;
    r.content_len = PCSX_MCD_BYTES;
    return &r;
}

/* Memory cards of every game: card names (*.mcd) change only after their
   older versions are gone; names a card keeps for itself (*.mcd.*) do not
   change. The running game's card is also a game file. */
static void test_card_files(void)
{
    static uint8_t loaded[PCSX_MCD_BYTES];
    const char *other = "sdcard/saves/ps1/Other/H.mcd";
    struct p4_transfer_status status;
    httpd_req_t r, *u;

    for (size_t i = 0; i < PCSX_MCD_BYTES; i++)
    {
        card_a[i] = (uint8_t)(i * 3);
        card_b[i] = (uint8_t)(i * 5);
        card_u[i] = (uint8_t)(i * 7 + 1);
    }
    card_a[0] = card_b[0] = card_u[0] = 'M';
    card_a[1] = card_b[1] = card_u[1] = 'C';
    memcpy(card_d, card_a, PCSX_MCD_BYTES);
    card_d[0] = 'D';
    assert(mkdir("sdcard/saves", 0700) == 0 && mkdir("sdcard/saves/ps1", 0700) == 0
            && mkdir("sdcard/saves/ps1/Game One", 0700) == 0
            && mkdir("sdcard/saves/ps1/Other", 0700) == 0);
    card_history(CARD);
    card_history(other);
    put("sdcard/other.mcd", "other");
    p4_transfer_stop();
    assert(p4_transfer_start() == ESP_OK && !changed() && !strcmp(s_game->card, CARD));

    /* Names a card keeps for itself, of any card and in any case */
    u = upload("/files/saves/ps1/Game%20One/Game%20One.mcd.bak", "x");
    assert(transfer_upload(u) == ESP_OK && u->status == 403);
    u = upload("/files/saves/ps1/Other/h.MCD.tmp", "x");
    assert(transfer_upload(u) == ESP_OK && u->status == 403);
    r = request("/files/saves/ps1/other/H.MCD.BAK");
    assert(transfer_delete(&r) == ESP_OK && r.status == 403);
    r = request("/files/saves/ps1/Game%20One/Game%20One.mcd.tmp");
    r.destination = "/files/tmp.mcd";
    assert(transfer_move(&r) == ESP_OK && r.status == 403);
    r = request("/files/other.mcd");
    r.destination = "/files/saves/ps1/Other/H.mcd.old-3";
    assert(transfer_move(&r) == ESP_OK && r.status == 403);
    assert(!changed() && !forgets);
    /* A .mcd outside the save folder, or a name that only starts the same */
    u = upload("/files/saves/ps1/Other/H.mcdx", "x");
    assert(transfer_upload(u) == ESP_OK && u->status == 201 && !forgets);

    /* Another game's card: replaced by an upload; the next load is the new
       card, as an import, not the old bak. */
    assert(transfer_upload(card_upload("/files/saves/ps1/Other/h.mcd", card_u)) == ESP_OK
            && forgets == 1 && !changed());
    assert(card_load(other, loaded) == PCSX_MCD_IMPORTED && !memcmp(loaded, card_u,
            PCSX_MCD_BYTES));
    /* the stale tmp is the one .cut; the old bak is set aside as .old-1 */
    assert(exists("sdcard/saves/ps1/Other/H.mcd.cut") && exists("sdcard/saves/ps1/Other/H.mcd.old-1")
            && !exists("sdcard/saves/ps1/Other/H.mcd.old-2") && !exists("sdcard/saves/ps1/Other/H.mcd.tmp"));
    /* A card file renamed onto a name with older versions but no card */
    const char *gone = "sdcard/saves/ps1/Other/Gone.mcd";
    card_history(gone);
    assert(remove(gone) == 0);
    FILE *file = fopen("sdcard/u.mcd", "wb");
    assert(file && fwrite(card_u, 1, PCSX_MCD_BYTES, file) == PCSX_MCD_BYTES
            && fclose(file) == 0);
    /* The card left only in its bak comes back to the name first: the name
       is in use; once that card is deleted, the rename works. */
    r = request("/files/u.mcd");
    r.destination = "/files/saves/ps1/Other/Gone.mcd";
    assert(transfer_move(&r) == ESP_OK && r.status == 400 && forgets == 2);
    assert(card_load(gone, loaded) == PCSX_MCD_IMPORTED && !memcmp(loaded, card_b,
            PCSX_MCD_BYTES));
    r = request("/files/saves/ps1/Other/Gone.mcd");
    assert(transfer_delete(&r) == ESP_OK && !r.status && forgets == 3 && !exists(gone));
    r = request("/files/u.mcd");
    r.destination = "/files/saves/ps1/Other/Gone.mcd";
    assert(transfer_move(&r) == ESP_OK && !r.status && forgets == 4);
    assert(card_load(gone, loaded) == PCSX_MCD_IMPORTED && !memcmp(loaded, card_u,
            PCSX_MCD_BYTES));

    /* A failed drop of older versions refuses the change: the card loads as
       it was. */
    forget_fails = true;
    u = card_upload("/files/saves/ps1/Game%20One/Game%20One.mcd", card_u);
    assert(transfer_upload(u) == ESP_FAIL && u->status == 500);
    r = request("/files/saves/ps1/Game%20One/Game%20One.mcd");
    assert(transfer_delete(&r) == ESP_OK && r.status == 500 && exists(CARD));
    forget_fails = false;
    assert(card_load(CARD, loaded) == PCSX_MCD_CHECKED && !memcmp(loaded, card_a,
            PCSX_MCD_BYTES));
    /* The running game's card: replaced; a game change */
    assert(transfer_upload(card_upload("/files/saves/ps1/Game%20One/Game%20One.mcd", card_u))
            == ESP_OK);
    p4_transfer_status(&status);
    assert(status.card_changed && status.game_changed);
    assert(card_load(CARD, loaded) == PCSX_MCD_IMPORTED && !memcmp(loaded, card_u,
            PCSX_MCD_BYTES));
    /* Renamed away, then another file renamed onto it */
    r = request("/files/saves/ps1/Game%20One/Game%20One.mcd");
    r.destination = "/files/saved.mcd";
    assert(transfer_move(&r) == ESP_OK && !r.status && !exists(CARD));
    r = request("/files/other.mcd");
    r.destination = "/files/saves/ps1/Game%20One/Game%20One.mcd";
    assert(transfer_move(&r) == ESP_OK && !r.status && !strcmp(read_file(CARD), "other"));
    p4_transfer_stop();
    assert(p4_transfer_start() == ESP_OK);
    p4_transfer_status(&status);
    assert(!status.card_changed);
}

/* Card layouts before a change, and the card a load picks (A, or none):
   0 normal (primary A, bak B); 1 a cut commit (no primary, checked tmp A,
   bak B); 2 primary B with a newer checked tmp A; 3 a checked bak A alone;
   4 an unchecked primary with a checked bak A; 5 no card and no history;
   6-9 as 0-3 with D (no "MC") in place of A: the changes are refused. */
#define CARD_LAYOUTS 10
static void card_layout(const char *path, int layout)
{
    static uint8_t work[PCSX_MCD_BYTES], junk[PCSX_MCD_BYTES];
    struct pcsx_mcd_files f = {0};
    enum pcsx_mcd_loaded loaded;
    char name[400];
    FILE *file;

    const uint8_t *top = layout >= 6 ? card_d : card_a;

    if (layout == 5)
        return;
    if (layout >= 6)
        layout -= 6;
    assert(pcsx_mcd_file_load(&f, path, card_u, work, &loaded) == ESP_OK);
    assert(pcsx_mcd_file_commit(&f, card_b, work) == ESP_OK);
    if (layout == 0)
    {
        assert(pcsx_mcd_file_commit(&f, top, work) == ESP_OK);
        return;
    }
    snprintf(name, sizeof(name), "%s%s", path, layout >= 3 ? ".bak" : ".tmp");
    file = fopen(name, "wb");
    assert(file && fwrite(top, 1, PCSX_MCD_BYTES, file) == PCSX_MCD_BYTES
            && fclose(file) == 0);
    assert(make_marker(path, (struct pcsx_mcd_version){5,
            esp_rom_crc32_le(0, top, PCSX_MCD_BYTES)}));
    if (layout == 1 || layout == 3)
        assert(remove(path) == 0);
    if (layout == 4)
    {
        memset(junk, 0x33, sizeof(junk));
        file = fopen(path, "wb");
        assert(file && fwrite(junk, 1, PCSX_MCD_BYTES, file) == PCSX_MCD_BYTES
                && fclose(file) == 0);
    }
}

enum card_op
{
    OP_UPLOAD,      /* U uploaded over the card */
    OP_DELETE,      /* the card deleted */
    OP_MOVE_AWAY,   /* the card renamed to away.mcd */
    OP_MOVE_ONTO,   /* u.mcd (U) renamed to the card */
    CARD_OPS
};

static httpd_req_t *card_op(enum card_op op)
{
    static httpd_req_t r;
    FILE *file;

    switch (op)
    {
    case OP_UPLOAD:
    {
        httpd_req_t *u = card_upload("/files/saves/ps1/Other/Cut.mcd", card_u);

        transfer_upload(u);
        return u;
    }
    case OP_DELETE:
        r = request("/files/saves/ps1/Other/Cut.mcd");
        assert(transfer_delete(&r) == ESP_OK);
        return &r;
    case OP_MOVE_AWAY:
        r = request("/files/saves/ps1/Other/Cut.mcd");
        r.destination = "/files/away.mcd";
        assert(transfer_move(&r) == ESP_OK);
        return &r;
    default:
        file = fopen("sdcard/u.mcd", "wb");
        assert(file && fwrite(card_u, 1, PCSX_MCD_BYTES, file) == PCSX_MCD_BYTES
                && fclose(file) == 0);
        r = request("/files/u.mcd");
        r.destination = "/files/saves/ps1/Other/Cut.mcd";
        assert(transfer_move(&r) == ESP_OK);
        return &r;
    }
}

/* After a change, cut or failed: the restart's recovery and the card load
   give the card a load picked before (A; none in layout 5) or the change's
   own result (U; no card after a delete or a rename away), never an older
   card. A completed change gives its result. */
static void card_check(int layout, enum card_op op, bool done)
{
    static uint8_t loaded[PCSX_MCD_BYTES];
    const char *path = "sdcard/saves/ps1/Other/Cut.mcd";
    bool old_card = layout != 5;
    const uint8_t *top = layout >= 6 ? card_d : card_a;
    /* A rename onto a card that a load still finds is refused (in use);
       a card without "MC" refuses every change. */
    bool refused = (op == OP_MOVE_ONTO && old_card) || layout >= 6;

    p4_transfer_stop();
    assert(p4_transfer_recover() == ESP_OK);
    enum pcsx_mcd_loaded how = card_load(path, loaded);
    bool is_a = how != PCSX_MCD_FORMATTED && !memcmp(loaded, top, PCSX_MCD_BYTES);
    bool is_u = how != PCSX_MCD_FORMATTED && !memcmp(loaded, card_u, PCSX_MCD_BYTES);
    bool none = how == PCSX_MCD_FORMATTED && !exists(path);
    bool result = op == OP_UPLOAD || op == OP_MOVE_ONTO ? is_u : none;
    bool before = old_card ? is_a : none;

    if (!(before || (result && !refused)) || (done && !(refused ? before : result)))
        fprintf(stderr, "card case: layout %d op %d done %d how %d a %d u %d none %d\n",
                layout, op, done, how, is_a, is_u, none);
    assert(before || (result && !refused));
    if (done)
        assert(refused ? before : result);
    /* The card renamed away keeps its bytes under the new name. */
    if (op == OP_MOVE_AWAY && done && old_card && !refused)
        assert(exists("sdcard/away.mcd"));
}

/* Every card change from every layout: cut after each rename or remove in
   turn, and each one failing alone followed by a retry. */
static void test_card_cuts(void)
{
    unsigned cases = 0;

    no_game = true;
    for (int layout = 0; layout < CARD_LAYOUTS; layout++)
        for (enum card_op op = 0; op < CARD_OPS; op++)
            for (int mode = 0; mode < 2; mode++)
                for (int k = 1;; k++)
                {
                    assert(system("rm -f sdcard/saves/ps1/Other/Cut.mcd* sdcard/away.mcd "
                            "sdcard/u.mcd") == 0);
                    card_layout("sdcard/saves/ps1/Other/Cut.mcd", layout);
                    assert(p4_transfer_start() == ESP_OK);
                    changes = 0;
                    if (mode)
                        fail_one = k;
                    else
                        cut_after = k;
                    httpd_req_t *r = card_op(op);
                    /* No change was cut or failed: the last case */
                    bool last = mode ? changes < (unsigned)k : changes <= (unsigned)k;
                    bool ok = r->status == 0 || r->status == 201;
                    cut_after = fail_one = 0;
                    cases++;
                    if (mode && !last)
                    {
                        /* The same change again, on a reopened server */
                        p4_transfer_stop();
                        assert(p4_transfer_start() == ESP_OK);
                        r = card_op(op);
                        ok = r->status == 0 || r->status == 201;
                    }
                    card_check(layout, op, (mode || last) && (ok || r->status == 400
                            || (layout >= 6 && r->status == 500)));
                    if (last)
                        break;
                }
    /* 10 layouts x 4 changes x 2 ways, most with several steps */
    assert(cases > 10 * 4 * 2 * 2);
    no_game = false;
}

static void test_cut_replace(void)
{
    const char *disc = "sdcard/Roms/Game One/Game One.bin";
    struct p4_transfer_status status;

    /* The new file cannot take the name, and the old one cannot get it back:
       only the backup holds the disc. */
    assert(p4_transfer_start() == ESP_OK);
    rename_fail_to = disc;
    httpd_req_t *u = upload("/files/Roms/Game%20One/Game%20One.bin", "newer");
    assert(transfer_upload(u) == ESP_FAIL && u->status == 500);
    p4_transfer_status(&status);
    assert(status.recovery_pending && !status.game_changed && !exists(disc));
    assert(!strcmp(read_file(TRANSFER_BACKUP), "new disc"));
    /* Changes wait for the recovery. */
    put("sdcard/free.bin", "x");
    httpd_req_t r = request("/files/free.bin");
    assert(transfer_delete(&r) == ESP_OK && r.status == 500 && exists("sdcard/free.bin"));
    /* Still pending after the stop; the server does not start again. */
    p4_transfer_stop();
    p4_transfer_status(&status);
    assert(status.recovery_pending && !exists(disc));
    assert(p4_transfer_start() == ESP_FAIL);
    /* Once renames work, the start undoes it. */
    rename_fail_to = NULL;
    assert(p4_transfer_start() == ESP_OK);
    assert(!strcmp(read_file(disc), "new disc") && !exists(TRANSFER_BACKUP));
    p4_transfer_status(&status);
    assert(!status.recovery_pending);
    /* A stop that undoes it reports nothing pending. */
    s_status.recovery_pending = true;
    assert(p4_transfer_stop() == ESP_OK);
    p4_transfer_status(&status);
    assert(!status.recovery_pending && !status.stop_failed);

    /* A server that does not stop keeps its handle; nothing is undone
       under its handlers; a later stop finishes. */
    assert(p4_transfer_start() == ESP_OK);
    rename_fail_to = disc;
    assert(transfer_upload(upload("/files/Roms/Game%20One/Game%20One.bin", "x")) == ESP_FAIL);
    rename_fail_to = NULL;
    stop_fails = true;
    assert(p4_transfer_stop() == ESP_FAIL && s_server);
    p4_transfer_status(&status);
    assert(status.stop_failed && status.recovery_pending && !exists(disc));
    stop_fails = false;
    assert(p4_transfer_stop() == ESP_OK && !s_server);
    p4_transfer_status(&status);
    assert(!status.stop_failed && !status.recovery_pending);
    assert(!strcmp(read_file(disc), "new disc"));
}

static void test_unknown_game(void)
{
    char line[400];
    httpd_req_t r;

    /* A CUE line too long to read: nothing changes, reading goes on. */
    memset(line, 'x', sizeof(line) - 1);
    line[sizeof(line) - 1] = '\0';
    put("sdcard/Roms/Game One/Game One.cue", line);
    assert(p4_transfer_start() == ESP_OK && !s_game->known);
    put("sdcard/free.bin", "x");
    r = request("/files/free.bin");
    assert(transfer_delete(&r) == ESP_OK && r.status == 403 && exists("sdcard/free.bin"));
    httpd_req_t *u = upload("/files/new.bin", "1");
    assert(transfer_upload(u) == ESP_OK && u->status == 403 && !exists("sdcard/new.bin"));
    r = request("/files/free.bin");
    assert(transfer_download(&r) == ESP_OK && !strcmp(r.out, "x"));
    p4_transfer_stop();
    /* More files elsewhere than are kept */
    FILE *cue = fopen("sdcard/Roms/Game One/Game One.cue", "w");
    assert(cue);
    for (int i = 0; i <= TRANSFER_DISC_FILES; i++)
    {
        snprintf(line, sizeof(line), "sdcard/Shared/%d.bin", i);
        put(line, "x");
        fprintf(cue, "FILE \"%s\" BINARY\n", line);
    }
    fclose(cue);
    assert(p4_transfer_start() == ESP_OK && !s_game->known);
    p4_transfer_stop();
    /* No game: nothing to keep */
    no_game = true;
    assert(p4_transfer_start() == ESP_OK && s_game->known && !s_game->folder[0]);
    r = request("/files/free.bin");
    assert(transfer_delete(&r) == ESP_OK && !r.status && !changed() && !exists("sdcard/free.bin"));
    p4_transfer_stop();
    no_game = false;
}

int main(void)
{
    /* The game: a BIN beside its CUE (by its name only) and one elsewhere */
    assert(mkdir(TRANSFER_ROOT, 0700) == 0 && mkdir("sdcard/Roms", 0700) == 0
            && mkdir("sdcard/Roms/Game One", 0700) == 0 && mkdir("sdcard/Shared", 0700) == 0);
    put("sdcard/Roms/Game One/Game One.cue", "FILE \"Game One.bin\" BINARY\r\n"
            "  TRACK 01 MODE2/2352\r\n    INDEX 01 00:00:00\r\n"
            "FILE sdcard/Shared/shared.bin BINARY\r\n");
    put("sdcard/Roms/Game One/Game One.bin", "disc");
    put("sdcard/Shared/shared.bin", "shared");
    assert(p4_transfer_start() == ESP_OK && starts == 1 && handlers == 6);
    assert(s_game->known && s_game->count == 1 && !s_game->state[0]);
    assert(!strcmp(s_game->folder, "sdcard/Roms/Game One"));
    assert(!strcmp(s_game->files[0], "sdcard/Shared/shared.bin"));
    /* No card folder yet: the card's path as built */
    assert(!strcmp(s_game->card, CARD));
    test_paths();
    test_list_and_download();
    test_upload();
    test_recover();
    test_rename_and_delete();
    test_game_files();
    test_card_files();
    test_cut_replace();
    test_unknown_game();
    assert(stops == 11);
    /* Last: it starts and stops the server once per cut. */
    test_card_cuts();
    printf("PASS\n");
    return 0;
}
