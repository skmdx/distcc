#include "rust/sandbox.hh"
#include "rust/probe.h"
#include "rust/runtime.hh"
#include "rust/api.h"
#include <linux/capability.h>
#include <seccomp.h>
#include <sys/syscall.h>
namespace rust {
static bool has_effective_cap(int cap) {
    struct __user_cap_header_struct hdr = {_LINUX_CAPABILITY_VERSION_3, 0};
    struct __user_cap_data_struct data[2] = {};
    if (syscall(SYS_capget, &hdr, data) != 0)
        return false;
    return (data[cap / 32].effective & (1U << (cap % 32))) != 0;
}
static Fd namespace_filter(bool inherit) {
    Fd filter(dcc_job_memfd("rust-probe-filter"));
    auto rules = seccomp_init(SCMP_ACT_ALLOW);
    if (!rules)
        throw std::runtime_error("cannot isolate dependency probe");
    int rc = 0;
    for (auto name : {"socket", "connect", "sendto", "sendmsg", "sendmmsg", "io_uring_setup", "io_setup",
                      "open_by_handle_at", "ptrace", "pidfd_getfd", "mount", "unshare", "setns"}) {
        int nr = seccomp_syscall_resolve_name(name);
        if (nr != __NR_SCMP_ERROR)
            rc |= seccomp_rule_add(rules, SCMP_ACT_ERRNO(EPERM), nr, 0);
    }
    rc |= seccomp_export_bpf(rules, filter.fd);
    seccomp_release(rules);
    if (rc || lseek(filter.fd, 0, SEEK_SET) < 0 || (inherit && fcntl(filter.fd, F_SETFD, 0) < 0))
        throw std::runtime_error("cannot prepare dependency probe filter");
    return filter;
}
void Sandbox::mount(const fs::path &from, const fs::path &to, bool writable) {
    args.insert(args.end(), {writable ? "--bind" : "--ro-bind", from, to});
}
Sandbox::Sandbox(Root policy, const fs::path &tree)
    : filter(namespace_filter(policy != Root::ResidentLLVM)), args{"/usr/bin/bwrap"} {
    // Unsharing the user namespace as root maps only uid 0, which prevents
    // traversing host directories owned by another uid (such as Portage's
    // 0700 workdir during root-run src_install). Keep the host user namespace
    // when privileged and drop all capabilities except DAC access.
    if ((policy == Root::Host || policy == Root::HostWithOutputs) &&
        geteuid() == 0 && has_effective_cap(CAP_SYS_ADMIN)) {
        args.insert(args.end(), {"--unshare-ipc", "--unshare-pid", "--unshare-net",
                                 "--unshare-uts", "--unshare-cgroup-try", "--cap-drop", "ALL"});
        if (has_effective_cap(CAP_DAC_OVERRIDE))
            args.insert(args.end(), {"--cap-add", "CAP_DAC_OVERRIDE"});
        if (has_effective_cap(CAP_DAC_READ_SEARCH))
            args.insert(args.end(), {"--cap-add", "CAP_DAC_READ_SEARCH"});
    } else {
        args.push_back("--unshare-all");
    }
    args.push_back("--die-with-parent");
    if (env("SANDBOX_ON") == "1") {
        // Keep preloads out of namespace setup. bwrap prepares the payload
        // environment before writing uid_map. Host probes inherit Portage's
        // policy at exec; linkers use the namespace's writable output mounts.
        args.insert(args.begin(), {"/usr/bin/env", "-u", "LD_PRELOAD", "SANDBOX_ON=0"});
        if (policy == Root::Host) {
            args.insert(args.end(), {"--setenv", "SANDBOX_ON", "1"});
            if (const char *preload = getenv("LD_PRELOAD"))
                args.insert(args.end(), {"--setenv", "LD_PRELOAD", preload});
        }
    }
    if (policy == Root::Host) {
        mount("/", "/");
        args.insert(args.end(), {"--unsetenv", "CARGO_MAKEFLAGS", "--unsetenv", "MAKEFLAGS"});
    } else if (policy == Root::HostWithOutputs) {
        // bwrap needs a writable namespace root to create the private mountpoints.
        for (const auto &entry : fs::directory_iterator("/")) {
            auto p = entry.path();
            if (p == "/dev" || p == "/proc" || p == "/tmp" || p == DCC_RUST_ROOT)
                continue;
            if (entry.is_symlink())
                args.insert(args.end(), {"--symlink", fs::read_symlink(p), p});
            else
                mount(p, p);
        }
    } else {
        if (policy == Root::Inputs)
            mount(tree, "/", true);
        for (auto p : runtime)
            if (fs::exists(p))
                mount(p, p);
    }
    args.insert(args.end(), {"--proc", "/proc"});
    if (policy == Root::ResidentLLVM) {
        mount("/dev/null", "/dev/null");
        args.insert(args.end(), {"--remount-ro", "/proc", "--cap-drop", "ALL", "--clearenv",
                                  "--seccomp", "4"});
        return;
    }
    args.insert(args.end(), {"--dev", "/dev", "--seccomp", std::to_string(filter.fd)});
    if (policy != Root::Host)
        args.insert(args.end(), {"--tmpfs", "/tmp"});
    if (policy == Root::Inputs || policy == Root::LLVM)
        args.push_back("--clearenv");
}
void Sandbox::command(const Words &argv) {
    args.insert(args.end(), {"--remount-ro", "/", "--"});
    args.insert(args.end(), argv.begin(), argv.end());
}
static bool allocator_preload(const string &entry) {
    string name = fs::path(entry).filename().string();
    for (const char *prefix : {"libjemalloc", "libtcmalloc", "libmimalloc"}) {
        size_t n = strlen(prefix);
        if (name.size() > n && name.compare(0, n, prefix) == 0 &&
            (name[n] == '.' || name[n] == '_' || name[n] == '-'))
            return true;
    }
    return false;
}
static string filtered_preload(const string &preload) {
    string kept;
    size_t i = 0;
    while (i < preload.size()) {
        size_t start = preload.find_first_not_of(" \t:", i);
        if (start == string::npos)
            break;
        size_t end = preload.find_first_of(" \t:", start);
        string entry = preload.substr(start, end == string::npos ? string::npos : end - start);
        i = end == string::npos ? preload.size() : end + 1;
        if (!allocator_preload(entry))
            kept += (kept.empty() ? "" : " ") + entry;
    }
    return kept;
}
int run_probe(const Words &cmd, Env envs, const fs::path &outputs, bool isolate, int out, int err,
              std::vector<int> inherited) {
    // rustc-bin statically embeds its own jemalloc exporting malloc/free.
    // Preloading an external allocator alongside C++ distcc-rust-native.so
    // splits operator new/delete across two allocators and crashes rustc.
    string preload = native_library().string();
    if (string extra = filtered_preload(env("LD_PRELOAD")); !extra.empty())
        preload += " " + extra;
    envs["LD_PRELOAD"] = preload;
    // Portage can trace rustc without forwarding LD_PRELOAD. Install the
    // instrumentation and caller's preload together at the confined exec.
    if (!isolate && env("SANDBOX_ON") != "1")
        return run(cmd, envs, out, err, &inherited);
    Sandbox box(Root::Host);
    box.mount(outputs, outputs, true);
    for (auto &[k,v] : envs) box.args.insert(box.args.end(), {"--setenv", k, v});
    box.command(cmd);
    inherited.push_back(box.filter.fd);
    return run(box.args, {}, out, err, &inherited);
}
string capture_cpu_profile(const fs::path &compiler, const Work &work, CpuProfile mode) {
    auto cmd = compiler_command(compiler);
    cmd.insert(cmd.end(), {"-Ctarget-cpu=native", "--print=cfg"});
    auto probe = [&](const fs::path &dir, const char *capture) {
        Env settings{{"DISTCC_RUST_NATIVE", dir}, {"DISTCC_RUST_NATIVE_CAPTURE", capture}};
        if (mode != CpuProfile::Target)
            settings["RUSTC_BOOTSTRAP"] = ""; // Use rustc's normal target_feature vocabulary.
        Fd out(dcc_job_memfd("rust-native-cfg")), err(dcc_job_memfd("rust-native-diagnostics"));
        int status = run_probe(cmd, settings, work.dir, false, out.fd, err.fd);
        if (status) {
            if (mode != CpuProfile::Target)
                throw Local("cannot determine rustc host instruction set: " + contents(err.fd));
            throw std::runtime_error("native CPU discovery failed (" + std::to_string(status) + "): " +
                                     contents(err.fd));
        }
        return contents(out.fd);
    };
    if (mode == CpuProfile::Target) {
        probe(work.dir, "1");
        if (!fs::is_regular_file(work.dir / "cpu") || !fs::is_regular_file(work.dir / "features"))
            throw std::runtime_error("rustc did not report its native CPU and features");
        return read(work.dir / "cpu") + '\0' + read(work.dir / "features");
    }

    Work profiles(work.dir);
    auto cfg = probe(profiles.dir, "host");
    std::set<string> result;
    for (size_t i = 0; ; ++i) {
        auto dir = profiles.dir / std::to_string(i);
        if (i) {
            if (!fs::exists(dir)) break;
            cfg = probe(dir, "0");
        }
        if (!fs::is_regular_file(dir / "cpu-used") || !fs::is_regular_file(dir / "features-used"))
            throw Local("rustc did not consume the native host profile");
        std::set<string> current;
        const string prefix = "target_feature=\"";
        for (const auto &line : split(cfg, '\n'))
            if (line.size() > prefix.size() + 1 && line.compare(0, prefix.size(), prefix) == 0 &&
                line.back() == '"')
                current.insert(line.substr(prefix.size(), line.size() - prefix.size() - 1));
        if (i == 0 || mode == CpuProfile::HostUnion) {
            result.insert(current.begin(), current.end());
        } else {
            std::set<string> common;
            std::set_intersection(result.begin(), result.end(), current.begin(), current.end(),
                                  std::inserter(common, common.end()));
            result.swap(common);
        }
    }
    string list;
    for (const auto &name : result) list += (list.empty() ? "" : ",") + name;
    return list.empty() ? "-" : list;
}
} // namespace rust
