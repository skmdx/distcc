/* Verified snapshots; shared inputs have a compiler read-only contract.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include <config.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/uio.h>
#include <sys/sendfile.h>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif
#include "file_cache.h"

/* Shards serialize preparation, but share the former 64 * 4 MiB budget.
 * Capacity counts allocated bytes, including filesystem block rounding. */
#define CACHE_SHARDS DCC_FILE_CACHE_SHARDS
static off_t cache_budget(int root)
{
    off_t budget = DCC_FILE_CACHE_MAX;
    const char *env = getenv("DISTCCD_CACHE_MB");
    if (env && *env) {
        char *end = NULL;
        errno = 0;
        unsigned long long mb = strtoull(env, &end, 10);
        if (!errno && end != env && !*end && mb >= 1 &&
            mb <= (unsigned long long)(INT64_MAX >> 20))
            budget = (off_t)(mb << 20);
    }
    struct statvfs vfs;
    if (!fstatvfs(root, &vfs) && vfs.f_blocks > 0 && vfs.f_frsize > 0) {
        unsigned __int128 total = (unsigned __int128)vfs.f_blocks * vfs.f_frsize;
        unsigned __int128 cap = (total * 3) / 4;
        if (cap >= (1U << 20) && (unsigned __int128)budget > cap)
            budget = cap > (unsigned __int128)INT64_MAX ? (off_t)INT64_MAX : (off_t)cap;
    }
    return budget;
}

static void accessed(int fd, const char *key, const struct stat *st)
{
    struct timespec now;
    /* Record use at most once per timestamp second. Keep mtime unchanged:
     * shared inputs can be hardlinked into a running compiler's filesystem. */
    if (!clock_gettime(CLOCK_REALTIME_COARSE, &now) && st->st_atim.tv_sec < now.tv_sec) {
        const struct timespec times[2] = {{.tv_nsec = UTIME_NOW}, {.tv_nsec = UTIME_OMIT}};
        if (key) (void)utimensat(fd, key, times, AT_SYMLINK_NOFOLLOW);
        else (void)futimens(fd, times); /* Recency is best effort, like admission. */
    }
}

