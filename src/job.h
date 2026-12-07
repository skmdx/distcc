/* Job metadata shared by the local FD IPC and prepared TCP transport.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DCC_JOB_H
#define DCC_JOB_H
#include <stdint.h>
#include <stddef.h>
#define DCC_JOB_METADATA_MAX (16 * 1024 * 1024)
#define DCC_JOB_INPUT_MAX 65536
#define DCC_JOB_RESULT_COUNT 4
/* Fixed GCC execution metadata, not an arbitrary remote environment. Empty
 * values clear the worker setting and retain libc's normal locale precedence. */
#define DCC_GCC_LOCALE_COUNT 5
extern const char *const dcc_gcc_locale_names[DCC_GCC_LOCALE_COUNT];
enum dcc_job_kind { DCC_JOB_COMPILE, DCC_JOB_LINK, DCC_JOB_RUST, DCC_JOB_THINLTO,
                    DCC_JOB_OFFLOAD_LINK, DCC_JOB_FRONTEND, DCC_JOB_GCC_FRONTEND, DCC_JOB_RUST_CGU,
                    DCC_JOB_KIND_COUNT };
enum dcc_job_input_kind { DCC_JOB_FILE, DCC_JOB_SYMLINK, DCC_JOB_EMPTY,
                         DCC_JOB_READONLY };
