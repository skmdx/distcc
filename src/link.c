/* Route a resolved Clang linker job. Only sysroot jobs need the Python
 * coordinator. A broker execution lease replaces the ordinary local lock. */
#include <config.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "distcc.h"
#include "compile.h"
#include "broker.h"
#include "exitcode.h"
#include "helpers.h"
#include "hosts.h"
#include "job.h"
#include "resource.h"
#include "trace.h"
#include "util.h"
#include "where.h"
#include "workload.h"

static int python_link(char **argv, int plan, int errors)
{
    int n = dcc_argv_len(argv);
    char **cmd = calloc(n + 5, sizeof(*cmd));
    if (!cmd) return EXIT_OUT_OF_MEMORY;
    char helper[PATH_MAX], p[32], e[32];
    int i = 0;
    cmd[i++] = dcc_helper_path("distcc-link", helper);
    if (plan >= 0) {
        if (fcntl(plan, F_SETFD, 0) || fcntl(errors, F_SETFD, 0)) {
            free(cmd);
            return EXIT_IO_ERROR;
        }
        snprintf(p, sizeof(p), "%d", plan);
        snprintf(e, sizeof(e), "%d", errors);
        cmd[i++] = (char *)"--clang-plan"; cmd[i++] = p; cmd[i++] = e;
    }
    memcpy(cmd+i, argv, (n+1)*sizeof(*argv));
    int ret = dcc_compile_local(cmd, NULL, NULL, NULL);
    free(cmd);
    return ret;
}

static int lld(const char *path)
{
    const char *name = dcc_find_basename(path);
    return !strcmp(name, "ld.lld") || (!strncmp(name, "ld.lld-", 7) &&
        name[7] && name[7+strspn(name+7, "0123456789")] == '\0');
}

static int local_lease(int bytes)
{
    struct dcc_work_hint hint = {.kind = DCC_WORK_THINLTO, .bytes = bytes,
        .memory_class = 1 + DCC_JOB_THINLTO * DCC_MEMORY_BUCKETS + dcc_resource_bucket(bytes)};
    return dcc_broker_try_local(&hint, NULL);
}

static int push_remote_arg(char ***list, size_t *count, size_t *cap, const char *value)
{
    if (*count == *cap) {
        size_t next = *cap ? *cap * 2 : 16;
        char **grown = realloc(*list, next * sizeof(*grown));
        if (!grown) return -1;
        *list = grown;
        *cap = next;
    }
    char *flag = NULL;
    if (asprintf(&flag, "--thinlto-remote-compiler-arg=%s", value) < 0) return -1;
    (*list)[(*count)++] = flag;
    return 0;
}

static int collect_dtlto_args(char **driver_argv, char **lld_args, int n,
                              char ***out, size_t *out_count)
{
    char **extra = NULL;
    const char **seen_mllvm = NULL;
    size_t count = 0, cap = 0, seen = 0, seen_cap = 0;
    int cs_gen = 0;
    const char *cs_file = NULL, *sample_file = NULL, *profile_update = NULL;
    for (char **p = driver_argv + 1; p && *p; ++p)
        if (!strncmp(*p, "-fprofile-update=", 17) && (*p)[17]) profile_update = *p;
    for (int j = 1; j < n; ++j) {
        const char *a = lld_args[j], *mllvm = NULL;
        if (!strncmp(a, "-mllvm=", 7)) mllvm = a + 7;
        else if (!strcmp(a, "-mllvm") && j + 1 < n) mllvm = lld_args[++j];
        else if (!strncmp(a, "-plugin-opt=mllvm=", 18)) mllvm = a + 18;
        else if (!strcmp(a, "--lto-cs-profile-generate") || !strcmp(a, "-plugin-opt=cs-profile-generate"))
            cs_gen = 1;
        else if (!strncmp(a, "--lto-cs-profile-file=", 22)) cs_file = a + 22;
        else if (!strcmp(a, "--lto-cs-profile-file") && j + 1 < n) cs_file = lld_args[++j];
        else if (!strncmp(a, "-plugin-opt=cs-profile-path=", 28)) cs_file = a + 28;
        else if (!strncmp(a, "--lto-sample-profile=", 21)) sample_file = a + 21;
        else if (!strcmp(a, "--lto-sample-profile") && j + 1 < n) sample_file = lld_args[++j];
        else if (!strncmp(a, "-plugin-opt=sample-profile=", 27)) sample_file = a + 27;
        if (mllvm && *mllvm) {
            size_t k;
            for (k = 0; k < seen; ++k) if (!strcmp(seen_mllvm[k], mllvm)) break;
            if (k < seen) continue;
            if (seen == seen_cap) {
                size_t next = seen_cap ? seen_cap * 2 : 16;
                const char **grown = realloc(seen_mllvm, next * sizeof(*grown));
                if (!grown) goto fail;
                seen_mllvm = grown; seen_cap = next;
            }
            seen_mllvm[seen++] = mllvm;
            if (push_remote_arg(&extra, &count, &cap, "-mllvm") ||
                push_remote_arg(&extra, &count, &cap, mllvm)) goto fail;
        }
    }
    if (cs_gen) {
        if (push_remote_arg(&extra, &count, &cap, "-fcs-profile-generate")) goto fail;
        if (profile_update && push_remote_arg(&extra, &count, &cap, profile_update)) goto fail;
    } else if (cs_file && *cs_file) {
        char *arg = NULL;
        if (asprintf(&arg, "-fprofile-use=%s", cs_file) < 0) goto fail;
        int rc = push_remote_arg(&extra, &count, &cap, arg);
        free(arg);
        if (rc) goto fail;
    }
    if (sample_file && *sample_file) {
        char *arg = NULL;
        if (asprintf(&arg, "-fprofile-sample-use=%s", sample_file) < 0) goto fail;
        int rc = push_remote_arg(&extra, &count, &cap, arg);
        free(arg);
        if (rc) goto fail;
    }
    free(seen_mllvm);
    *out = extra;
    *out_count = count;
    return 0;
fail:
    free(seen_mllvm);
    for (size_t k = 0; k < count; ++k) free(extra[k]);
    free(extra);
    return -1;
}