static int open_private_directory(int parent, const char *name)
{
    struct stat st;
    int fd;
    fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0 && (fstat(fd, &st) || st.st_uid != geteuid() || (st.st_mode & 07777) != 0700)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

static int private_directory(int parent, const char *name)
{
    if (mkdirat(parent, name, 0700) && errno != EEXIST) return -1;
    return open_private_directory(parent, name);
}

static unsigned long cache_owner_uid(void)
{
    unsigned long uid = (unsigned long)geteuid();
    int fd = open("/proc/self/uid_map", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return uid;
    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return uid;
    buf[n] = '\0';
    for (char *line = buf; *line; ) {
        unsigned long inside, outside, length;
        if (sscanf(line, "%lu %lu %lu", &inside, &outside, &length) == 3 &&
            uid >= inside && uid - inside < length) {
            return outside + (uid - inside);
        }
        char *nl = strchr(line, '\n');
        if (!nl) break;
        line = nl + 1;
    }
    return uid;
}

static int cache_root(const char *tmp)
{
    const char *setting = getenv("DISTCCD_FILE_CACHE");
    char *path = NULL;
    int root;
    if (setting && !*setting) return -1;
    if (!setting) {
        if (!tmp ||
            asprintf(&path, "%s/distcc-cache-%lu", tmp, cache_owner_uid()) < 0)
            return -1;
        setting = path;
    }
    root = private_directory(AT_FDCWD, setting);
    free(path);
    return root;
}

static int write_all(int fd, const void *data, size_t size)
{
    const char *p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

struct dcc_record_cache { int root; off_t max_bytes; int shards[2 * CACHE_SHARDS]; };

struct dcc_record_cache *dcc_file_cache_open(const char *tmp)
{
    int root = cache_root(tmp);
    if (root < 0) return NULL;
    struct dcc_record_cache *cache = malloc(sizeof(*cache));
    if (!cache) { close(root); return NULL; }
    cache->root = root;
    cache->max_bytes = cache_budget(root);
    for (unsigned i = 0; i < 2 * CACHE_SHARDS; ++i) cache->shards[i] = -1;
    return cache;
}

void dcc_file_cache_close(struct dcc_record_cache *cache)
{
    if (!cache) return;
    for (unsigned i = 0; i < 2 * CACHE_SHARDS; ++i)
        if (cache->shards[i] >= 0) close(cache->shards[i]);
    close(cache->root);
    free(cache);
}

static int cache_shard(struct dcc_record_cache *cache, const unsigned char *hash, char key[17], int create)
{
    for (unsigned i = 0; i < DCC_FILE_HASH_SIZE; ++i) sprintf(key + 2*i, "%02x", hash[i]);
    /* Record keys and content digests can be equal. Only the upper shards
     * contain inputs whose digest was verified before publication. */
    if (!cache) return -1;
    char name[3];
    unsigned index = CACHE_SHARDS + hash[0] % CACHE_SHARDS;
    if (cache->shards[index] < 0) {
        snprintf(name, sizeof(name), "%02x", index);
        cache->shards[index] = create ? private_directory(cache->root, name) : open_private_directory(cache->root, name);
    }
    return cache->shards[index];
}

int dcc_file_digest(int fd, off_t size, unsigned char hash[DCC_FILE_HASH_SIZE])
{
    unsigned char buffer[65536];
    XXH3_state_t state;
    XXH64_hash_t value = 0;
    off_t offset = 0;
    if (size < 0) { errno = EINVAL; return -1; }
    int streaming = (uint64_t)size > sizeof(buffer);
    if (streaming) {
        XXH3_INITSTATE(&state);
        XXH3_64bits_reset(&state);
    }
    do {
        size_t length = (uint64_t)(size - offset) > sizeof(buffer) ?
            sizeof(buffer) : (size_t)(size - offset);
        for (size_t used = 0; used < length;) {
            ssize_t n = pread(fd, buffer + used, length - used, offset + used);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { if (!n) errno = EIO; return -1; }
            used += n;
        }
        if (streaming) XXH3_64bits_update(&state, buffer, length);
        else value = XXH3_64bits(buffer, length);
        offset += length;
    } while (offset < size);
    if (streaming) value = XXH3_64bits_digest(&state);
    XXH64_canonical_t canonical;
    XXH64_canonicalFromHash(&canonical, value);
    memcpy(hash, canonical.digest, DCC_FILE_HASH_SIZE);
    return 0;
}

int dcc_copy_snapshot(int from, int to, uint64_t size)
{
    if (!size) return 0;
    struct file_clone_range range = {.src_fd = from, .src_length = size};
    if (!ioctl(to, FICLONERANGE, &range)) return 0;
    off_t offset = 0;
    while ((uint64_t)offset < size) {
        size_t amount = size - offset > (1U << 30) ? 1U << 30 : size - offset;
        ssize_t n = sendfile(to, from, &offset, amount);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (!n) errno = EIO; return -1; }
    }
    return 0;
}

static int snapshot(int from, const char *destination, int shared)
{
    int to = open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, shared ? 0400 : 0600);
    if (to < 0) return 0;
    struct stat st;
    int ok = !fstat(from, &st) && !dcc_copy_snapshot(from, to, st.st_size);
    close(to);
    if (!ok) unlink(destination);
    return ok;
}

static int published(const struct stat *st, uint64_t size)
{
    return S_ISREG(st->st_mode) && (st->st_mode & 07777) == 0400 &&
           st->st_uid == geteuid() && (uint64_t)st->st_size == size;
}

int dcc_file_cache_copy(const char *source, const char *destination, int shared)
{
    if (shared) {
        if (!linkat(AT_FDCWD, source, AT_FDCWD, destination, 0)) return 1;
        if (errno != EXDEV) return 0;
    }
    int from = open(source, O_RDONLY | O_NOFOLLOW | O_CLOEXEC), ok;
    if (from < 0) return 0;
    ok = snapshot(from, destination, shared);
    close(from);
    return ok;
}

int dcc_file_cache_get(struct dcc_record_cache *cache, const unsigned char *hash, uint64_t size,
                       const char *destination, int shared)
{
    char key[17];
    struct stat st;
    int shard = cache_shard(cache, hash, key, 0), from = -1, ok = 0;
    if (shard < 0) return 0;
    if (shared) {
        if (fstatat(shard, key, &st, AT_SYMLINK_NOFOLLOW) || !published(&st, size)) return 0;
        if (!linkat(shard, key, AT_FDCWD, destination, 0)) {
            accessed(shard, key, &st);
            return 1;
        }
        if (errno != EXDEV) return 0;
    }
    from = openat(shard, key, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (from < 0 || fstat(from, &st) || !published(&st, size))
        goto done;
    ok = snapshot(from, destination, shared);
    if (ok) accessed(from, NULL, &st);
done:
    if (from >= 0) close(from);
    return ok;
}

struct entry { char path[20]; off_t size; struct timespec age; };

static int oldest_first(const void *left, const void *right)
{
    const struct timespec *a = &((const struct entry *)left)->age;
    const struct timespec *b = &((const struct entry *)right)->age;
    if (a->tv_sec != b->tv_sec) return (a->tv_sec > b->tv_sec) - (a->tv_sec < b->tv_sec);
    return (a->tv_nsec > b->tv_nsec) - (a->tv_nsec < b->tv_nsec);
}

/* Called only with the root quota locked, on first use or capacity pressure.
 * Publication is atomic; readers need neither the shard nor the quota lock. */
static off_t make_room(int root, off_t size, off_t limit)
{
    struct entry *entries = NULL;
    struct dirent *de;
    struct stat st;
    off_t bytes = 0;
    size_t count = 0, capacity = 0;
    off_t result = -1;
    DIR *dir = NULL;
    for (unsigned index = 0; index < 2 * CACHE_SHARDS; ++index) {
        char name[3];
        snprintf(name, sizeof(name), "%02x", index);
        /* Fresh open descriptions avoid sharing directory offsets after fork. */
        int shard = openat(root, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (shard < 0) { if (errno == ENOENT) continue; goto done; }
        dir = fdopendir(shard);
        if (!dir) { close(shard); goto done; }
        while ((de = readdir(dir))) {
            /* Temporary names exist only inside the quota lock. Preparation
             * uses unnamed inodes, so these are abandoned publications. */
            if (!strncmp(de->d_name, ".tmp-", 5)) {
                if (unlinkat(shard, de->d_name, 0)) goto done;
                continue;
            }
            if (strlen(de->d_name) != 16 || strspn(de->d_name, "0123456789abcdef") != 16)
                continue;
            if (fstatat(shard, de->d_name, &st, AT_SYMLINK_NOFOLLOW)) goto done;
            if (!S_ISREG(st.st_mode)) {
                if (unlinkat(shard, de->d_name, 0)) goto done;
                continue;
            }
            bytes += st.st_blocks * 512;
            /* Live read-only inputs remain shareable even above the budget. */
            if (st.st_nlink > 1) continue;
            if (count == capacity) {
                size_t next = capacity ? capacity * 2 : 64;
                void *grown = realloc(entries, next * sizeof(*entries));
                if (!grown) goto done;
                entries = grown; capacity = next;
            }
            snprintf(entries[count].path, sizeof(entries[count].path), "%s/%.16s", name, de->d_name);
            entries[count].size = st.st_blocks * 512;
            entries[count].age = st.st_atim;
            if (st.st_mtim.tv_sec > st.st_atim.tv_sec ||
                (st.st_mtim.tv_sec == st.st_atim.tv_sec && st.st_mtim.tv_nsec > st.st_atim.tv_nsec))
                entries[count].age = st.st_mtim;
            ++count;
        }
        closedir(dir);
        dir = NULL;
    }
    if (count && bytes + size > limit) {
        /* Reclaim at least one former shard's allowance to amortize scans. */
        off_t reserve = !size ? 0 : size > limit / CACHE_SHARDS ? size : limit / CACHE_SHARDS;
        off_t target = reserve < limit ? limit - reserve : 0;
        qsort(entries, count, sizeof(*entries), oldest_first);
        for (size_t i = 0; i < count && bytes > target; ++i) {
            if (fstatat(root, entries[i].path, &st, AT_SYMLINK_NOFOLLOW)) goto done;
            if (st.st_nlink > 1) continue;
            if (unlinkat(root, entries[i].path, 0)) goto done;
            bytes -= entries[i].size;
        }
    }
    result = bytes;
done:
    if (dir) closedir(dir);
    free(entries);
    return result;
}

/* All publications hold the root lock. Atomic replacement keeps both data
 * and its reservation intact across publisher death; missing quota is rebuilt.
 * Store a fixed-size counter, not a sparse extent subject to RLIMIT_FSIZE. */
static int publish_file(int directory, const char *name, int from)
{
    char source[64];
    const char *temporary = ".tmp-publish";
    snprintf(source, sizeof(source), "/proc/self/fd/%d", from);
    (void)unlinkat(directory, temporary, 0);
    if (linkat(AT_FDCWD, source, directory, temporary, AT_SYMLINK_FOLLOW)) return -1;
    int ret = renameat(directory, temporary, directory, name);
    (void)unlinkat(directory, temporary, 0);
    return ret;
}

static int quota_write(int root, off_t bytes)
{
    int fd = openat(root, ".", O_RDWR | O_TMPFILE | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int ret = write_all(fd, &bytes, sizeof(bytes));
    if (!ret) ret = publish_file(root, ".quota", fd);
    close(fd);
    return ret;
}

static int quota_lock(int root, off_t *bytes)
{
    int fd = openat(root, ".lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB)) { close(fd); return -1; }
    *bytes = -1;
    int counter = openat(root, ".quota", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (counter >= 0) {
        unsigned char data[sizeof(*bytes) + 1];
        if (read(counter, data, sizeof(data)) == sizeof(*bytes)) memcpy(bytes, data, sizeof(*bytes));
        close(counter);
    }
    return fd;
}

static void publish_snapshot(int root, int shard, const char *key, int from, off_t limit)
{
    struct stat st;
    off_t bytes;
    if (fstat(from, &st)) return;
    off_t size = st.st_blocks * 512;
    int quota = quota_lock(root, &bytes);
    if (quota < 0) return;
    if (bytes < 0 || bytes + size > limit) bytes = make_room(root, size, limit);
    if (bytes < 0 || (bytes + size > limit && !st.st_nlink) ||
        quota_write(root, bytes + size)) goto done;
    (void)publish_file(shard, key, from);
done:
    close(quota);
}

void dcc_file_cache_put(struct dcc_record_cache *cache, const unsigned char *hash, const char *path, int shared)
{
    char key[17];
    struct stat st, directory;
    int shard = -1, lock = -1, from = -1, to = -1;
    from = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (from < 0 || fstat(from, &st) || !S_ISREG(st.st_mode) || (!shared && cache && st.st_size > cache->max_bytes))
        goto done;
    shard = cache_shard(cache, hash, key, 1);
    if (shard < 0) goto done;
    lock = openat(shard, ".lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    /* The verified private input already belongs to the job. Cache publication
     * is optional even for shared inputs: blocking here can occupy every TCP
     * worker behind maintenance and prevent other jobs from reading the cache. */
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) goto done;
    to = openat(shard, key, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (to >= 0) {
        struct stat existing;
        int present = !fstat(to, &existing) && published(&existing, st.st_size);
        close(to);
        to = -1;
        if (present) goto done;
    }
    if (fstat(shard, &directory)) goto done;
    if (shared && st.st_dev == directory.st_dev) {
        if (!fchmod(from, 0400)) publish_snapshot(cache->root, shard, key, from, cache->max_bytes);
        goto done;
    }
    if (st.st_size > cache->max_bytes) goto done;
    to = openat(shard, ".", O_RDWR | O_TMPFILE | O_CLOEXEC, 0600);
    if (to < 0) goto done;
    if (!dcc_copy_snapshot(from, to, st.st_size) && !fchmod(to, 0400))
        publish_snapshot(cache->root, shard, key, to, cache->max_bytes);
done:
    if (to >= 0) close(to);
    if (from >= 0) close(from);
    if (lock >= 0) close(lock);
}

void dcc_file_cache_prune(struct dcc_record_cache *cache)
{
    off_t bytes;
    if (!cache) return;
    int root = cache->root, quota;
    quota = quota_lock(root, &bytes);
    /* RETRY cleanup shares the input-I/O workers. Never make retransmission
     * depend on another cache publisher releasing its maintenance lock. The
     * next successful publisher/pruner enforces the idle-cache bound. */
    if (quota >= 0 && (bytes < 0 || bytes > cache->max_bytes)) {
        bytes = make_room(root, 0, cache->max_bytes);
        if (bytes >= 0) (void)quota_write(root, bytes);
    }
    if (quota >= 0) close(quota);
}

struct record_header { uint64_t key_size, size, digest; };
static int record_shard(struct dcc_record_cache *cache, const void *key, size_t length, char name[17])
{
    uint64_t hash = XXH3_64bits(key, length);
    snprintf(name, 17, "%016llx", (unsigned long long)hash);
    unsigned index = (hash >> 56) % CACHE_SHARDS;
    if (!cache) return -1;
    if (cache->shards[index] < 0) {
        char shard[3];
        snprintf(shard, sizeof(shard), "%02x", index);
        cache->shards[index] = private_directory(cache->root, shard);
    }
    return cache->shards[index];
}
static int record_lookup(struct dcc_record_cache *cache, const void *key, size_t key_size,
                          size_t *record_size)
{
    char name[17];
    struct stat st;
    int shard = record_shard(cache, key, key_size, name);
    if (shard < 0) return -1;
    int fd = openat(shard, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)sizeof(struct record_header) || st.st_size > cache->max_bytes) {
        if (fd >= 0) close(fd);
        return -1;
    }
    *record_size = st.st_size;
    accessed(fd, NULL, &st);
    return fd;
}
static int record_contents(const void *record, size_t record_size, const void *key, size_t key_size,
                            const void **data, size_t *size)
{
    const char *storage = record;
    struct record_header header;
    if (record_size < sizeof(header)) return 0;
    memcpy(&header, storage, sizeof(header));
    if (header.key_size != key_size || key_size > record_size - sizeof(header) ||
        header.size != record_size - sizeof(header) - key_size) return 0;
    if (memcmp(storage + sizeof(header), key, key_size) ||
        XXH3_64bits(storage + sizeof(header) + key_size, header.size) != header.digest) return 0;
    *data = storage + sizeof(header) + key_size;
    *size = header.size;
    return 1;
}

static int write_record(int fd, struct record_header *header, const void *key, const void *data)
{
    struct iovec parts[] = {{header, sizeof(*header)}, {(void *)key, header->key_size},
                           {(void *)data, header->size}};
    struct iovec *part = parts;
    int count = 3;
    while (count) {
        ssize_t written = writev(fd, part, count);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return -1;
        size_t consumed = written;
        while (count && consumed >= part->iov_len) {
            consumed -= part->iov_len;
            ++part; --count;
        }
        if (count) { part->iov_base = (char *)part->iov_base + consumed; part->iov_len -= consumed; }
    }
    return 0;
}

static void record_write(struct dcc_record_cache *cache, const void *key, size_t key_size,
                         const void *data, size_t size)
{
    if (!cache) return;
    struct record_header header = {key_size, size, 0};
    if ((off_t)sizeof(header) > cache->max_bytes ||
        key_size > (size_t)cache->max_bytes - sizeof(header) ||
        size > (size_t)cache->max_bytes - sizeof(header) - key_size) return;
    header.digest = XXH3_64bits(data, size);
    char name[17];
    int shard = record_shard(cache, key, key_size, name), lock = -1, fd = -1;
    if (shard < 0) return;
    lock = openat(shard, ".lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) goto done;
    fd = openat(shard, ".", O_WRONLY | O_TMPFILE | O_CLOEXEC, 0600);
    if (fd < 0) goto done;
    if (!write_record(fd, &header, key, data) && !fchmod(fd, 0400))
        publish_snapshot(cache->root, shard, name, fd, cache->max_bytes);
done:
    if (fd >= 0) close(fd);
    if (lock >= 0) close(lock);
}
static int record_claim(struct dcc_record_cache *cache, const void *key, size_t size, int wait)
{
    char name[17];
    int shard = record_shard(cache, key, size, name);
    if (shard < 0) return -1;
    int fd = openat(shard, ".claims", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    /* Locks beyond EOF allocate no storage. Hash collisions only serialize
     * unrelated producers: record_contents still verifies the complete key. */
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET,
        .l_start = (off_t)(XXH3_64bits(key, size) & INT64_MAX), .l_len = 1};
    if (fcntl(fd, wait ? F_OFD_SETLKW : F_OFD_SETLK, &lock)) {
        int error = errno == EACCES ? EAGAIN : errno;
        close(fd); errno = error; return -1;
    }
    return fd;
}
const struct dcc_file_cache_api dcc_file_cache_records = {
    dcc_file_cache_open, dcc_file_cache_close, record_lookup, record_contents, record_write, record_claim
};
