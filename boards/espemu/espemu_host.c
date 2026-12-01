/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "pcsx_board.h"
#include "pcsx_profile.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_eth.h"
#include "esp_eth_mac_esp.h"
#include "esp_eth_phy.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_defaults.h"
#include "esp_vfs.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"

#define HOST_PORT 24681
#define FRAME_BYTES (1024 * 512 * 4)

enum host_command
{
    HOST_GAME = 1, HOST_OPEN, HOST_READ, HOST_CLOSE,
    HOST_SEEK, HOST_SIZE, HOST_VIDEO, HOST_INPUT, HOST_PROFILE
};

static int host_socket = -1;
static EventGroupHandle_t network_events;
static uint8_t *frame_buffer;

static bool transfer(void *buffer, size_t size, bool writing)
{
    uint8_t *bytes = buffer;
    while (size)
    {
        int count = writing ? send(host_socket, bytes, size, 0)
                            : recv(host_socket, bytes, size, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
        {
            close(host_socket);
            host_socket = -1;
            errno = EIO;
            return false;
        }
        bytes += count;
        size -= count;
    }
    return true;
}

/* The frontend owns this synchronous, little-endian connection. */
static int request_raw(enum host_command command, uint32_t a, uint32_t b, uint32_t c,
        const void *data, size_t size, void *reply, size_t capacity)
{
    uint32_t header[] = {0x31584350, command, size, a, b, c};
    uint32_t response[2];
    if (host_socket < 0 || !transfer(header, sizeof(header), true)
        || (size && !transfer((void *)data, size, true))
        || !transfer(response, sizeof(response), false))
    {
        errno = EIO;
        return -1;
    }
    if (response[1] > capacity)
    {
        close(host_socket);
        host_socket = -1;
        errno = EIO;
        return -1;
    }
    if (response[1] && !transfer(reply, response[1], false))
        return -1;
    int32_t result = (int32_t)response[0];
    if (result < 0)
    {
        errno = -result;
        return -1;
    }
    if ((command == HOST_READ || command == HOST_GAME)
        && (uint32_t)result != response[1])
    {
        errno = EIO;
        return -1;
    }
    return result;
}

static int request(enum host_command command, uint32_t a, uint32_t b, uint32_t c,
        const void *data, size_t size, void *reply, size_t capacity)
{
    int64_t start = esp_timer_get_time();
    int result = request_raw(command, a, b, c, data, size, reply, capacity);
    uint32_t elapsed = esp_timer_get_time() - start;
    if (command >= HOST_OPEN && command <= HOST_SIZE)
    {
        pcsx_profile_record(PCSX_PROFILE_DISC_RPC, elapsed);
        pcsx_profile_disc(command == HOST_READ ? PCSX_PROFILE_FILE_READ :
                command == HOST_SEEK ? PCSX_PROFILE_FILE_SEEK : PCSX_PROFILE_FILE_OTHER, result);
    }
    else if (command == HOST_VIDEO)
        pcsx_profile_record(PCSX_PROFILE_VIDEO_RPC, elapsed);
    else if (command == HOST_INPUT)
        pcsx_profile_record(PCSX_PROFILE_INPUT_RPC, elapsed);
    return result;
}

static int host_open(void *ctx, const char *path, int flags, int mode)
{
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND)))
    {
        errno = EROFS;
        return -1;
    }
    return request(HOST_OPEN, 0, 0, 0, path, strlen(path), NULL, 0);
}

static ssize_t host_read(void *ctx, int fd, void *data, size_t size)
{
    if (size > 65536)
        size = 65536;
    return request(HOST_READ, fd, size, 0, NULL, 0, data, size);
}

static int host_close(void *ctx, int fd)
{
    return request(HOST_CLOSE, fd, 0, 0, NULL, 0, NULL, 0);
}

static off_t host_seek(void *ctx, int fd, off_t offset, int whence)
{
    return request(HOST_SEEK, fd, offset, whence, NULL, 0, NULL, 0);
}

