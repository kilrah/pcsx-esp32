/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* components/p4_shared/p4_settings.c on a host file (SETTINGS_PATH): a new
   file, a changed key with other lines kept, CRLF lines, a last line
   without a line break, long lines, values that do not fit, a failed
   write that keeps the old file, no access without a mounted card, and
   several keys in one write (the Wi-Fi network). */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "p4_settings.c"

static bool card = true;
bool p4_sd_ready(void)
{
    return card;
}

static void put(const char *text)
{
    FILE *file = fopen(SETTINGS_PATH, "wb");

    assert(file && fputs(text, file) >= 0 && fclose(file) == 0);
}

static void expect(const char *text)
{
    static char data[4096];
    FILE *file = fopen(SETTINGS_PATH, "rb");

    assert(file);
    size_t size = fread(data, 1, sizeof(data) - 1, file);
    fclose(file);
    data[size] = '\0';
    if (strcmp(data, text))
    {
        fprintf(stderr, "file:\n%s\nwant:\n%s\n", data, text);
        assert(0);
    }
    assert(access(SETTINGS_TEMP, F_OK) && access(SETTINGS_BACKUP, F_OK));
}

static const char *get(const char *key)
{
    static char value[16];

    return p4_setting_get(key, value, sizeof(value)) ? value : NULL;
}

int main(void)
{
    char long_line[600];

    remove(SETTINGS_PATH);
    assert(!get("volume"));
    assert(p4_setting_set("volume", "-9"));
    expect("volume=-9\n");
    assert(!strcmp(get("volume"), "-9"));
    /* Without a mounted card the file is neither read nor written. */
    card = false;
    assert(!get("volume") && !p4_setting_set("volume", "-3"));
    card = true;
    expect("volume=-9\n");

    /* Other keys, comments and spaces stay; similar keys do not match. */
    put("# speaker\nvolume2=1\n  volume = -3\nother=x\n   volume=-12  \nlast=y\n");
    assert(!strcmp(get("volume"), "-12") && !strcmp(get("volume2"), "1"));
    assert(!get("volum") && !get("last=y"));
    assert(p4_setting_set("volume", "-15"));
    expect("# speaker\nvolume2=1\n  volume = -3\nother=x\nvolume=-15\nlast=y\n");

    /* CRLF files keep CRLF, also for an added key. */
    put("a=1\r\nvolume=0\r\n");
    assert(p4_setting_set("volume", "-3") && p4_setting_set("frame_rate", "game"));
    expect("a=1\r\nvolume=-3\r\nframe_rate=game\r\n");
    assert(!strcmp(get("volume"), "-3") && !strcmp(get("frame_rate"), "game"));

    /* A last line without a line break gets one before an added key. */
    put("a=1");
    assert(p4_setting_set("volume", "-6"));
    expect("a=1\nvolume=-6\n");
    put("volume=-3");
    assert(p4_setting_set("volume", "-6"));
    expect("volume=-6");

    /* A line longer than the buffer is no setting and is copied whole. */
    memset(long_line, 'x', sizeof(long_line));
    memcpy(long_line, "volume=", 7);
    strcpy(long_line + sizeof(long_line) - 3, "\n");
    char text[1024];
    snprintf(text, sizeof(text), "%sb=2\n", long_line);
    put(text);
    assert(!get("volume") && !strcmp(get("b"), "2"));
    assert(p4_setting_set("volume", "-6"));
    snprintf(text, sizeof(text), "%sb=2\nvolume=-6\n", long_line);
    expect(text);

    /* A last line of exactly the buffer size without a line break */
    memset(text, 'y', 255);
    memcpy(text, "other=", 6);
    text[255] = '\0';
    put(text);
    assert(p4_setting_set("volume", "-9") && !strcmp(get("volume"), "-9"));
    char want[sizeof(text) + sizeof("\nvolume=-9\n")];
    snprintf(want, sizeof(want), "%s\nvolume=-9\n", text);
    expect(want);

    /* A value that does not fit is not returned cut. */
    put("volume=-123456789012345678\n");
    assert(!get("volume"));

    /* Several keys in one write: present ones in place, missing ones last */
    put("wifi_password=old\r\nvolume=-3\r\n");
    const struct p4_setting both[] = {{"wifi_ssid", "Home Net"}, {"wifi_password", "pa=ss"}};
    assert(p4_settings_set(both, 2));
    expect("wifi_password=pa=ss\r\nvolume=-3\r\nwifi_ssid=Home Net\r\n");
    put("a=1");
    assert(p4_settings_set(both, 2));
    expect("a=1\nwifi_ssid=Home Net\nwifi_password=pa=ss\n");
    assert(!p4_settings_set(both, 0) && !p4_settings_set(both, P4_SETTINGS_MAX + 1));

    /* The Wi-Fi network: a key must be 64 characters; empty values clear. */
    struct p4_settings_wifi wifi = {"Cafe", "", ""}, read;
    memset(wifi.psk, 'a', 64);
    put("volume=-3\n");
    assert(p4_settings_set_wifi(&wifi));
    expect("volume=-3\nwifi_ssid=Cafe\nwifi_password=\nwifi_psk="
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n");
    p4_settings_wifi(&read);
    assert(!strcmp(read.ssid, "Cafe") && !read.password[0] && !strcmp(read.psk, wifi.psk));
    put("wifi_ssid=Cafe\nwifi_psk=abc\n");
    p4_settings_wifi(&read);
    assert(!strcmp(read.ssid, "Cafe") && !read.password[0] && !read.psk[0]);
    memset(&wifi, 0, sizeof(wifi));
    assert(p4_settings_set_wifi(&wifi));
    expect("wifi_ssid=\nwifi_psk=\nwifi_password=\n");
    p4_settings_wifi(&read);
    assert(!read.ssid[0] && !read.password[0] && !read.psk[0]);

    /* A temporary file that cannot be made keeps the old file. */
    put("volume=-3\n");
    assert(mkdir(SETTINGS_TEMP, 0700) == 0);
    assert(!p4_setting_set("volume", "-6"));
    /* The cleanup may have removed the empty folder already. */
    rmdir(SETTINGS_TEMP);
    expect("volume=-3\n");
    printf("PASS\n");
    return 0;
}
