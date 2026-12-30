/* SPDX-License-Identifier: MIT */
/* Compiled shaders on disk.
 *
 * A large shader takes seconds to compile on a small core. So programs, and the translations of Metal functions
 * (mf_air_cache_*), are kept in files. The name of a file is a hash of all that its contents depend on: the shader, the
 * options, and MFV9_COMPILER_ID, which build.sh makes from the compiler's libraries and sources.
 *
 * Two directories: MFV9_FILLED comes with the system, filled beforehand, and is only read. The process's own cache directory
 * gets what is missing there. Neither is used if somebody else could have written to it. A file is used if its key, size and
 * checksum are right; it gets its name when it is complete. Another compiler's files are deleted.
 *
 * What is in these files is made from the application's or Apple's shaders.
 *
 * The way through the files is after the V3D back end's shader store in drivers/v3d71/metal/v3d/mfv3d_shader.c,
 * by Cosmo for Pectin and cam396 for Malum (both MIT). */
#include "mfv9_cache.h"

#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MFV9_FILLED "/Library/Application Support/Malum/G77Shaders"
#define MAGIC "MFV9-SC1"
enum { MAX_FILE = 32 << 20, MAX_ALL = 128 << 20, MAX_WAITING = 32 << 20, TMP_AGE = 600 };

struct mf_shader_cache {
    dispatch_queue_t writer;
    pthread_mutex_t lock;
    char *dir;       /* the process's own; NULL: none */
    uint64_t in_dir; /* bytes; the writer's */
    bool looked;     /* the writer has: old files are gone, in_dir is known */
    size_t waiting;
};
struct header {
    char magic[8];
    uint64_t bytes;
    blake3_hash key, sum;
};

static struct mf_shader_cache *cache(struct mf_device *dev) {
    static pthread_mutex_t create = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&create);
    struct mf_shader_cache *c = dev->shader_cache;
    if (!c && (c = calloc(1, sizeof(*c)))) {
        pthread_mutex_init(&c->lock, NULL);
        c->writer =
            dispatch_queue_create("com.malum.g77-shader-store",
                                  dispatch_queue_attr_make_with_qos_class(NULL, QOS_CLASS_UTILITY, 0));
        dev->shader_cache = c;
    }
    pthread_mutex_unlock(&create);
    return c;
}

static void sum_of(const void *data, size_t n, blake3_hash out) {
    struct mesa_blake3 h;
    _mesa_blake3_init(&h);
    _mesa_blake3_update(&h, data, n);
    _mesa_blake3_final(&h, out);
}

void mfv9_cache_key(struct mfv9_cache_key *k, const char *what) {
    _mesa_blake3_init(&k->h);
    mfv9_cache_key_add(k, MFV9_COMPILER_ID, sizeof(MFV9_COMPILER_ID));
    mfv9_cache_key_add(k, what, strlen(what) + 1);
}
void mfv9_cache_key_add(struct mfv9_cache_key *k, const void *data, size_t n) {
    const uint64_t size = n;
    _mesa_blake3_update(&k->h, &size, sizeof(size));
    _mesa_blake3_update(&k->h, data, n);
}

/* DIR/compiler-key */
static void name_of(const char *dir, const blake3_hash key, char *out, size_t n) {
    char hex[BLAKE3_HEX_LEN];
    _mesa_blake3_format(hex, key);
    snprintf(out, n, "%s/%.16s-%s", dir, MFV9_COMPILER_ID, hex);
}

static bool only_from(const struct stat *st, uid_t owner) {
    return st->st_uid == owner && !(st->st_mode & 022);
}

static void *load(const char *dir, uid_t owner, const blake3_hash key, size_t *n) {
    char path[1200];
    struct stat st;
    if (lstat(dir, &st) || !S_ISDIR(st.st_mode) || !only_from(&st, owner)) return NULL;
    name_of(dir, key, path, sizeof(path));
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct header h;
    blake3_hash sum;
    void *data = NULL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && only_from(&st, owner) &&
        read(fd, &h, sizeof(h)) == sizeof(h) && !memcmp(h.magic, MAGIC, 8) &&
        !memcmp(h.key, key, sizeof(h.key)) && h.bytes && h.bytes <= MAX_FILE &&
        (uint64_t)st.st_size == sizeof(h) + h.bytes && (data = malloc(h.bytes))) {
        bool ok = read(fd, data, h.bytes) == (ssize_t)h.bytes;
        if (ok) sum_of(data, h.bytes, sum);
        if (!ok || memcmp(sum, h.sum, sizeof(sum))) {
            free(data);
            data = NULL;
        }
        *n = h.bytes;
    }
    close(fd);
    return data;
}

/* The caller frees it. */
void *mfv9_cache_read(struct mf_device *dev, struct mfv9_cache_key *k, size_t *n) {
    struct mf_shader_cache *c = cache(dev);
    _mesa_blake3_final(&k->h, k->key);
    if (!c) return NULL;
    pthread_mutex_lock(&c->lock);
    char *own = c->dir ? strdup(c->dir) : NULL;
    pthread_mutex_unlock(&c->lock);
    void *data = NULL;
    if (own) {
        data = load(own, geteuid(), k->key, n);
        if (!data) data = load(MFV9_FILLED, 0, k->key, n);
    }
    free(own);
    return data;
}

