/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "p4_settings.h"
#include "p4_board.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#ifndef SETTINGS_PATH
#define SETTINGS_PATH "/sdcard/settings.txt"
#endif
#define SETTINGS_TEMP SETTINGS_PATH ".tmp"
#define SETTINGS_BACKUP SETTINGS_PATH ".bak"

static const char *TAG = "p4_nano";

static char *trim(char *text)
{
    while (isspace((unsigned char)*text))
        text++;
    size_t length = strlen(text);
    while (length && isspace((unsigned char)text[length - 1]))
        text[--length] = '\0';
    return text;
}

/* Reads one line; false at the end. A line longer than the buffer is read
   whole and reported as long, since its pieces could read as other keys. */
static bool read_line(FILE *file, char *line, size_t size, bool *long_line)
{
    if (!fgets(line, size, file))
        return false;
    size_t length = strlen(line);
    *long_line = length && line[length - 1] != '\n' && !feof(file);
    return true;
}

bool p4_setting_get(const char *key, char *value, size_t size)
{
    /* Only on a mounted card: some failed mounts leave the path registered. */
    FILE *file = p4_sd_ready() ? fopen(SETTINGS_PATH, "r") : NULL;
    size_t length = strlen(key);
    char line[P4_SETTINGS_LINE_BYTES];
    bool found = false, long_line;

    if (!file)
        return false;
    while (!found && read_line(file, line, sizeof(line), &long_line))
    {
        if (long_line)
        {
            int c;
            while ((c = fgetc(file)) != EOF && c != '\n')
                ;
            continue;
        }
        char *text = trim(line);
        if (!strncmp(text, key, length) && text[length] == '=')
        {
            /* A value cut to fit would read as another value. */
            int written = snprintf(value, size, "%s", trim(text + length + 1));
            found = written >= 0 && (size_t)written < size;
        }
    }
    fclose(file);
    return found;
}

/* The setting a line sets, or -1 */
static int line_setting(const char *text, const struct p4_setting *settings, int count)
{
    for (int i = 0; i < count; i++)
    {
        size_t length = strlen(settings[i].key);
        if (!strncmp(text, settings[i].key, length) && text[length] == '=')
            return i;
    }
    return -1;
}

/* Copies the settings with the keys set; missing keys go last. Other lines
   keep their text and line ending. */
static bool copy(FILE *in, FILE *out, const struct p4_setting *settings, int count)
{
    char line[P4_SETTINGS_LINE_BYTES];
    bool done[P4_SETTINGS_MAX] = {false}, long_line;
    const char *ending = "\n";
    int last = '\n';

    while (in && read_line(in, line, sizeof(line), &long_line))
    {
        size_t read = strlen(line);
        const char *text = line;

        if (long_line)
        {
            int c;
            fputs(line, out);
            last = line[read - 1];
            while ((c = fgetc(in)) != EOF)
            {
                fputc(c, out);
                last = c;
                if (c == '\n')
                    break;
            }
            continue;
        }
        bool crlf = read >= 2 && line[read - 2] == '\r' && line[read - 1] == '\n';
        if (crlf)
            ending = "\r\n";
        while (isspace((unsigned char)*text))
            text++;
        int i = line_setting(text, settings, count);
        if (i < 0)
        {
            fputs(line, out);
            last = read ? line[read - 1] : last;
            continue;
        }
        fprintf(out, "%s=%s%s", settings[i].key, settings[i].value, crlf ? "\r\n"
                : read && line[read - 1] == '\n' ? "\n" : "");
        last = read && line[read - 1] == '\n' ? '\n' : 0;
        done[i] = true;
    }
    for (int i = 0; i < count; i++)
    {
        if (done[i])
            continue;
        if (last != '\n')
            fputs(ending, out);
        fprintf(out, "%s=%s%s", settings[i].key, settings[i].value, ending);
        last = '\n';
    }
    return !ferror(out) && (!in || !ferror(in));
}

bool p4_setting_set(const char *key, const char *value)
{
    const struct p4_setting setting = {key, value};

    return p4_settings_set(&setting, 1);
}

bool p4_settings_set(const struct p4_setting *settings, int count)
{
    if (!p4_sd_ready() || count < 1 || count > P4_SETTINGS_MAX)
        return false;
    FILE *in = fopen(SETTINGS_PATH, "r");
    bool had_file = in != NULL;
    FILE *out = fopen(SETTINGS_TEMP, "w");
    bool valid = out && copy(in, out, settings, count);

    if (in)
        fclose(in);
    if (out && fclose(out) != 0)
        valid = false;
    /* FAT cannot rename over a file: the old one stays as a backup until
       the new one is in place. */
    if (valid && had_file)
    {
        remove(SETTINGS_BACKUP);
        valid = rename(SETTINGS_PATH, SETTINGS_BACKUP) == 0;
    }
    if (valid && rename(SETTINGS_TEMP, SETTINGS_PATH) != 0)
    {
        valid = false;
        if (had_file)
            rename(SETTINGS_BACKUP, SETTINGS_PATH);
    }
    if (valid)
        remove(SETTINGS_BACKUP);
    else
    {
        remove(SETTINGS_TEMP);
        ESP_LOGE(TAG, "Writing " SETTINGS_PATH " failed");
    }
    return valid;
}

void p4_settings_wifi(struct p4_settings_wifi *wifi)
{
    if (!p4_setting_get("wifi_ssid", wifi->ssid, sizeof(wifi->ssid)))
        wifi->ssid[0] = '\0';
    if (!p4_setting_get("wifi_password", wifi->password, sizeof(wifi->password)))
        wifi->password[0] = '\0';
    if (!p4_setting_get("wifi_psk", wifi->psk, sizeof(wifi->psk)) || strlen(wifi->psk) != 64)
        wifi->psk[0] = '\0';
}

bool p4_settings_set_wifi(const struct p4_settings_wifi *wifi)
{
    const struct p4_setting settings[] = {
        {"wifi_ssid", wifi->ssid},
        {"wifi_password", wifi->password},
        {"wifi_psk", wifi->psk},
    };
    bool saved = p4_settings_set(settings, 3);

    if (saved)
        ESP_LOGI(TAG, "Wi-Fi saved: %s", !wifi->ssid[0] ? "none"
                : wifi->psk[0] ? "WPA2 key" : wifi->password[0] ? "password" : "open network");
    return saved;
}