static int host_fstat(void *ctx, int fd, struct stat *st)
{
    int size = request(HOST_SIZE, fd, 0, 0, NULL, 0, NULL, 0);
    if (size < 0)
        return -1;
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_size = size;
    st->st_blksize = 4096;
    return 0;
}

static int host_stat(void *ctx, const char *path, struct stat *st)
{
    int fd = host_open(ctx, path, O_RDONLY, 0);
    if (fd < 0)
        return -1;
    int result = host_fstat(ctx, fd, st);
    int saved_errno = errno;
    host_close(ctx, fd);
    errno = saved_errno;
    return result;
}

static void got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    const ip_event_got_ip_t *event = data;
    ESP_LOGI("pcsx_host", "Ethernet address: " IPSTR, IP2STR(&event->ip_info.ip));
    xEventGroupSetBits(network_events, BIT0);
}

esp_err_t pcsx_board_connect(char *game_path, size_t capacity)
{
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    esp_netif_config_t netif_config = ESP_NETIF_DEFAULT_ETH();
    phy_config.reset_gpio_num = -1;

    network_events = xEventGroupCreate();
    if (!network_events)
        return ESP_ERR_NO_MEM;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_config, &mac_config);
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_config);
    if (!mac || !phy)
        return ESP_ERR_NO_MEM;
    esp_eth_config_t config = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t ethernet;
    ESP_ERROR_CHECK(esp_eth_driver_install(&config, &ethernet));
    esp_netif_t *netif = esp_netif_new(&netif_config);
    esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(ethernet);
    if (!netif || !glue)
        return ESP_ERR_NO_MEM;
    ESP_ERROR_CHECK(esp_netif_attach(netif, glue));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, got_ip, NULL));
    ESP_ERROR_CHECK(esp_eth_start(ethernet));
    if (!(xEventGroupWaitBits(network_events, BIT0, pdFALSE, pdTRUE,
            pdMS_TO_TICKS(15000)) & BIT0))
        return ESP_ERR_TIMEOUT;

    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(HOST_PORT),
        .sin_addr.s_addr = inet_addr("192.168.4.1"),
    };
    ESP_LOGI("pcsx_host", "Connecting to host port %d", HOST_PORT);
    for (unsigned attempt = 0; attempt < 30; attempt++)
    {
        host_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (host_socket < 0)
            return ESP_FAIL;
        struct timeval timeout = {.tv_sec = 10};
        int enabled = 1;
        setsockopt(host_socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(host_socket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        setsockopt(host_socket, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
        if (connect(host_socket, (const struct sockaddr *)&address, sizeof(address)) == 0)
            break;
        close(host_socket);
        host_socket = -1;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (host_socket < 0)
        return ESP_ERR_TIMEOUT;

    static const esp_vfs_dir_ops_t dir_ops = {.stat_p = host_stat};
    static const esp_vfs_fs_ops_t file_ops = {
        .open_p = host_open,
        .read_p = host_read,
        .close_p = host_close,
        .lseek_p = host_seek,
        .fstat_p = host_fstat,
        .dir = &dir_ops,
    };
    ESP_ERROR_CHECK(esp_vfs_register_fs("/host", &file_ops,
            ESP_VFS_FLAG_CONTEXT_PTR | ESP_VFS_FLAG_STATIC | ESP_VFS_FLAG_READONLY_FS, NULL));
    if (capacity < 2)
        return ESP_ERR_INVALID_ARG;
    int length = request(HOST_GAME, 0, 0, 0, NULL, 0, game_path, capacity - 1);
    if (length <= 0)
        return ESP_FAIL;
    game_path[length] = 0;
    if (strncmp(game_path, "/host/", 6) != 0)
        return ESP_ERR_INVALID_ARG;
    frame_buffer = heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!frame_buffer)
        return ESP_ERR_NO_MEM;
    ESP_LOGI("pcsx_host", "Read-only game mount ready: %s", game_path);
    return ESP_OK;
}

esp_err_t pcsx_board_video(const void *pixels, unsigned width, unsigned height, size_t pitch)
{
    if (!width || !height || width > 1024 || height > 512 || pitch < width * 4)
        return ESP_ERR_INVALID_SIZE;
    int64_t start = esp_timer_get_time();
    for (unsigned y = 0; y < height; y++)
        memcpy(frame_buffer + y * width * 4, (const uint8_t *)pixels + y * pitch, width * 4);
    pcsx_profile_record(PCSX_PROFILE_COPY, esp_timer_get_time() - start);
    return request(HOST_VIDEO, width, height, 1, frame_buffer, width * height * 4,
            NULL, 0) < 0 ? ESP_FAIL : ESP_OK;
}

int pcsx_board_input(void)
{
    return request(HOST_INPUT, 0, 0, 0, NULL, 0, NULL, 0);
}

esp_err_t pcsx_board_profile(const char *json, size_t size)
{
    return request(HOST_PROFILE, 0, 0, 0, json, size, NULL, 0) < 0 ? ESP_FAIL : ESP_OK;
}

bool pcsx_board_frame_output(void)
{
    return false;
}

bool pcsx_board_vram_fill(uint16_t *vram, int x, int y, int w, int h, uint16_t color, int step)
{
    return false;
}

int pcsx_board_frame_acquire(unsigned width, unsigned height, void **pixels, size_t *pitch)
{
    return -1;
}

void pcsx_board_frame_submit(int index, unsigned width, unsigned height, size_t pitch,
        uint32_t frame, unsigned field)
{
}

void pcsx_board_gpu_wait_begin(void)
{
}

void pcsx_board_gpu_wait(uint32_t wait_us, void *gpu_task, bool reset)
{
    (void)wait_us;
    (void)gpu_task;
    (void)reset;
}

void *pcsx_board_frame_task(void)
{
    return NULL;
}

void pcsx_board_prefetch(const void *ram, size_t ram_size, const void *vram, size_t vram_size)
{
}

/* No speaker: sound is dropped. */
bool pcsx_board_audio(void)
{
    return false;
}

bool pcsx_board_audio_on(void)
{
    return false;
}

size_t pcsx_board_audio_write(const int16_t *stereo, size_t frames)
{
    return 0;
}

float pcsx_board_audio_balance(void)
{
    return 0.0f;
}

float pcsx_board_audio_fill(void)
{
    return 0.0f;
}

float pcsx_board_audio_stretch(void)
{
    return 1.0f;
}

void pcsx_board_audio_flush(void)
{
}

bool pcsx_board_audio_stats(struct pcsx_board_audio_stats *stats)
{
    return false;
}

void *pcsx_board_audio_task(void)
{
    return NULL;
}

void pcsx_board_frame_end(void)
{
}

int pcsx_board_frame_rate(unsigned *threshold, uint32_t *changes)
{
    if (threshold)
        *threshold = 0;
    if (changes)
        *changes = 0;
    return PCSX_FRAME_RATE_GAME;
}

bool pcsx_board_stalls(void)
{
    return true;
}

enum pcsx_interlace pcsx_board_interlace(void)
{
    return PCSX_INTERLACE_PROGRESSIVE;
}

bool pcsx_board_prefetch_vram(bool on)
{
    return false;
}

bool pcsx_board_convert_bgr555(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    return false;
}

bool pcsx_board_convert_start(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    return false;
}

bool pcsx_board_convert_write_back(const uint8_t *vram, unsigned offset, unsigned stride, int w,
        int h)
{
    return false;
}

bool pcsx_board_convert_start_clean(uint8_t *dst, size_t pitch, const uint8_t *vram,
        unsigned offset, unsigned stride, int w, int h)
{
    return false;
}

bool pcsx_board_convert_done(void)
{
    return true;
}

bool pcsx_board_convert_finish(uint32_t *dma_us)
{
    if (dma_us)
        *dma_us = 0;
    return false;
}

void pcsx_board_drain_output(void)
{
    fflush(stdout);
}