/* 16 and 64 hexadecimal digits: a name that name_of() makes, perhaps with .PID.tmp behind it. Nothing else is touched. */
static bool our_name(const char *n) {
    static const char hex[] = "0123456789abcdef";
    if (strspn(n, hex) != 16 || n[16] != '-' || strspn(n + 17, hex) != 64) return false;
    n += 81;
    if (!*n) return true;
    const size_t pid = *n == '.' ? strspn(n + 1, "0123456789") : 0;
    return pid && !strcmp(n + 1 + pid, ".tmp");
}

/* On the writer's queue: makes the directory, or deletes what is of no use in it. */
static void look(struct mf_shader_cache *c) {
    c->looked = true;
    (void)mkdir(c->dir, 0700);
    DIR *d = opendir(c->dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        struct stat st;
        if (!our_name(e->d_name)) continue;
        if (fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode)) continue;
        const bool ours = !strncmp(e->d_name, MFV9_COMPILER_ID, 16), tmp = strstr(e->d_name, ".tmp") != NULL;
        if (!ours || (tmp && time(NULL) - st.st_mtimespec.tv_sec > TMP_AGE))
            (void)unlinkat(dirfd(d), e->d_name, 0);
        else
            c->in_dir += (uint64_t)st.st_size;
    }
    if (d) closedir(d);
}

struct job {
    struct mf_shader_cache *c;
    struct header h;
    void *data;
};
static void store(void *arg) {
    struct job *j = arg;
    struct mf_shader_cache *c = j->c;
    if (!c->looked) look(c); /* c->dir does not change once there is work */
    struct stat st;
    if (c->in_dir + j->h.bytes <= MAX_ALL && !lstat(c->dir, &st) && S_ISDIR(st.st_mode) &&
        only_from(&st, geteuid())) {
        char path[1200], tmp[1240];
        name_of(c->dir, j->h.key, path, sizeof(path));
        snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, getpid());
        sum_of(j->data, j->h.bytes, j->h.sum);
        const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            const bool ok = write(fd, &j->h, sizeof(j->h)) == sizeof(j->h) &&
                            write(fd, j->data, j->h.bytes) == (ssize_t)j->h.bytes;
            if (close(fd) || !ok || rename(tmp, path))
                (void)unlink(tmp);
            else
                c->in_dir += sizeof(j->h) + j->h.bytes;
        }
    }
    pthread_mutex_lock(&c->lock);
    c->waiting -= j->h.bytes;
    pthread_mutex_unlock(&c->lock);
    free(j->data);
    free(j);
}

/* After mfv9_cache_read() with the same key. Takes 'data' (malloc). */
void mfv9_cache_write(struct mf_device *dev, const struct mfv9_cache_key *k, void *data, size_t n) {
    struct mf_shader_cache *c = cache(dev);
    struct job *j = c && data && n && n <= MAX_FILE ? calloc(1, sizeof(*j)) : NULL;
    if (j) {
        pthread_mutex_lock(&c->lock);
        const bool take = c->dir && c->waiting + n <= MAX_WAITING;
        if (take) c->waiting += n;
        pthread_mutex_unlock(&c->lock);
        if (take) {
            *j = (struct job){.c = c, .h = {.bytes = n}, .data = data};
            memcpy(j->h.magic, MAGIC, 8);
            memcpy(j->h.key, k->key, sizeof(j->h.key));
            dispatch_async_f(c->writer, j, store); /* a thread that draws does not wait for the disk */
            return;
        }
    }
    free(j);
    free(data);
}

void *mf_air_cache_read(struct mf_device *dev, const uint8_t digest[32], size_t *n) {
    struct mfv9_cache_key k;
    mfv9_cache_key(&k, "translation");
    mfv9_cache_key_add(&k, digest, 32);
    return mfv9_cache_read(dev, &k, n);
}
void mf_air_cache_write(struct mf_device *dev, const uint8_t digest[32], const void *data, size_t n) {
    struct mfv9_cache_key k;
    mfv9_cache_key(&k, "translation");
    mfv9_cache_key_add(&k, digest, 32);
    _mesa_blake3_final(&k.h, k.key);
    void *copy = malloc(n);
    if (copy) memcpy(copy, data, n);
    mfv9_cache_write(dev, &k, copy, n);
}

/* Once per device: the first directory stays. */
bool mf_device_set_shader_cache_dir(struct mf_device *dev, const char *dir) {
    struct mf_shader_cache *c = dir && dir[0] == '/' && strlen(dir) < 1000 ? cache(dev) : NULL;
    if (!c || sizeof(MFV9_COMPILER_ID) < 17) return false;
    pthread_mutex_lock(&c->lock);
    if (!c->dir) c->dir = strdup(dir);
    const bool ok = c->dir && !strcmp(c->dir, dir);
    pthread_mutex_unlock(&c->lock);
    return ok;
}
bool mf_device_use_user_cache(struct mf_device *dev) {
    char path[1000];
    const size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, path, sizeof(path));
    return n > 1 && n <= sizeof(path) &&
           strlcat(path, "/com.malum.MalumG77Metal", sizeof(path)) < sizeof(path) &&
           mf_device_set_shader_cache_dir(dev, path);
}
/* Waits until what was stored so far is on the disk. */
static void nothing(void *ctx) {
    (void)ctx;
}
void mf_shader_cache_flush(struct mf_device *dev) {
    if (dev->shader_cache) dispatch_sync_f(dev->shader_cache->writer, NULL, nothing);
}
void mf_shader_cache_free(struct mf_device *dev) {
    struct mf_shader_cache *c = dev->shader_cache;
    if (!c) return;
    mf_shader_cache_flush(dev);
    dispatch_release(c->writer);
    pthread_mutex_destroy(&c->lock);
    free(c->dir);
    free(c);
    dev->shader_cache = NULL;
}