enum dcc_input_cache { DCC_UNCACHED, DCC_CACHE_LOOKUP };
enum dcc_rust_phase { DCC_RUST_METADATA, DCC_RUST_CODEGEN, DCC_RUST_OPTIMIZED };
struct dcc_rust_command {
    char *compiler, *host, *cpu, *features, *linker, *crate_types;
    unsigned pipeline;
    char **directories, **environment; /* environment entries are NAME=value */
    enum dcc_rust_phase phase;
};
enum dcc_job_artifact { DCC_JOB_STDERR, DCC_JOB_STDOUT, DCC_JOB_OBJECT, DCC_JOB_DEPS };
struct dcc_job_input {
    char *path, *target;
    enum dcc_job_input_kind kind;
    uint64_t plain_size;
    unsigned char digest[8];
    enum dcc_input_cache cached;
    /* Owned local reference, never serialized. Open on demand to bound FD use. */
    int fd;
};
struct dcc_named_output;
struct dcc_job {
    enum dcc_job_kind kind;
    char *cwd;
    char **argv;
    unsigned count;
    struct dcc_job_input *inputs;
    struct dcc_rust_command rust;
    char **llvm_outputs; /* Ordered virtual paths in an LLVM backend job. */
    /* Client-only authorization roots; never accepted from a remote peer. */
    char **fs_roots;
    /* Client-only spellings at a parent step: metadata up to "..", with
     * the remaining components retained for symlink traversal. */
    char **fs_traversals;
    /* Owned stdin snapshot, represented as fd + 1; client-only. */
    int stdin_fd;
    /* Borrowed worker filesystem IPC, represented as fd + 1. */
    int fs_channel;
    /* Borrowed resident compiler IPC, represented as fd + 1; never serialized. */
    int compiler_channel;
    /* Local publication policy, borrowed from the Rust planner. */
    const char *outdir;
    const char *linkdir;
    char **destinations; /* basename, destination pairs, NULL terminated */
    int (*publish_metadata)(void *, struct dcc_named_output *, const char *);
    void *metadata_context;
    int metadata_published;
    /* Optional client-only flag set to 1 while executing on a non-local peer. */
    int *dispatched_remote;
};
static inline int dcc_job_file(const struct dcc_job_input *in)
{
    return in->kind == DCC_JOB_FILE || in->kind == DCC_JOB_READONLY;
}
static inline int dcc_job_frontend(const struct dcc_job *job)
{
    return job->kind == DCC_JOB_FRONTEND || job->kind == DCC_JOB_GCC_FRONTEND;
}
static inline int dcc_job_sealed_primary(const struct dcc_job *job)
{
    return (job->kind == DCC_JOB_COMPILE || job->kind == DCC_JOB_RUST_CGU) &&
           job->count == 1 && job->inputs[0].kind == DCC_JOB_FILE && !job->inputs[0].cached;
}
#define DCC_LLVM_ROOT "/__distcc_lto"
#define DCC_LLVM_OUT DCC_LLVM_ROOT "/results"
static inline int dcc_job_llvm(const struct dcc_job *job)
{
    return job->kind == DCC_JOB_THINLTO || job->kind == DCC_JOB_OFFLOAD_LINK;
}
static inline int dcc_job_tree(const struct dcc_job *job)
{
    return job->kind == DCC_JOB_RUST || dcc_job_llvm(job) || job->kind == DCC_JOB_RUST_CGU;
}
static inline const char *dcc_job_helper(const struct dcc_job *job)
{
    switch (job->kind) {
    case DCC_JOB_RUST: return "distcc-rust";
    case DCC_JOB_RUST_CGU: return "distcc-rust-cgu";
    case DCC_JOB_THINLTO: return "distcc-thinlto";
    case DCC_JOB_OFFLOAD_LINK: return "distcc-offload-link";
    default: return "distcc-link";
    }
}
static inline int dcc_job_shared(const struct dcc_job *job, unsigned index)
{
    return dcc_job_tree(job) || job->inputs[index].kind == DCC_JOB_READONLY;
}
/* Network byte order, including when relayed through the local broker. */
struct dcc_load_report {
    unsigned char stamp[8], headroom[8], reserved[8], estimate[8], job_memory[8];
    unsigned char busy[4], queued[4], preparing[4], returning[4], suspended[4], links[4];
    unsigned char capacity[4], running[4], pressure[4], cpu_scale[4], cpu_state[4], memory_class[4];
};
struct dcc_named_output {
    char *name, *temporary, *destination;
    uint64_t size;
    unsigned mode;
    int fd;
};
struct dcc_job_result {
    struct dcc_load_report load;
    int status, mode;
    uint64_t prepare_ns, queue_ns, execute_ns; /* Server monotonic phase durations. */
    uint64_t cpu_ns; /* Compiler process and reaped descendants; excludes queue/transfer time. */
    unsigned long long peak_bytes; /* Local execution telemetry, not wire data. */
    uint64_t size[DCC_JOB_RESULT_COUNT];
    int fd[DCC_JOB_RESULT_COUNT];
    /* Local unpublished destinations, never part of wire metadata. */
    char *temporary[DCC_JOB_RESULT_COUNT];
    unsigned named_count;
    struct dcc_named_output *named;
};
void dcc_job_free(struct dcc_job *);
struct dcc_job *dcc_job_describe(char **argv, const char *cpp, int cpp_fd);
void dcc_job_result_init(struct dcc_job_result *);
void dcc_job_result_free(struct dcc_job_result *);
/* No file payload is copied into metadata. */
int dcc_job_decode(int fd, size_t offset, struct dcc_job **);
unsigned char *dcc_job_encode_buffer(const struct dcc_job *, size_t *);
int dcc_job_decode_buffer(const void *, size_t, struct dcc_job **);
/* Anonymous storage for data which must outlive its producing process. */
int dcc_job_memfd(const char *name);
int dcc_job_capture_stdin(struct dcc_job *job);
struct dcc_buffer;
/* Server compiler execution consumes an already materialized private tree.
 * Results own open FDs before the worker removes temporary pathnames. */
int dcc_execute_job(struct dcc_job *, const char *root, int cancel_fd, struct dcc_job_result *);
const char *dcc_job_tmp_top(const struct dcc_job *);
int dcc_finish_file_job(struct dcc_job_result *, unsigned output_count);
int dcc_file_transfer(const char *metadata, const char *snapshots, char **outputs, int queued_fd);
int dcc_llvm_worker(const struct dcc_job *, const char *root, int cancel, const char *out,
                    const char *err, struct dcc_job_result *);
struct dcc_work_hint;
int dcc_transfer_prepared(struct dcc_job *, char **files, const char *output, const struct dcc_work_hint *,
                          int queued_fd, struct dcc_job_result *);
struct dcc_hostdef;
int dcc_compile_direct(struct dcc_hostdef *, struct dcc_job *, char **argv, const char *cpp, int cpp_fd, char **auxiliary,
                       const char *output, const char *deps, struct dcc_buffer *err,
                       struct dcc_buffer *out, int *status);
#endif
