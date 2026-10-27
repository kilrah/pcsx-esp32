/* ff.h for transfer_test.c: drive 0 is the host folder TRANSFER_ROOT. Names
   match without case, and a long name also matches its 8.3 alias: the first
   six letters and "~1", then up to three letters of the extension. */
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

typedef unsigned char BYTE;
typedef enum
{
    FR_OK,
    FR_DISK_ERR,
    FR_NO_FILE = 4,
    FR_NO_PATH = 5
} FRESULT;

#define FF_USE_LFN 1

typedef struct
{
    char fname[256];
    char altname[13];
} FILINFO;

typedef struct
{
    DIR *dir;
} FF_DIR;

/* The alias of a name that is no 8.3 name, or "" */
static inline void ff_alias(const char *name, char *alias)
{
    const char *dot = strrchr(name, '.');
    size_t base = dot ? (size_t)(dot - name) : strlen(name);
    size_t ext = dot ? strlen(dot + 1) : 0;
    size_t n = 0;

    alias[0] = '\0';
    if (base <= 8 && ext <= 3)
        return;
    for (size_t i = 0; i < base && n < 6; i++)
        alias[n++] = (char)toupper((unsigned char)name[i]);
    alias[n++] = '~';
    alias[n++] = '1';
    if (dot)
    {
        alias[n++] = '.';
        for (size_t i = 0; i < ext && i < 3; i++)
            alias[n++] = (char)toupper((unsigned char)dot[1 + i]);
    }
    alias[n] = '\0';
}

/* The host path of "0:/a/b" with each part as stored; false when a part is
   missing (FR_NO_FILE for the last, FR_NO_PATH before it). */
static inline FRESULT ff_resolve(const char *path, char *host, size_t size, FILINFO *info)
{
    char copy[600];
    char *part, *save = NULL;

    if (strncmp(path, "0:", 2))
        return FR_NO_PATH;
    snprintf(copy, sizeof(copy), "%s", path + 2);
    snprintf(host, size, "%s", TRANSFER_ROOT);
    for (part = strtok_r(copy, "/", &save); part; part = strtok_r(NULL, "/", &save))
    {
        DIR *dir = opendir(host);
        struct dirent *entry;
        bool found = false;
        char alias[13];

        while (dir && (entry = readdir(dir)))
        {
            ff_alias(entry->d_name, alias);
            if (!strcasecmp(entry->d_name, part) || (alias[0] && !strcasecmp(alias, part)))
            {
                size_t length = strlen(host);
                snprintf(host + length, size - length, "/%s", entry->d_name);
                if (info)
                {
                    snprintf(info->fname, sizeof(info->fname), "%s", entry->d_name);
                    snprintf(info->altname, sizeof(info->altname), "%s", alias);
                }
                found = true;
                break;
            }
        }
        if (dir)
            closedir(dir);
        if (!found)
            return strtok_r(NULL, "/", &save) ? FR_NO_PATH : FR_NO_FILE;
    }
    return FR_OK;
}

static inline FRESULT f_stat(const char *path, FILINFO *info)
{
    char host[600];

    return ff_resolve(path, host, sizeof(host), info);
}

static inline FRESULT f_opendir(FF_DIR *dir, const char *path)
{
    char host[600];
    FRESULT result = ff_resolve(path, host, sizeof(host), NULL);

    if (result != FR_OK)
        return result;
    dir->dir = opendir(host);
    return dir->dir ? FR_OK : FR_NO_PATH;
}

static inline FRESULT f_readdir(FF_DIR *dir, FILINFO *info)
{
    struct dirent *entry;

    do
        entry = readdir(dir->dir);
    while (entry && (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")));
    info->fname[0] = info->altname[0] = '\0';
    if (entry)
    {
        snprintf(info->fname, sizeof(info->fname), "%s", entry->d_name);
        ff_alias(entry->d_name, info->altname);
    }
    return FR_OK;
}

static inline FRESULT f_closedir(FF_DIR *dir)
{
    closedir(dir->dir);
    return FR_OK;
}