static int run_link(char **argv, char **args, int errors, int bytes, int offload, int supplied)
{
    int n = dcc_argv_len(args);
    int lease = bytes > 0 ? local_lease(bytes) : -1;
    int distributed = bytes < 0 || (bytes > 0 && lease < 0);
    int i = 0, lock = -1, ret = EXIT_OUT_OF_MEMORY;
    char *resolved = NULL, *device = NULL, *driver = NULL, *transport = NULL, *compiler = NULL;
    char **extra = NULL, **cmd = NULL;
    size_t extra_count = 0;
    char wrapper[PATH_MAX], path[PATH_MAX];
    struct timespec start, finish;
    uint64_t cpu = 0;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (distributed && !supplied && collect_dtlto_args(argv, args, n, &extra, &extra_count)) goto out;
    cmd = calloc((size_t)n + 8 + extra_count, sizeof(*cmd));
    if (!cmd) goto out;
    cmd[i++] = argv[0];
    cmd[i++] = offload ? dcc_helper_path("distcc-linker-wrapper", wrapper) : args[0];
    if (distributed) {
        if (strchr(argv[0], '/')) resolved = strdup(argv[0]);
        else if (dcc_which(argv[0], &resolved)) { ret = EXIT_IO_ERROR; goto out; }
        if (!resolved) goto out;
        const char *absolute = dcc_abspath(resolved, 0);
        if (offload) {
            if (asprintf(&device, "--device-distributor=%s", dcc_helper_path("distcc-offload-link", path)) < 0 ||
                asprintf(&driver, "--device-compiler-path=%s", absolute) < 0) goto out;
            cmd[i++] = device; cmd[i++] = driver;
        }
        if (!supplied &&
            (asprintf(&transport, "--thinlto-distributor=%s", dcc_helper_path("distcc-thinlto", path)) < 0 ||
             asprintf(&compiler, "--thinlto-remote-compiler=%s", absolute) < 0)) goto out;
    }
    for (int j = 1; j < n; ++j) cmd[i++] = args[j];
    if (transport) {
        cmd[i++] = transport; cmd[i++] = compiler;
        /* LLD DTLTO appends -fpic for PIC/PIE links but omits -fno-pic for
         * static/relocatable links; neutralize Clang's default PIE and distro
         * config before LLD's own options. */
        cmd[i++] = (char *)"--thinlto-remote-compiler-prepend-arg=--no-default-config";
        cmd[i++] = (char *)"--thinlto-remote-compiler-prepend-arg=-fno-pic";
        for (size_t k = 0; k < extra_count; ++k) cmd[i++] = extra[k];
    }
    struct stat st;
    if (fstat(errors, &st)) { ret = EXIT_IO_ERROR; goto out; }
    if ((ret = dcc_pump_readwrite(STDERR_FILENO, errors, st.st_size))) goto out;
    if (lease < 0) {
        if ((ret = dcc_lock_local(&lock))) goto out;
    }
    ret = dcc_clang_local_tool(cmd, 'B', -1, &cpu);
    if (ret && distributed && dcc_getenv_bool("DISTCC_FALLBACK", 1)) {
        rs_log_warning("distributed link failed; retrying locally");
        memcpy(cmd+1, args, (n+1)*sizeof(*args));
        ret = dcc_clang_local_tool(cmd, 'B', -1, &cpu);
    }
out:
    if (lease >= 0) {
        clock_gettime(CLOCK_MONOTONIC, &finish);
        dcc_broker_local_done(lease, finish.tv_sec-start.tv_sec +
                              (finish.tv_nsec-start.tv_nsec)/1e9, cpu, ret);
    }
    if (lock >= 0) dcc_close(lock);
    for (size_t k = 0; k < extra_count; ++k) free(extra[k]);
    free(extra);
    free(resolved); free(device); free(driver); free(transport); free(compiler); free(cmd);
    return ret;
}

int dcc_link_dispatch(char **argv)
{
    if (dcc_argv_search(argv+1, "-###")) return dcc_run_local_command(argv);
    int plan, errors;
    int32_t bytes = -1;
    char **args;
    int ret = dcc_clang_link_prepare(argv, &plan, &errors, &args, &bytes);
    if (ret < 0) return python_link(argv, -1, -1);
    if (ret) goto out;
    if (!args || !args[0]) { ret = dcc_run_local_command(argv); goto out; }
    int offload = !strcmp(dcc_find_basename(args[0]), "clang-linker-wrapper"), supplied = 0;
    const char *linker = offload ? "" : args[0], *sysroot = getenv("DISTCC_LINK_SYSROOT");
    for (char **p = args+1; *p; ++p) {
        if (offload && !strncmp(*p, "--linker-path=", 14)) linker = *p+14;
        if (!strncmp(*p, "--thinlto-distributor=", 22)) supplied = 1;
    }
    if (!lld(linker) || (supplied && !offload)) ret = dcc_run_local_command(argv);
    else if ((offload || dcc_argv_search(args, "-plugin-opt=thinlto") || !sysroot || !*sysroot) && dcc_tcp_job_pool())
        ret = run_link(argv, args, errors, offload ? -1 : bytes, offload, supplied);
    else ret = python_link(argv, plan, errors);
out:
    if (args) dcc_free_argv(args);
    dcc_close(plan); dcc_close(errors);
    return ret;
}
