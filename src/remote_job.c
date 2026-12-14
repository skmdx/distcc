/* Client job description and prepared TCP exchange.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include <config.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/wait.h>
#include <sys/sendfile.h>
#include <xxhash.h>
#include <arpa/inet.h>
#include "distcc.h"
#include "hosts.h"
#include "broker.h"
#include "broker_protocol.h"
#include "job.h"
#include "tcp_job.h"
#include "file_cache.h"
#include "rust/api.h"
#include "exitcode.h"
#include "trace.h"
#include "workload.h"
#include "resource.h"

struct dcc_job *dcc_job_describe(char **argv, const char *cpp, int cpp_fd)
{
    char *source, *output;
    struct dcc_job *job = calloc(1, sizeof(*job));
    if (!job) return NULL;
    job->kind = DCC_JOB_COMPILE;
    job->cwd = getcwd(NULL, 0);
    if (!job->cwd || dcc_scan_args(argv, &source, &output, &job->argv, 0)) goto failed;
    struct dcc_job_input *in = job->inputs = calloc(1, sizeof(*in));
    if (!in) goto failed;
    job->count = 1;
    in->fd = cpp_fd >= 0 ? fcntl(cpp_fd, F_DUPFD_CLOEXEC, 0) :
                           open(cpp, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat st;
    if (in->fd < 0 || fstat(in->fd, &st) || !S_ISREG(st.st_mode)) goto failed;
    in->plain_size = st.st_size;
    if (dcc_is_preprocessed(source) || dcc_argv_search(argv, "-x")) {
        if (asprintf(&in->path, "/%s", dcc_find_basename(source)) < 0) goto failed;
    } else {
        const char *ext = cpp_fd >= 0 ? dcc_preproc_exten(dcc_find_extension(source)) : strrchr(cpp, '.');
        if (asprintf(&in->path, "/input%s", ext ? ext : ".i") < 0) goto failed;
    }
    return job;
failed:
    dcc_job_free(job);
    return NULL;
}
static int buffer_result(int fd, const struct dcc_job_result *result, unsigned index,
                         struct dcc_buffer *buffer)
{
    size_t done = 0;
    uint64_t size = result->size[index];
    if (size > SIZE_MAX - 1) return EXIT_OUT_OF_MEMORY;
    buffer->data = malloc(size + 1);
    if (!buffer->data) return EXIT_OUT_OF_MEMORY;
    buffer->size = 0;
    while (done < size) {
        ssize_t n = pread(fd, buffer->data + done, size - done, done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { dcc_free_buffer(buffer); return EXIT_IO_ERROR; }
        done += n;
    }
    buffer->data[size] = 0;
    buffer->size = size;
    return 0;
}
/* Complete output is published atomically. A transport failure never replaces
 * a previous object with a prefix, and successful empty outputs still exist. */
static int publish(int *source, struct dcc_job_result *result, unsigned index, const char *path)
{
    if (!path || !strcmp(path, "-") || !strcmp(path, "/dev/null")) return 0;
    if (!result->temporary[index]) {
        if (asprintf(&result->temporary[index], "%s.distcc-XXXXXX", path) < 0) {
            result->temporary[index] = NULL; return EXIT_OUT_OF_MEMORY;
        }
        int destination = mkstemp(result->temporary[index]);
        if (destination < 0) return EXIT_IO_ERROR;
        off_t offset = 0;
        while ((uint64_t)offset < result->size[index]) {
            uint64_t left = result->size[index] - offset;
            ssize_t copied = sendfile(destination, *source, &offset,
                left < DCC_TCP_CHUNK ? left : DCC_TCP_CHUNK);
            if (copied < 0 && errno == EINTR) continue;
            if (copied <= 0) { close(destination); return EXIT_IO_ERROR; }
        }
        close(*source); *source = destination;
    }
    /* The command-line client keeps its inherited mask for its lifetime. */
    static mode_t mask = (mode_t)-1;
    if (mask == (mode_t)-1) {
        mask = umask(0);
        umask(mask);
    }
    if (fchmod(*source, 0666 & ~mask)) return EXIT_IO_ERROR;
    int failed = close(*source);
    *source = -1;
    return failed || rename(result->temporary[index], path) ? EXIT_IO_ERROR : 0;
}
#ifdef __linux__
struct dcc_digest_entry {
    uint64_t sequence, key[7], digest;
};
#define DCC_DIGEST_SLOTS 16384U
#define DCC_DIGEST_BYTES ((size_t)DCC_DIGEST_SLOTS * sizeof(struct dcc_digest_entry))

