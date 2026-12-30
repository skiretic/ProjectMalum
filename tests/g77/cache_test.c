/* SPDX-License-Identifier: MIT */
/* The files of the shader cache (mfv9_cache.c): what was stored comes back, and nothing that is damaged or not ours does. */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mfv9_cache.h"

static int bad;
static void expect(bool ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    bad += !ok;
}
static char dir[256];
static const char *at(const char *name) {
    static char p[4][600];
    static int i;
    i = (i + 1) & 3;
    snprintf(p[i], sizeof(p[i]), "%s/%s", dir, name);
    return p[i];
}
static void put(const char *name, const void *data, size_t n) {
    const int fd = open(at(name), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write(fd, data, n) != (ssize_t)n) abort();
    close(fd);
}
static void open_cache(struct mf_device *d) {
    memset(d, 0, sizeof(*d));
    if (!mf_device_set_shader_cache_dir(d, dir)) abort();
}
static bool finds(uint32_t id, const char *want) {
    struct mf_device d;
    open_cache(&d);
    struct mfv9_cache_key k;
    mfv9_cache_key(&k, "test");
    mfv9_cache_key_add(&k, &id, sizeof(id));
    size_t n = 0;
    char *got = mfv9_cache_read(&d, &k, &n);
    const bool same = got && n == strlen(want) + 1 && !strcmp(got, want);
    free(got);
    mf_shader_cache_free(&d);
    return same;
}
static void store(uint32_t id, const char *text) {
    struct mf_device d;
    open_cache(&d);
    struct mfv9_cache_key k;
    mfv9_cache_key(&k, "test");
    mfv9_cache_key_add(&k, &id, sizeof(id));
    size_t n;
    free(mfv9_cache_read(&d, &k, &n));
    mfv9_cache_write(&d, &k, strdup(text), strlen(text) + 1);
    mf_shader_cache_free(&d); /* waits for the writer */
}

int main(void) {
    snprintf(dir, sizeof(dir), "%s", "/private/tmp/g77-cache-XXXXXX");
    if (!mkdtemp(dir)) return 1;
    static const char text[] = "a program";
    /* what is there before the first file is stored */
    char old[] = "0123456789abcdef-0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    put(old, "x", 1);
    put("somebody's file", "x", 1);
    put("0123456789abcdef-short", "x", 1);
    expect(!finds(1, text), "nothing is found in a new directory");
    expect(!access(at(old), F_OK), "reading deletes nothing");
    store(1, text);
    expect(finds(1, text), "what was stored is found by another process's cache");
    expect(!finds(2, text), "another key finds nothing");
    expect(access(at(old), F_OK) != 0, "another compiler's program is gone");
    expect(!access(at("somebody's file"), F_OK) && !access(at("0123456789abcdef-short"), F_OK), "other files stay");

    char name[256] = "";
    DIR *h = opendir(dir);
    for (struct dirent *e; (e = readdir(h));)
        if (strlen(e->d_name) == 81) snprintf(name, sizeof(name), "%s", e->d_name);
    closedir(h);
    uint8_t file[4096], copy[4096];
    int fd = open(at(name), O_RDONLY);
    const ssize_t size = read(fd, file, sizeof(file));
    close(fd);
    int taken = 0;
    for (ssize_t i = 0; i < size; i++) {
        memcpy(copy, file, size);
        copy[i] ^= 0x10;
        put(name, copy, size);
        taken += finds(1, text);
    }
    expect(size > 0 && !taken, "a file with any one byte changed is not used");
    for (ssize_t i = taken = 0; i < size; i++) {
        put(name, file, i);
        taken += finds(1, text);
    }
    expect(!taken, "a file cut off anywhere is not used");
    memcpy(copy, file, size);
    copy[size] = 0;
    put(name, copy, size + 1);
    expect(!finds(1, text), "a file with more at its end is not used");
    store(1, text);
    expect(finds(1, text), "it is replaced by a good one");
    chmod(at(name), 0622);
    expect(!finds(1, text), "a file that others can write is not used");
    chmod(at(name), 0600);
    chmod(dir, 0777);
    expect(!finds(1, text), "nor is a directory that others can write");
    chmod(dir, 0700);
    rename(at(name), at("real"));
    symlink("real", at(name));
    expect(!finds(1, text), "nor is a link");
    unlink(at(name));
    rename(at("real"), at(name));
    expect(finds(1, text), "and the same file is, once all is right again");

    static const char *const mine[] = {"somebody's file", "0123456789abcdef-short"};
    unlink(at(name));
    for (int i = 0; i < 2; i++)
        unlink(at(mine[i]));
    expect(!rmdir(dir), "no other file is left");
    printf("%s\n", bad ? "FAILED" : "PASS");
    return bad != 0;
}
