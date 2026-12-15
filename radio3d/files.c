#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void path_of(char *out, size_t cap, const char *name)
{
    snprintf(out, cap, DATA_DIR "/%s", name);
}

void data_dir_make(void)
{
    mkdir("/sd/data", 0777);
    mkdir(DATA_DIR, 0777);
}

void *file_load(const char *name, size_t *size)
{
    char path[128];
    path_of(path, sizeof(path), name);
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *buf = n > 0 ? malloc((size_t)n + 1) : NULL;
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf) {
        ((char *)buf)[n] = 0;
        if (size)
            *size = (size_t)n;
    }
    return buf;
}

bool file_save(const char *name, const void *data, size_t size)
{
    /* written in place: the launcher's file system has no rename */
    char path[128];
    path_of(path, sizeof(path), name);
    FILE *f = fopen(path, "wb");
    if (!f)
        return false;
    bool ok = fwrite(data, 1, size, f) == size;
    return fclose(f) == 0 && ok;
}

int setting_int(const char *name, int def)
{
    char *s = file_load(name, NULL);
    int v = s ? atoi(s) : def;
    free(s);
    return v;
}

void setting_set_int(const char *name, int value)
{
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "%d\n", value);
    file_save(name, buf, (size_t)n);
}

void setting_str(const char *name, char *out, size_t cap, const char *def)
{
    char *s = file_load(name, NULL);
    const char *v = def;
    if (s) {
        s[strcspn(s, "\r\n")] = 0;
        if (s[0])
            v = s;
    }
    snprintf(out, cap, "%s", v);
    free(s);
}