static pthread_mutex_t digest_table_lock = PTHREAD_MUTEX_INITIALIZER;
static int digest_table_fd = -1;
static struct dcc_digest_entry *digest_table = NULL;
static int digest_table_attempted = 0;

static void digest_key_from_stat(const struct stat *st, uint64_t key[7])
{
    key[0] = (uint64_t)st->st_dev;
    key[1] = (uint64_t)st->st_ino;
    key[2] = (uint64_t)st->st_size;
    key[3] = (uint64_t)st->st_mtim.tv_sec;
    key[4] = (uint64_t)st->st_mtim.tv_nsec;
    key[5] = (uint64_t)st->st_ctim.tv_sec;
    key[6] = (uint64_t)st->st_ctim.tv_nsec;
}

static struct dcc_digest_entry *digest_table_get(int *backing_fd)
{
    struct dcc_digest_entry *t = __atomic_load_n(&digest_table, __ATOMIC_ACQUIRE);
    if (t) { *backing_fd = digest_table_fd; return t; }
    pthread_mutex_lock(&digest_table_lock);
    if (!digest_table && !digest_table_attempted) {
        digest_table_attempted = 1;
        int fd = -1;
        int owner = dcc_broker_worker_get(DCC_RUST_DIGEST_TABLE, &fd);
        if (owner >= 0) {
            int created = dcc_job_memfd("distcc-rust-input-digests");
            if (created >= 0 && !ftruncate(created, (off_t)DCC_DIGEST_BYTES) &&
                !fcntl(created, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)) {
                dcc_broker_worker_put(owner, created);
                fd = created;
            } else {
                if (created >= 0) close(created);
                dcc_broker_release(owner);
            }
        }
        struct stat st;
        if (fd >= 0 && !fstat(fd, &st) && (size_t)st.st_size == DCC_DIGEST_BYTES) {
            void *mapped = mmap(NULL, DCC_DIGEST_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (mapped != MAP_FAILED) {
                digest_table_fd = fd;
                __atomic_store_n(&digest_table, (struct dcc_digest_entry *)mapped, __ATOMIC_RELEASE);
                fd = -1;
            }
        }
        if (fd >= 0) close(fd);
    }
    t = digest_table;
    *backing_fd = digest_table_fd;
    pthread_mutex_unlock(&digest_table_lock);
    return t;
}
#endif

int dcc_broker_file_digest(int fd, const struct stat *st, int verify_fd,
                           unsigned char hash[DCC_FILE_HASH_SIZE])
{
#ifdef __linux__
    int backing = -1;
    struct dcc_digest_entry *table = digest_table_get(&backing);
    uint64_t key[7];
    size_t slot = 0;
    if (table) {
        digest_key_from_stat(st, key);
        slot = XXH3_64bits(key, sizeof(key)) % DCC_DIGEST_SLOTS;
        struct dcc_digest_entry *e = &table[slot];
        uint64_t seq = __atomic_load_n(&e->sequence, __ATOMIC_SEQ_CST);
        if (seq && !(seq & 1)) {
            uint64_t observed[7];
            for (size_t j = 0; j < 7; ++j)
                observed[j] = __atomic_load_n(&e->key[j], __ATOMIC_SEQ_CST);
            uint64_t value = __atomic_load_n(&e->digest, __ATOMIC_SEQ_CST);
            if (!memcmp(observed, key, sizeof(key)) &&
                seq == __atomic_load_n(&e->sequence, __ATOMIC_SEQ_CST)) {
                memcpy(hash, &value, DCC_FILE_HASH_SIZE);
                return 0;
            }
        }
    }
    if (dcc_file_digest(fd, st->st_size, hash)) return -1;
    if (table) {
        if (verify_fd) {
            struct stat after;
            uint64_t after_key[7];
            if (fstat(fd, &after)) return 0;
            digest_key_from_stat(&after, after_key);
            if (memcmp(after_key, key, sizeof(key))) return 0;
        }
        struct flock lock = {
            .l_type = F_WRLCK, .l_whence = SEEK_SET,
            .l_start = (off_t)slot, .l_len = 1,
        };
        if (!fcntl(backing, F_SETLK, &lock)) {
            struct dcc_digest_entry *e = &table[slot];
            uint64_t seq = __atomic_load_n(&e->sequence, __ATOMIC_SEQ_CST) | 1;
            __atomic_store_n(&e->sequence, seq, __ATOMIC_SEQ_CST);
            for (size_t j = 0; j < 7; ++j)
                __atomic_store_n(&e->key[j], key[j], __ATOMIC_SEQ_CST);
            uint64_t value;
            memcpy(&value, hash, DCC_FILE_HASH_SIZE);
            __atomic_store_n(&e->digest, value, __ATOMIC_SEQ_CST);
            __atomic_store_n(&e->sequence, seq + 1, __ATOMIC_SEQ_CST);
            lock.l_type = F_UNLCK;
            (void)fcntl(backing, F_SETLK, &lock);
        }
    }
    return 0;
#else
    (void)verify_fd;
    return dcc_file_digest(fd, st->st_size, hash);
#endif
}

/* Auxiliary files are read by code generation after preprocessing. Hold the
 * opened generation through retries; the receiver verifies the content hash. */
static int auxiliary_inputs(struct dcc_job *job, char **paths)
{
    for (char **p = paths; p && *p; ++p) {
        unsigned i;
        for (i = 0; i < job->count; ++i)
            if (!strcmp(job->inputs[i].path, *p)) break;
        if (i < job->count) continue;
        if (job->count == DCC_JOB_INPUT_MAX) return -1;
        void *allocation = realloc(job->inputs, (job->count + 1) * sizeof(*job->inputs));
        if (!allocation) return -1;
        job->inputs = allocation;
        struct dcc_job_input *in = &job->inputs[job->count++];
        *in = (struct dcc_job_input){ .kind = DCC_JOB_READONLY, .fd = -1 };
        struct stat st;
        in->path = strdup(*p);
        in->fd = open(*p, O_RDONLY | O_CLOEXEC);
        if (!in->path || in->fd < 0 || fstat(in->fd, &st) || !S_ISREG(st.st_mode)) return -1;
        in->plain_size = st.st_size;
        if (dcc_broker_file_digest(in->fd, &st, 1, in->digest)) return -1;
        in->cached = 1;
    }
    return 0;
}
int dcc_compile_direct(struct dcc_hostdef *host, struct dcc_job *prepared, char **argv, const char *cpp, int cpp_fd, char **auxiliary,
                       const char *output, const char *deps, struct dcc_buffer *err,
                       struct dcc_buffer *out, int *status)
{
    struct dcc_job *job = prepared ? prepared : dcc_job_describe(argv, cpp, cpp_fd);
    struct dcc_job_result result;
    int ret = EXIT_IO_ERROR, transport_complete = 0;
    dcc_job_result_init(&result);
    /* Input metadata survives worker selection and retries. Final driver
     * arguments can add dependency targets after selection. */
    if (prepared && !dcc_job_frontend(prepared)) {
        dcc_free_argv(job->argv);
        job->argv = NULL;
        if (dcc_copy_argv(argv, &job->argv, 0)) goto done;
    }
    if (!job || auxiliary_inputs(job, auxiliary)) goto done;
    ret = dcc_tcp_exchange(host, job, NULL, cpp, output, deps, &result);
    if (ret == EXIT_BUSY) dcc_broker_defer(host);
    if (ret) goto done;
    /* COMPLETE ends the network transaction; publication is local work. */
    dcc_broker_return(host, host->broker_fd, &result);
    transport_complete = 1;
    *status = result.status;
    rs_trace("pooled TCP job completed");
    if ((ret = buffer_result(result.fd[DCC_JOB_STDERR], &result, DCC_JOB_STDERR, err)) ||
        (ret = buffer_result(result.fd[DCC_JOB_STDOUT], &result, DCC_JOB_STDOUT, out))) goto done;
    if (!*status) {
        if ((ret = publish(&result.fd[DCC_JOB_OBJECT], &result, DCC_JOB_OBJECT, output))) goto done;
        if (dcc_job_frontend(job))
            ret = publish(&result.fd[DCC_JOB_DEPS], &result, DCC_JOB_DEPS, deps);
    } else if (dcc_argv_search(argv, "-E") && strcmp(output, "-")) {
        struct stat st;
        if (!stat(output, &st) && S_ISREG(st.st_mode)) unlink(output);
    }
done:
    dcc_job_result_free(&result);
    if (!prepared) dcc_job_free(job);
    return transport_complete && ret ? DCC_REMOTE_LOCAL_ERROR : ret;
}

int dcc_finish_file_job(struct dcc_job_result *result, unsigned output_count)
{
    int ret = 0;
    flockfile(stderr);
    for (unsigned i = DCC_JOB_STDERR; i <= DCC_JOB_STDOUT; ++i) {
        struct dcc_buffer buffer = {0};
        if ((ret = buffer_result(result->fd[i], result, i, &buffer))) break;
        ret = dcc_writex(i == DCC_JOB_STDERR ? STDERR_FILENO : STDOUT_FILENO,
                         buffer.data, buffer.size);
        dcc_free_buffer(&buffer);
        if (ret) break;
    }
    funlockfile(stderr);
    if (ret) return ret;
    if (!result->status) {
        if (result->named_count != output_count) return EXIT_PROTOCOL_ERROR;
        for (unsigned i = 0; i < output_count; ++i) {
            struct dcc_named_output *f = result->named + i;
            if (rename(f->temporary, f->destination)) return EXIT_IO_ERROR;
            free(f->temporary);
            f->temporary = NULL;
        }
    }
    return WIFEXITED(result->status) ? WEXITSTATUS(result->status) : 128 + WTERMSIG(result->status);
}

/* Planners own immutable numbered snapshots. Scheduling, caching, compression,
 * cancellation and connection reuse stay on the ordinary path. queued_fd is
 * consumed after enqueueing, or closed on an earlier failure. */
int dcc_file_transfer(const char *metadata, const char *snapshots, char **outputs, int queued_fd)
{
    struct dcc_job *job = NULL;
    struct dcc_job_result result;
    struct dcc_work_hint hint = {0};
    char **files = NULL;
    unsigned output_count = 0;
    int ret = EXIT_IO_ERROR;
    int fd = open(metadata, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    uint32_t estimate[3];
    dcc_job_result_init(&result);
    if (fd < 0) goto done;
    ret = dcc_readx(fd, estimate, sizeof(estimate));
    if (!ret) ret = dcc_job_decode(fd, sizeof(estimate), &job);
    close(fd);
    if (ret || (job->kind != DCC_JOB_THINLTO && job->kind != DCC_JOB_OFFLOAD_LINK) ||
        !job->count) { ret = EXIT_PROTOCOL_ERROR; goto done; }
    hint.kind = job->kind == DCC_JOB_OFFLOAD_LINK ? DCC_WORK_OFFLOAD_LINK : DCC_WORK_THINLTO;
    hint.bytes = dcc_resource_input_bytes(job);
    hint.memory_class = dcc_resource_class(job);
    hint.key = (uint64_t)ntohl(estimate[0]) << 32 | ntohl(estimate[1]);
    uint64_t key = hint.key ? 0 : XXH3_64bits(job->cwd, strlen(job->cwd));
    for (unsigned i = 0; i < job->count; ++i) {
        const struct dcc_job_input *input = &job->inputs[i];
        if (!hint.key) {
            key = XXH3_64bits_withSeed(input->path, strlen(input->path) + 1, key);
            key = XXH3_64bits_withSeed(input->digest, sizeof(input->digest), key);
        }
        const char *extension = strrchr(input->path, '.');
        if (extension && (!strcmp(extension, ".rs") || job->kind == DCC_JOB_OFFLOAD_LINK)) {
            uint64_t room = UINT32_MAX - hint.work_units;
            hint.work_units += input->plain_size < room ? input->plain_size : room;
        }
    }
    if (!hint.key) hint.key = key ? key : 1;
    if (job->kind == DCC_JOB_THINLTO) hint.work_units = ntohl(estimate[2]);
    files = calloc(job->count + 1, sizeof(*files));
    if (!files) { ret = EXIT_OUT_OF_MEMORY; goto done; }
    for (unsigned i = 0; i < job->count; ++i) {
        if (asprintf(&files[i], "%s/%u", snapshots, i) < 0) {
            files[i] = NULL; ret = EXIT_OUT_OF_MEMORY; goto done;
        }
    }
    while (outputs[output_count]) ++output_count;
    if (output_count != dcc_argv_len(job->llvm_outputs)) { ret = EXIT_BAD_ARGUMENTS; goto done; }
    job->destinations = calloc(2 * output_count + 1, sizeof(char *));
    if (!job->destinations) { ret = EXIT_OUT_OF_MEMORY; goto done; }
    for (unsigned i = 0; i < output_count; ++i) {
        char *name;
        if (asprintf(&name, "%u", i) < 0) { ret = EXIT_OUT_OF_MEMORY; goto done; }
        job->destinations[2 * i] = name;
        job->destinations[2 * i + 1] = outputs[i];
    }
    ret = dcc_transfer_prepared(job, files, NULL, &hint, queued_fd, &result);
    queued_fd = -1;
    if (!ret) ret = dcc_finish_file_job(&result, output_count);
done:
    if (queued_fd >= 0) close(queued_fd);
    dcc_job_result_free(&result);
    if (files) { for (unsigned i = 0; job && i < job->count; ++i) free(files[i]); free(files); }
    if (job && job->destinations) {
        for (unsigned i = 0; i < output_count; ++i) free(job->destinations[2 * i]);
        free(job->destinations);
    }
    dcc_job_free(job);
    return ret < 0 ? EXIT_PROTOCOL_ERROR : ret;
}

int dcc_transfer_prepared(struct dcc_job *job, char **files, const char *output,
                          const struct dcc_work_hint *hint, int queued_fd, struct dcc_job_result *result)
{
    unsigned failures = 0;
    struct dcc_hostdef *host = NULL;
    int lease = -1, ret;
    for (;;) {
        if (dcc_thread_cancelled()) { ret = EXIT_IO_ERROR; goto done; }
        if ((ret = dcc_broker_acquire(&host, &lease, 1, failures ? CLIENT_FRESH : 0, hint, &queued_fd))) goto done;
        if (!host->tcp_jobs) { ret = EXIT_PROTOCOL_ERROR; goto done; }
        if (job->dispatched_remote) {
            int is_remote = host->mode != DCC_MODE_LOCAL;
            if (is_remote && host->broker_fd >= 0) {
                struct sockaddr_storage peer_sa, self_sa;
                socklen_t plen = sizeof(peer_sa), slen = sizeof(self_sa);
                if (!getpeername(host->broker_fd, (struct sockaddr *)&peer_sa, &plen)) {
                    if (peer_sa.ss_family == AF_UNIX) is_remote = 0;
                    else if (!getsockname(host->broker_fd, (struct sockaddr *)&self_sa, &slen) &&
                             peer_sa.ss_family == self_sa.ss_family) {
                        if (peer_sa.ss_family == AF_INET &&
                            ((struct sockaddr_in *)&peer_sa)->sin_addr.s_addr ==
                            ((struct sockaddr_in *)&self_sa)->sin_addr.s_addr) is_remote = 0;
                        else if (peer_sa.ss_family == AF_INET6 &&
                                 !memcmp(&((struct sockaddr_in6 *)&peer_sa)->sin6_addr,
                                         &((struct sockaddr_in6 *)&self_sa)->sin6_addr,
                                         sizeof(struct in6_addr))) is_remote = 0;
                    }
                }
            }
            __atomic_store_n(job->dispatched_remote, is_remote, __ATOMIC_RELEASE);
        }
        dcc_broker_cpp_done(host);
        ret = dcc_tcp_exchange(host, job, files, NULL, output, NULL, result);
        if (job->dispatched_remote) __atomic_store_n(job->dispatched_remote, 0, __ATOMIC_RELEASE);
        if (!ret) break;
        if (dcc_thread_cancelled()) goto done;
        if (job->metadata_published) { dcc_broker_failed(host); goto done; }
        /* A pooled connection can close between acquisition and BEGIN. Job
         * inputs are immutable and no result has been published: retry on a
         * genuinely fresh connection (CLIENT_FRESH), including when local
         * fallback is off. */
        if (ret == EXIT_BUSY) dcc_broker_defer(host);
        else {
            dcc_broker_failed(host);
            if (failures++ >= 2 || ret != EXIT_IO_ERROR) goto done;
            rs_log_warning("retrying file job on a fresh connection");
        }
        dcc_job_result_free(result);
        dcc_job_result_init(result);
        dcc_free_hostdef(host); host = NULL;
        if (lease >= 0) dcc_broker_release(lease);
        lease = -1;
    }
    dcc_broker_return(host, host->broker_fd, result);
    if (!result->status && getenv("DISTCC_VERBOSE") && !strcmp(getenv("DISTCC_VERBOSE"), "1"))
        fprintf(stderr, "%s: compiled on %s\n",
                dcc_job_helper(job), host->hostname);
done:
    if (queued_fd >= 0) close(queued_fd);
    if (host) dcc_free_hostdef(host);
    if (lease >= 0) dcc_broker_release(lease);
    return ret < 0 ? EXIT_PROTOCOL_ERROR : ret;
}
