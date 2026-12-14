/* Automatic, validated three-tier Clang PCH reuse for local and remote frontends.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "../env.h"
#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>
#include <clang/Basic/FileManager.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/Visibility.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Frontend/Utils.h>
#include <clang/Lex/HeaderSearch.h>
#include <clang/Lex/HeaderSearchOptions.h>
#include <clang/Lex/Lexer.h>
#include <clang/Lex/PPCallbacks.h>
#include <clang/Lex/Preprocessor.h>
#include <clang/Lex/PreprocessorOptions.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/Support/raw_ostream.h>
#include <xxhash.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dcc_pch {

inline constexpr uint32_t kObsMagic = 0x4F435044u;   // "DPCO"
inline constexpr uint32_t kMetaMagic = 0x4D435044u;  // "DPCM"
inline constexpr uint32_t kFormatVersion = 9u;
inline constexpr uint32_t kMinBaseSavedMs = 150u;
inline constexpr uint32_t kMinDirSavedMs = 150u;
inline constexpr uint32_t kMinChainedDirSavedMs = 600u;
inline constexpr uint32_t kMaxObsSamples = 8u;
inline constexpr uint32_t kMaxRefines = 2u;
inline constexpr uint32_t kBaseRefineMisses = 3u;
inline constexpr uint32_t kDirRefineMisses = 2u;
inline constexpr uint64_t kDefaultCacheMb = 2048u;
inline constexpr size_t kMaxRootHeaders = 256u;
inline constexpr size_t kMaxMetaFiles = 16384u;

inline bool enabled() { return dcc_getenv_bool("DISTCC_CLANG_PCH", 1); }
inline bool verbose() { return dcc_getenv_bool("DISTCC_PCH_VERBOSE", 0); }

inline uint32_t min_saved_ms(uint32_t fallback) {
    if (const char *env = getenv("DISTCC_PCH_MIN_MS"); env && *env) {
        char *end = nullptr;
        errno = 0;
        unsigned long v = strtoul(env, &end, 10);
        if (!errno && end != env && !*end) return (uint32_t)std::min<unsigned long>(v, 600000UL);
    }
    return fallback;
}

inline uint64_t hash_str(llvm::StringRef s) { return XXH3_64bits(s.data(), s.size()); }

inline int64_t timepoint_ns(llvm::sys::TimePoint<> tp) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
}

inline uint64_t now_us() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
}

inline bool is_ident_start(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '$';
}
inline bool is_ident_cont(char c) { return is_ident_start(c) || (c >= '0' && c <= '9'); }

inline void collect_identifiers(llvm::StringRef expr, std::vector<uint64_t> &out) {
    for (size_t i = 0, n = expr.size(); i < n; ) {
        if (i + 1 < n && expr[i] == '/' && expr[i + 1] == '/') {
            while (i < n && expr[i] != '\n') ++i;
        } else if (i + 1 < n && expr[i] == '/' && expr[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(expr[i] == '*' && expr[i + 1] == '/')) ++i;
            i = i + 1 < n ? i + 2 : n;
        } else if (expr[i] == '"' || expr[i] == '\'') {
            char q = expr[i++];
            while (i < n && expr[i] != q) { if (expr[i] == '\\') ++i; ++i; }
            if (i < n) ++i;
        } else if (is_ident_start(expr[i])) {
            size_t start = i++;
            while (i < n && is_ident_cont(expr[i])) ++i;
            llvm::StringRef id = expr.slice(start, i);
            if (id != "defined" && id != "true" && id != "false" &&
                id != "and" && id != "or" && id != "not")
                out.push_back(hash_str(id));
        } else {
            ++i;
        }
    }
}

inline uint64_t hash_macro_body(llvm::StringRef raw) {
    std::string norm;
    norm.reserve(raw.size());
    bool space = false;
    for (size_t i = 0, n = raw.size(); i < n; ) {
        if (i + 1 < n && raw[i] == '/' && raw[i + 1] == '/') break;
        if (i + 1 < n && raw[i] == '/' && raw[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(raw[i] == '*' && raw[i + 1] == '/')) ++i;
            i = i + 1 < n ? i + 2 : n;
            space = !norm.empty();
            continue;
        }
        char c = raw[i++];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { space = !norm.empty(); continue; }
        if (space) { norm.push_back(' '); space = false; }
        norm.push_back(c);
    }
    return hash_str(norm);
}

inline uint8_t clang_vis_to_u8(clang::Visibility v) {
    if (v == clang::DefaultVisibility) return 0;
    if (v == clang::HiddenVisibility) return 1;
    if (v == clang::ProtectedVisibility) return 2;
    return 3;
}

inline uint8_t parse_vis_push_mode(llvm::StringRef rest) {
    rest = rest.ltrim(" \t");
    if (!rest.consume_front("(")) return 3;
    size_t c = rest.find(')');
    if (c == llvm::StringRef::npos) return 3;
    llvm::StringRef m = rest.take_front(c).trim(" \t");
    if (m == "default") return 0;
    if (m == "hidden") return 1;
    if (m == "protected") return 2;
    return 3;
}

// A pragma gives extern declarations explicit visibility even when its value
// matches the language default. Keep that distinction in observations and metadata.
constexpr uint8_t kPragmaVisibility = 4;

inline const char *visibility_name(uint8_t mode) {
    switch (mode & ~kPragmaVisibility) {
    case 0: return "default";
    case 1: return "hidden";
    case 2: return "protected";
    default: return nullptr;
    }
}

// Parse `#pragma GCC visibility push(mode)|pop` from a Clang PragmaDirective location.
inline int parse_gcc_visibility_pragma(const clang::SourceManager &sm,
                                       clang::SourceLocation loc, uint8_t &mode_out) {
    bool inv = false;
    const char *p = sm.getCharacterData(sm.getSpellingLoc(loc), &inv);
    if (inv || !p) return 0;
    const char *nl = strchr(p, '\n');
    llvm::StringRef line = nl ? llvm::StringRef(p, (size_t)(nl - p)) : llvm::StringRef(p);
    line = line.ltrim(" \t#");
    if (!line.consume_front("pragma")) return 0;
    line = line.ltrim(" \t");
    if (!line.consume_front("GCC")) return 0;
    line = line.ltrim(" \t");
    if (!line.consume_front("visibility")) return 0;
    line = line.ltrim(" \t");
    if (line.starts_with("push")) {
        mode_out = kPragmaVisibility | parse_vis_push_mode(line.drop_front(4));
        return 1;
    }
    if (line.starts_with("pop")) return -1;
    return 0;
}

enum class PragmaKind { Unknown, Benign, PushMacro, PopMacro, PushPack, PushPackSet, PopPack, SetPack, ResetPack, Bad };

inline PragmaKind classify_pragma(const clang::SourceManager &sm, clang::SourceLocation loc,
                                  clang::PragmaIntroducerKind intro, std::string *snippet = nullptr,
                                  std::string *pack_id = nullptr) {
    bool inv = false;
    const char *p = sm.getCharacterData(sm.getSpellingLoc(loc), &inv);
    if (inv || !p) return PragmaKind::Unknown;
    const char *nl = strchr(p, '\n');
    llvm::StringRef line = nl ? llvm::StringRef(p, (size_t)(nl - p)) : llvm::StringRef(p);
    if (snippet) *snippet = line.trim(" \t\r").take_front(48).str();
    auto word = [](llvm::StringRef &s, llvm::StringRef tok) {
        llvm::StringRef t = s.ltrim(" \t");
        if (!t.consume_front(tok)) return false;
        if (!t.empty() && t[0] != ' ' && t[0] != '\t' && t[0] != '\r' &&
            t[0] != '/' && t[0] != '(' && t[0] != '"' && t[0] != ')' && t[0] != ',')
            return false;
        s = t;
        return true;
    };
    if (intro == clang::PIK__Pragma) {
        line = line.ltrim(" \t");
        if (!line.consume_front("_Pragma")) return PragmaKind::Unknown;
        line = line.ltrim(" \t");
        if (!line.consume_front("(")) return PragmaKind::Unknown;
        line = line.ltrim(" \t");
        if (!line.consume_front("\"")) return PragmaKind::Unknown;
    } else {
        line = line.ltrim(" \t#");
        if (!word(line, "pragma")) return PragmaKind::Unknown;
    }
    if (word(line, "once") || word(line, "region") || word(line, "endregion") ||
        word(line, "mark") || word(line, "message") || word(line, "comment"))
        return PragmaKind::Benign;
    if (word(line, "push_macro")) return PragmaKind::PushMacro;
    if (word(line, "pop_macro")) return PragmaKind::PopMacro;
    if (word(line, "pack")) {
        line = line.ltrim(" \t");
        if (!line.consume_front("(")) return PragmaKind::Bad;
        line = line.ltrim(" \t");
        if (line.consume_front(")")) return PragmaKind::ResetPack;
        if (word(line, "show")) return PragmaKind::Benign;
        auto read_ident = [](llvm::StringRef &s, std::string *out) {
            llvm::StringRef t = s.ltrim(" \t");
            if (t.empty() || !(std::isalpha((unsigned char)t[0]) || t[0] == '_')) return false;
            size_t n = 1;
            while (n < t.size() && (std::isalnum((unsigned char)t[n]) || t[n] == '_')) ++n;
            if (out) *out = t.take_front(n).str();
            s = t.drop_front(n);
            return true;
        };
        if (word(line, "push")) {
            line = line.ltrim(" \t");
            if (!line.consume_front(",")) return line.consume_front(")") ? PragmaKind::PushPack : PragmaKind::Bad;
            read_ident(line, pack_id);
            return PragmaKind::PushPackSet;
        }
        if (word(line, "pop")) {
            line = line.ltrim(" \t");
            if (line.consume_front(")")) return PragmaKind::PopPack;
            if (line.consume_front(",") && read_ident(line, pack_id) &&
                line.ltrim(" \t").consume_front(")")) return PragmaKind::PopPack;
            return PragmaKind::Bad;
        }
        return PragmaKind::SetPack;
    }
    if (word(line, "GCC") || word(line, "clang")) {
        if (word(line, "system_header") || word(line, "loop")) return PragmaKind::Benign;
        if (word(line, "diagnostic"))
            return (word(line, "push") || word(line, "pop") ||
                    word(line, "ignored") || word(line, "warning"))
                       ? PragmaKind::Benign : PragmaKind::Bad;
    }
    return PragmaKind::Unknown;
}

// True if `src` contains any non-comment, non-directive tokens at local visibility depth 0.
// Wrapper headers like `#pragma GCC visibility push(default) / #include_next / pop` return false.
inline bool has_tokens_at_entry_visibility(llvm::StringRef src) {
    int vis_depth = 0;
    bool at_bol = true, in_blk = false;
    for (size_t i = 0, n = src.size(); i < n; ) {
        if (in_blk) {
            if (i + 1 < n && src[i] == '*' && src[i + 1] == '/') { in_blk = false; i += 2; }
            else { if (src[i] == '\n') at_bol = true; ++i; }
            continue;
        }
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') { ++i; continue; }
        if (c == '\n') { at_bol = true; ++i; continue; }
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') { in_blk = true; i += 2; continue; }
        if (at_bol && c == '#') {
            ++i;
            std::string line;
            while (i < n) {
                if (src[i] == '\\' && i + 1 < n && src[i + 1] == '\n') { i += 2; continue; }
                if (src[i] == '\n') { ++i; break; }
                line.push_back(src[i++]);
            }
            at_bol = true;
            llvm::StringRef s = llvm::StringRef(line).ltrim(" \t");
            if (s.consume_front("pragma")) {
                s = s.ltrim(" \t");
                if (s.consume_front("GCC")) {
                    s = s.ltrim(" \t");
                    if (s.consume_front("visibility")) {
                        s = s.ltrim(" \t");
                        if (s.starts_with("push")) ++vis_depth;
                        else if (s.starts_with("pop") && vis_depth > 0) --vis_depth;
                    }
                }
            }
            continue;
        }
        if (vis_depth == 0) return true;
        at_bol = false;
        ++i;
    }
    return false;
}

struct FileId {
    uint64_t fs = 0, file = 0;
    bool operator==(const FileId &o) const { return fs == o.fs && file == o.file; }
    bool valid() const { return fs != 0 || file != 0; }
};

struct FileIdHash {
    size_t operator()(const FileId &id) const {
        uint64_t pair[2] = {id.fs, id.file};
        return (size_t)XXH3_64bits(pair, sizeof(pair));
    }
};

struct FileVer {
    std::string path;
    FileId id;
    uint64_t size = 0;
    int64_t mtime_ns = 0;
    uint8_t guarded = 1;
    uint8_t vis_mode = 0;
    uint8_t vis_sensitive = 1;
};

struct SearchDir { std::string path; uint8_t group = 0; };

struct IncludeLookup {
    std::string spelling, search_path;
    FileId target;
    uint8_t is_angled = 0;
};

struct FileEdge {
    uint16_t from = 0, to = 0;
    bool operator<(const FileEdge &o) const { return from != o.from ? from < o.from : to < o.to; }
    bool operator==(const FileEdge &o) const { return from == o.from && to == o.to; }
};

struct FileMacro {
    uint64_t hash = 0;
    uint16_t file_idx = 0;
    bool operator<(const FileMacro &o) const {
        return file_idx != o.file_idx ? file_idx < o.file_idx : hash < o.hash;
    }
    bool operator==(const FileMacro &o) const { return file_idx == o.file_idx && hash == o.hash; }
};

struct DefinedMacro {
    uint64_t hash = 0, val_hash = 0;
    uint16_t file_idx = 0;
    uint8_t is_undef = 0;
};

struct IdentBucket {
    uint64_t hash = 0, buckets = 0;
    bool operator<(const IdentBucket &o) const { return hash < o.hash; }
};

inline uint64_t file_bucket_bit(size_t fi, size_t nfiles) {
    unsigned b = nfiles <= 64 ? (unsigned)fi : (unsigned)((fi * 64u) / nfiles);
    return 1ULL << (b & 63u);
}

struct ObsHeader {
    std::string path;
    FileId id;
    uint32_t self_us = 0;
    int32_t parent_idx = -1;
    uint8_t vis_mode = 0;
};

struct ObsSample {
    uint64_t dir_hash = 0, file_hash = 0;
    std::vector<ObsHeader> headers;
};

struct ObsData {
    uint32_t refine_count = 0, miss_count = 0;
    std::vector<ObsSample> samples;
};

struct MetaData {
    std::string pch_file;
    std::string parent_pch;
    uint64_t parent_size = 0, pch_size = 0;
    int64_t parent_mtime_ns = 0, pch_mtime_ns = 0;
    uint32_t saved_ms = 0;
    std::vector<std::string> root_paths;
    std::vector<FileId> root_ids;
    std::vector<FileVer> files;
    std::vector<SearchDir> builder_dirs;
    std::vector<IncludeLookup> lookups;
    std::vector<FileEdge> file_edges;
    std::vector<uint64_t> initial_macros;
    std::vector<FileMacro> tested_macros;
    std::vector<DefinedMacro> defined_macros;
    std::vector<IdentBucket> pch_idents;
};

struct RemoteBridge {
    virtual ~RemoteBridge() = default;
    virtual void allow_local_file(const std::string &path) = 0;
    virtual bool prefetch_status(const std::vector<std::string> &paths) = 0;
    virtual bool stat_cached(llvm::StringRef path, FileId &id, uint64_t &size, int64_t &mtime_ns) = 0;
};

// --- Compact XXH3-verified binary codec & filesystem helpers ---

class Writer {
    std::string buf;
public:
    template <typename T> void pod(const T &v) {
        buf.append(reinterpret_cast<const char *>(&v), sizeof(T));
    }
    void str(llvm::StringRef s) { pod((uint32_t)s.size()); buf.append(s.data(), s.size()); }
    std::string finish(uint32_t magic) const {
        std::string out;
        out.reserve(16 + buf.size());
        uint32_t ver = kFormatVersion;
        uint64_t digest = XXH3_64bits(buf.data(), buf.size());
        out.append(reinterpret_cast<const char *>(&magic), 4);
        out.append(reinterpret_cast<const char *>(&ver), 4);
        out.append(reinterpret_cast<const char *>(&digest), 8);
        out.append(buf);
        return out;
    }
};

class Reader {
    const char *p = nullptr, *end = nullptr;
    bool ok = true;
public:
    Reader(llvm::StringRef data, uint32_t expected_magic) {
        if (data.size() < 16) { ok = false; return; }
        uint32_t magic = 0, ver = 0;
        uint64_t digest = 0;
        memcpy(&magic, data.data(), 4);
        memcpy(&ver, data.data() + 4, 4);
        memcpy(&digest, data.data() + 8, 8);
        if (magic != expected_magic || ver != kFormatVersion ||
            XXH3_64bits(data.data() + 16, data.size() - 16) != digest) {
            ok = false;
            return;
        }
        p = data.data() + 16;
        end = data.data() + data.size();
    }
    bool done() const { return ok && p == end; }
    template <typename T> bool pod(T &v) {
        if (!ok || (size_t)(end - p) < sizeof(T)) { ok = false; return false; }
        memcpy(&v, p, sizeof(T));
        p += sizeof(T);
        return true;
    }
    bool str(std::string &s, size_t limit = 65536) {
        uint32_t n = 0;
        if (!pod(n) || n > limit || (size_t)(end - p) < n) { ok = false; return false; }
        s.assign(p, n);
        p += n;
        return true;
    }
};

inline bool write_atomic(const std::string &path, llvm::StringRef data) {
    std::string tmp = path + ".tmp." + std::to_string(getpid());
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const char *cur = data.data();
    size_t rem = data.size();
    while (rem > 0) {
        ssize_t n = write(fd, cur, rem);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); unlink(tmp.c_str()); return false; }
        cur += n; rem -= (size_t)n;
    }
    if (close(fd) || rename(tmp.c_str(), path.c_str())) { unlink(tmp.c_str()); return false; }
    return true;
}

inline std::optional<std::string> read_file_bytes(const std::string &path, size_t max_bytes = 32u << 20) {
    int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    auto guard = llvm::scope_exit([&] { close(fd); });
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || (size_t)st.st_size > max_bytes)
        return std::nullopt;
    std::string out((size_t)st.st_size, '\0');
    for (size_t pos = 0; pos < out.size(); ) {
        ssize_t n = read(fd, out.data() + pos, out.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return std::nullopt;
        pos += (size_t)n;
    }
    return out;
}

inline void touch_atime(const std::string &path) {
    struct stat st;
    struct timespec now;
    if (!stat(path.c_str(), &st) && !clock_gettime(CLOCK_REALTIME_COARSE, &now) &&
        st.st_atim.tv_sec < now.tv_sec) {
        const struct timespec times[2] = {{.tv_nsec = UTIME_NOW}, {.tv_nsec = UTIME_OMIT}};
        (void)utimensat(AT_FDCWD, path.c_str(), times, AT_SYMLINK_NOFOLLOW);
    }
}

inline bool ensure_private_dir(const std::string &path) {
    if (mkdir(path.c_str(), 0700) && errno != EEXIST) return false;
    struct stat st;
    return !lstat(path.c_str(), &st) && S_ISDIR(st.st_mode) &&
           st.st_uid == geteuid() && (st.st_mode & 07777) == 0700;
}

inline std::string normalize_path(llvm::StringRef cwd, llvm::StringRef path) {
    llvm::SmallString<256> out;
    if (llvm::sys::path::is_absolute(path)) out = path;
    else { out = cwd; llvm::sys::path::append(out, path); }
    llvm::sys::path::remove_dots(out, true);
    return out.str().str();
}

inline std::string exe_signature() {
    static const std::string sig = [] {
        struct stat st;
        if (stat("/proc/self/exe", &st)) return std::string(LLVM_VERSION_STRING);
        char buf[128];
        snprintf(buf, sizeof(buf), "%s:%llu:%llu:%lld:%lld:%lld", LLVM_VERSION_STRING,
                 (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
                 (long long)st.st_size, (long long)st.st_mtim.tv_sec, (long long)st.st_mtim.tv_nsec);
        return std::string(buf);
    }();
    return sig;
}

inline uint64_t cache_budget_bytes(const std::string &dir) {
    uint64_t mb = kDefaultCacheMb;
    if (const char *env = getenv("DISTCC_PCH_CACHE_MB"); env && *env) {
        char *end = nullptr;
        errno = 0;
        unsigned long long v = strtoull(env, &end, 10);
        if (!errno && end != env && !*end) mb = v;
    }
    if (mb == 0) return 0;
    uint64_t budget = mb > (UINT64_MAX >> 20) ? UINT64_MAX : (mb << 20);
    struct statvfs vfs;
    if (!statvfs(dir.c_str(), &vfs) && vfs.f_blocks > 0 && vfs.f_frsize > 0) {
        unsigned __int128 cap = ((unsigned __int128)vfs.f_blocks * vfs.f_frsize) / 4;
        if (cap < budget) budget = (uint64_t)cap;
    }
    return budget;
}

class CacheLock {
    int fd = -1;
public:
    CacheLock() = default;
    CacheLock(const CacheLock &) = delete;
    CacheLock &operator=(const CacheLock &) = delete;
    ~CacheLock() { if (fd >= 0) close(fd); }

    void swap(CacheLock &other) { std::swap(fd, other.fd); }
    void touch() { if (fd >= 0) (void)futimens(fd, nullptr); }

    bool acquire(const std::string &path, int operation, int flags = O_RDONLY) {
        CacheLock next;
        next.fd = open(path.c_str(), flags | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (next.fd < 0 || flock(next.fd, operation)) return false;
        swap(next);
        return true;
    }

    bool pin(const std::string &path, uint64_t size, int64_t mtime_ns) {
        struct stat st;
        return acquire(path, LOCK_SH | LOCK_NB) && !fstat(fd, &st) &&
               S_ISREG(st.st_mode) && st.st_nlink && (uint64_t)st.st_size == size &&
               (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec == mtime_ns;
    }
};

inline std::string serialize_obs(const ObsData &obs) {
    Writer w;
    w.pod(obs.refine_count); w.pod(obs.miss_count);
    w.pod((uint32_t)obs.samples.size());
    for (const auto &s : obs.samples) {
        w.pod(s.dir_hash); w.pod(s.file_hash);
        w.pod((uint32_t)s.headers.size());
        for (const auto &h : s.headers) {
            w.str(h.path); w.pod(h.id.fs); w.pod(h.id.file);
            w.pod(h.self_us); w.pod(h.parent_idx); w.pod(h.vis_mode);
        }
    }
    return w.finish(kObsMagic);
}

inline bool load_obs(const std::string &path, ObsData &obs) {
    auto bytes = read_file_bytes(path, 16u << 20);
    if (!bytes) return false;
    Reader r(*bytes, kObsMagic);
    uint32_t ns = 0;
    if (!r.pod(obs.refine_count) || !r.pod(obs.miss_count) || !r.pod(ns) || ns > kMaxObsSamples)
        return false;
    obs.samples.clear(); obs.samples.reserve(ns);
    for (uint32_t i = 0; i < ns; ++i) {
        ObsSample s; uint32_t nh = 0;
        if (!r.pod(s.dir_hash) || !r.pod(s.file_hash) || !r.pod(nh) || nh > kMaxMetaFiles)
            return false;
        s.headers.resize(nh);
        for (auto &h : s.headers)
            if (!r.str(h.path) || !r.pod(h.id.fs) || !r.pod(h.id.file) ||
                !r.pod(h.self_us) || !r.pod(h.parent_idx) || !r.pod(h.vis_mode))
                return false;
        obs.samples.push_back(std::move(s));
    }
    return r.done();
}

inline std::string serialize_meta(const MetaData &m) {
    Writer w;
    w.str(m.pch_file);
    w.str(m.parent_pch); w.pod(m.parent_size); w.pod(m.parent_mtime_ns);
    w.pod(m.pch_size); w.pod(m.pch_mtime_ns); w.pod(m.saved_ms);
    w.pod((uint32_t)m.root_paths.size());
    for (size_t i = 0; i < m.root_paths.size(); ++i) {
        w.str(m.root_paths[i]); w.pod(m.root_ids[i].fs); w.pod(m.root_ids[i].file);
    }
    w.pod((uint32_t)m.files.size());
    for (const auto &f : m.files) {
        w.str(f.path); w.pod(f.id.fs); w.pod(f.id.file);
        w.pod(f.size); w.pod(f.mtime_ns);
        w.pod(f.guarded); w.pod(f.vis_mode); w.pod(f.vis_sensitive);
    }
    w.pod((uint32_t)m.builder_dirs.size());
    for (const auto &d : m.builder_dirs) { w.str(d.path); w.pod(d.group); }
    w.pod((uint32_t)m.lookups.size());
    for (const auto &l : m.lookups) {
        w.str(l.spelling); w.str(l.search_path);
        w.pod(l.target.fs); w.pod(l.target.file); w.pod(l.is_angled);
    }
    w.pod((uint32_t)m.file_edges.size());
    for (const auto &e : m.file_edges) { w.pod(e.from); w.pod(e.to); }
    w.pod((uint32_t)m.initial_macros.size());
    for (uint64_t h : m.initial_macros) w.pod(h);
    w.pod((uint32_t)m.tested_macros.size());
    for (const auto &tm : m.tested_macros) { w.pod(tm.hash); w.pod(tm.file_idx); }
    w.pod((uint32_t)m.defined_macros.size());
    for (const auto &dm : m.defined_macros) {
        w.pod(dm.hash); w.pod(dm.val_hash); w.pod(dm.file_idx); w.pod(dm.is_undef);
    }
    w.pod((uint32_t)m.pch_idents.size());
    for (const auto &ib : m.pch_idents) { w.pod(ib.hash); w.pod(ib.buckets); }
    return w.finish(kMetaMagic);
}

inline bool load_meta(const std::string &path, MetaData &m) {
    auto bytes = read_file_bytes(path, 32u << 20);
    if (!bytes) return false;
    Reader r(*bytes, kMetaMagic);
    llvm::StringRef stem = llvm::sys::path::stem(path);
    if (!r.str(m.pch_file) || llvm::sys::path::filename(m.pch_file) != m.pch_file ||
        !llvm::StringRef(m.pch_file).ends_with(".pch") ||
        llvm::sys::path::stem(m.pch_file).rsplit('.').first != stem)
        return false;
    if (!r.str(m.parent_pch) || !r.pod(m.parent_size) || !r.pod(m.parent_mtime_ns) ||
        !r.pod(m.pch_size) || !r.pod(m.pch_mtime_ns) || !r.pod(m.saved_ms))
        return false;
    uint32_t n = 0;
    if (!r.pod(n) || n == 0 || n > kMaxRootHeaders) return false;
    m.root_paths.resize(n); m.root_ids.resize(n);
    for (uint32_t i = 0; i < n; ++i)
        if (!r.str(m.root_paths[i]) || !r.pod(m.root_ids[i].fs) || !r.pod(m.root_ids[i].file)) return false;
    if (!r.pod(n) || n > kMaxMetaFiles) return false;
    m.files.resize(n);
    for (auto &f : m.files)
        if (!r.str(f.path) || !r.pod(f.id.fs) || !r.pod(f.id.file) || !r.pod(f.size) ||
            !r.pod(f.mtime_ns) || !r.pod(f.guarded) || !r.pod(f.vis_mode) || !r.pod(f.vis_sensitive))
            return false;
    if (!r.pod(n) || n > 4096) return false;
    m.builder_dirs.resize(n);
    for (auto &d : m.builder_dirs) if (!r.str(d.path) || !r.pod(d.group)) return false;
    if (!r.pod(n) || n > 65536) return false;
    m.lookups.resize(n);
    for (auto &l : m.lookups)
        if (!r.str(l.spelling) || !r.str(l.search_path) || !r.pod(l.target.fs) ||
            !r.pod(l.target.file) || !r.pod(l.is_angled)) return false;
    if (!r.pod(n) || n > 524288) return false;
    m.file_edges.resize(n);
    for (auto &e : m.file_edges) if (!r.pod(e.from) || !r.pod(e.to)) return false;
    if (!r.pod(n) || n > 524288) return false;
    m.initial_macros.resize(n);
    for (auto &h : m.initial_macros) if (!r.pod(h)) return false;
    if (!r.pod(n) || n > 1048576) return false;
    m.tested_macros.resize(n);
    for (auto &tm : m.tested_macros) if (!r.pod(tm.hash) || !r.pod(tm.file_idx)) return false;
    if (!r.pod(n) || n > 1048576) return false;
    m.defined_macros.resize(n);
    for (auto &dm : m.defined_macros)
        if (!r.pod(dm.hash) || !r.pod(dm.val_hash) || !r.pod(dm.file_idx) || !r.pod(dm.is_undef))
            return false;
    if (!r.pod(n) || n > 4194304) return false;
    m.pch_idents.resize(n);
    for (auto &ib : m.pch_idents) if (!r.pod(ib.hash) || !r.pod(ib.buckets)) return false;
    return r.done();
}

// Child stems carry the immutable base generation, so even a superseded
// child whose own metadata was replaced still has a recoverable import edge.
inline std::string parent_file_of(llvm::StringRef stem) {
    auto pos = stem.find("_b_");
    return pos == llvm::StringRef::npos ? std::string() : stem.drop_front(pos + 1).str() + ".pch";
}

inline void prune_cache_lru(const std::string &root) {
    CacheLock quota;
    if (!quota.acquire(root + "/.quota.lock", LOCK_EX | LOCK_NB, O_RDWR | O_CREAT)) return;
    quota.touch();

    struct Item {
        std::string path, meta, parent, lock;
        uint64_t bytes = 0;
        int64_t age = 0;
        size_t children = 0;
        bool superseded = false;
        bool is_pch = false;
    };
    struct MetaEntry { std::string bucket, path; uint64_t bytes; };
    struct LockEntry { std::string bucket, stem, path; int64_t mtime_ns; };
    std::unordered_map<std::string, Item> files;
    std::vector<Item> loose;
    std::vector<MetaEntry> metas;
    std::unordered_map<std::string, std::vector<std::string>> sidecars;
    std::vector<LockEntry> standalone_locks;
    uint64_t total = 0;

    std::vector<std::string> buckets = {root};
    if (DIR *rd = opendir(root.c_str())) {
        auto close_rd = llvm::scope_exit([&] { closedir(rd); });
        for (;;) {
            errno = 0;
            struct dirent *de = readdir(rd);
            if (!de) { if (errno) return; break; }
            llvm::StringRef name(de->d_name);
            if (name == "." || name == "..") continue;
            std::string sub = root + "/" + name.str();
            struct stat st;
            if (!lstat(sub.c_str(), &st) && S_ISDIR(st.st_mode))
                buckets.push_back(std::move(sub));
        }
    } else {
        return;
    }

    for (const std::string &dir : buckets) {
        DIR *d = opendir(dir.c_str());
        if (!d) continue;
        auto close_dir = llvm::scope_exit([&] { closedir(d); });
        for (;;) {
            errno = 0;
            struct dirent *de = readdir(d);
            if (!de) { if (errno) return; break; }
            llvm::StringRef name(de->d_name);
            if (name.contains(".tmp.")) continue;
            bool is_lock = name.ends_with(".lock");
            bool is_obs = name.ends_with(".obs");
            bool is_fail = name.ends_with(".fail");
            bool is_pch = name.ends_with(".pch");
            bool is_meta = name.ends_with(".meta");
            if (!(is_lock || is_obs || is_fail || is_pch || is_meta)) continue;
            if (is_lock && name == ".quota.lock") continue;
            std::string path = dir + "/" + name.str();
            struct stat st;
            if (lstat(path.c_str(), &st)) {
                if (errno == ENOENT) continue;
                return;
            }
            if (!S_ISREG(st.st_mode)) continue;
            uint64_t bytes = uint64_t(st.st_blocks) * 512;
            int64_t atime_ns = int64_t(st.st_atim.tv_sec) * 1000000000LL + st.st_atim.tv_nsec;
            int64_t mtime_ns = int64_t(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
            if (is_lock || is_obs || is_fail) {
                llvm::StringRef stem = llvm::sys::path::stem(name);
                auto parent = parent_file_of(stem);
                if (!parent.empty()) sidecars[dir + "/" + parent].push_back(path);
                if (is_lock) {
                    if (parent.empty())
                        standalone_locks.push_back({dir, stem.str(), std::move(path), mtime_ns});
                    continue;
                }
                total += bytes;
                Item item;
                item.path = std::move(path);
                item.lock = dir + "/" + stem.str() + ".lock";
                item.bytes = bytes;
                item.age = std::max(atime_ns, mtime_ns);
                item.is_pch = false;
                loose.push_back(std::move(item));
                continue;
            }
            total += bytes;
            if (is_meta) {
                metas.push_back({dir, std::move(path), bytes});
            } else {
                auto &item = files[path];
                item.path = path;
                auto parent = parent_file_of(llvm::sys::path::stem(name).rsplit('.').first);
                item.parent = parent.empty() ? std::string() : (dir + "/" + parent);
                item.bytes = bytes;
                item.age = atime_ns;
                item.is_pch = true;
            }
        }
    }
    for (const auto &me : metas) {
        MetaData m;
        if (load_meta(me.path, m)) {
            auto it = files.find(me.bucket + "/" + m.pch_file);
            if (it != files.end()) {
                it->second.meta = me.path;
                it->second.bytes += me.bytes;
                it->second.parent = m.parent_pch.empty()
                    ? std::string()
                    : (me.bucket + "/" + llvm::sys::path::filename(m.parent_pch).str());
                continue;
            }
        }
        if (!unlink(me.path.c_str())) total -= me.bytes;
    }
    // Both chained tiers import the base directly. A child of a retired base
    // cannot be selected again, even if it still owns its stem's metadata.
    for (auto &[key, item] : files) {
        auto parent = files.find(item.parent);
        item.superseded = item.meta.empty() || (!item.parent.empty() &&
                          (parent == files.end() || parent->second.meta.empty()));
        if (parent != files.end()) ++parent->second.children;
    }
    auto later = [](const Item *a, const Item *b) {
        if (a->superseded != b->superseded) return !a->superseded;
        return a->age > b->age;
    };
    std::priority_queue<Item *, std::vector<Item *>, decltype(later)> ready(later);
    for (auto &[key, item] : files)
        if (!item.children) ready.push(&item);
    for (auto &item : loose)
        ready.push(&item);
    uint64_t budget = cache_budget_bytes(root);
    uint64_t target = total > budget ? budget - budget / 8 : budget;
    while (!ready.empty()) {
        Item &item = *ready.top();
        ready.pop();
        if (!item.superseded && total <= target) break;
        if (item.is_pch) {
            CacheLock exclusive;
            if (!exclusive.acquire(item.path, LOCK_EX | LOCK_NB)) continue;
            if (!item.meta.empty() && unlink(item.meta.c_str())) continue;
            if (unlink(item.path.c_str())) continue;
            total -= item.bytes;
            auto parent = files.find(item.parent);
            if (parent != files.end() && !--parent->second.children) ready.push(&parent->second);
        } else {
            CacheLock writer;
            if (!writer.acquire(item.lock, LOCK_EX | LOCK_NB, O_RDWR) && errno != ENOENT)
                continue;
            if (unlink(item.path.c_str())) continue;
            total -= item.bytes;
        }
    }
    // A session can still build or update observations for this stem while
    // it pins the base. Only retire its lock inode once the base is gone.
    for (const auto &[parent, paths] : sidecars) {
        if (access(parent.c_str(), F_OK) && errno == ENOENT)
            for (const auto &path : paths) unlink(path.c_str());
    }
    // Retire stale standalone .lock files once no .meta/.obs/.fail remain.
    struct timespec now;
    if (!standalone_locks.empty() && !clock_gettime(CLOCK_REALTIME_COARSE, &now)) {
        int64_t cutoff_ns = (int64_t(now.tv_sec) - 60) * 1000000000LL;
        for (const auto &lk : standalone_locks) {
            if (lk.mtime_ns > cutoff_ns) continue;
            CacheLock writer;
            if (!writer.acquire(lk.path, LOCK_EX | LOCK_NB, O_RDWR)) continue;
            std::string base = lk.bucket + "/" + lk.stem;
            if (access((base + ".meta").c_str(), F_OK) && errno == ENOENT &&
                access((base + ".obs").c_str(), F_OK) && errno == ENOENT &&
                access((base + ".fail").c_str(), F_OK) && errno == ENOENT) {
                unlink(lk.path.c_str());
            }
        }
    }
}

inline void maybe_prune_cache_lru(const std::string &root) {
    struct stat st;
    struct timespec now;
    bool due = stat((root + "/.quota.lock").c_str(), &st) != 0;
    if (!due && !clock_gettime(CLOCK_REALTIME_COARSE, &now))
        due = (now.tv_sec - st.st_mtim.tv_sec) >= 5;
    if (!due && cache_budget_bytes(root) <= (16ULL << 20))
        due = true;
    if (due) prune_cache_lru(root);
}

// Classify leading forced -include files (e.g. gcc_hidden.h).
enum class VisKind { None, PurePush, Unbalanced };

inline VisKind classify_visibility_source(llvm::StringRef src, clang::Visibility &vis_out) {
    std::string stripped;
    stripped.reserve(src.size());
    for (size_t i = 0, n = src.size(); i < n; ) {
        if (i + 1 < n && src[i] == '/' && src[i + 1] == '/') {
            while (i < n && src[i] != '\n') ++i;
            stripped.push_back(' ');
        } else if (i + 1 < n && src[i] == '/' && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) ++i;
            i = i + 1 < n ? i + 2 : n;
            stripped.push_back(' ');
        } else if (src[i] == '\\' && i + 1 < n && src[i + 1] == '\n') {
            i += 2;
        } else {
            stripped.push_back(src[i++]);
        }
    }
    llvm::StringRef all = llvm::StringRef(stripped).trim(" \t\r\n\f\v");
    if (!all.contains('\n') && all.consume_front("#")) {
        llvm::StringRef s = all.ltrim(" \t");
        if (s.consume_front("pragma") && !s.empty() && (s[0] == ' ' || s[0] == '\t')) {
            s = s.ltrim(" \t");
            if (s.consume_front("GCC") && !s.empty() && (s[0] == ' ' || s[0] == '\t')) {
                s = s.ltrim(" \t");
                if (s.consume_front("visibility") && !s.empty() && (s[0] == ' ' || s[0] == '\t')) {
                    s = s.ltrim(" \t");
                    if (s.consume_front("push")) {
                        uint8_t m = parse_vis_push_mode(s);
                        size_t cp = s.find(')');
                        if (m <= 2 && cp != llvm::StringRef::npos && s.drop_front(cp + 1).trim(" \t").empty()) {
                            vis_out = m == 0 ? clang::DefaultVisibility
                                    : m == 1 ? clang::HiddenVisibility : clang::ProtectedVisibility;
                            return VisKind::PurePush;
                        }
                    }
                }
            }
        }
    }
    int depth = 0;
    for (size_t pos = 0; pos < stripped.size(); ) {
        size_t nl = stripped.find('\n', pos);
        if (nl == std::string::npos) nl = stripped.size();
        llvm::StringRef line = llvm::StringRef(stripped.data() + pos, nl - pos).trim(" \t\r");
        pos = nl + 1;
        if (line.consume_front("#")) {
            line = line.ltrim(" \t");
            if (line.consume_front("pragma") && !line.empty() && (line[0] == ' ' || line[0] == '\t')) {
                line = line.ltrim(" \t");
                if (line.consume_front("GCC") && !line.empty() && (line[0] == ' ' || line[0] == '\t')) {
                    line = line.ltrim(" \t");
                    if (line.consume_front("visibility") && !line.empty() && (line[0] == ' ' || line[0] == '\t')) {
                        line = line.ltrim(" \t");
                        if (line.starts_with("push")) ++depth;
                        else if (line.starts_with("pop")) --depth;
                    }
                }
            }
        }
    }
    return depth != 0 ? VisKind::Unbalanced : VisKind::None;
}

inline FileId fid_of(clang::FileEntryRef fe) {
    auto u = fe.getUniqueID();
    return {u.getDevice(), u.getFile()};
}

inline uint64_t macro_body_hash(const clang::Preprocessor &pp,
                                const clang::Token &name_tok, const clang::MacroDirective *md) {
    const auto *mi = md ? md->getMacroInfo() : nullptr;
    if (!mi) return hash_str("");
    const auto &sm = pp.getSourceManager();
    auto nl = sm.getSpellingLoc(name_tok.getLocation());
    auto el = sm.getSpellingLoc(mi->getDefinitionEndLoc());
    if (nl.isInvalid() || el.isInvalid() || sm.getFileID(nl) != sm.getFileID(el)) return hash_str("?");
    bool inv = false;
    const char *np = sm.getCharacterData(nl, &inv);
    if (inv) return hash_str("?");
    const char *ep = sm.getCharacterData(el, &inv);
    if (inv) return hash_str("?");
    const char *bs = np + clang::Lexer::MeasureTokenLength(nl, sm, pp.getLangOpts());
    const char *be = ep + clang::Lexer::MeasureTokenLength(el, sm, pp.getLangOpts());
    return be <= bs ? hash_str("") : hash_macro_body(llvm::StringRef(bs, (size_t)(be - bs)));
}

inline void collect_range_ids(const clang::Preprocessor &pp, clang::SourceRange range,
                              std::vector<uint64_t> &out) {
    if (range.isInvalid()) return;
    const auto &sm = pp.getSourceManager();
    auto b = sm.getSpellingLoc(range.getBegin()), e = sm.getSpellingLoc(range.getEnd());
    if (sm.getFileID(b) != sm.getFileID(e)) return;
    bool inv = false;
    const char *bp = sm.getCharacterData(b, &inv);
    if (inv) return;
    const char *ep = sm.getCharacterData(e, &inv);
    if (inv) return;
    unsigned len = clang::Lexer::MeasureTokenLength(e, sm, pp.getLangOpts());
    if (ep + len >= bp) collect_identifiers(llvm::StringRef(bp, (size_t)((ep + len) - bp)), out);
}

inline llvm::SmallVector<const char *> filter_cc1_for_pch(llvm::ArrayRef<const char *> cc1_args) {
    llvm::SmallVector<const char *> out;
    out.reserve(cc1_args.size());
    for (size_t i = 0; i < cc1_args.size(); ++i) {
        llvm::StringRef a(cc1_args[i]);
        if (a == "-fprofile-instrument-use-path" || a == "-fprofile-remapping-file" ||
            a == "-fmemory-profile-use" || a == "-dependency-file" ||
            a == "-MT" || a == "-MQ" || a == "-dependency-dot" || a == "-ftime-trace-granularity") {
            ++i; continue;
        }
        if (a == "-MP" || a == "-sys-header-deps" || a == "-module-file-deps" || a == "-ftime-trace")
            continue;
        if (a.starts_with("-fprofile-instrument-use=") || a.starts_with("-fprofile-instrument-use-path=") ||
            a.starts_with("-fprofile-use=") || a.starts_with("-fprofile-sample-use=") ||
            a.starts_with("-fprofile-remapping-file=") || a.starts_with("-fmemory-profile-use=") ||
            a.starts_with("-ftime-trace=") || a.starts_with("-ftime-trace-granularity="))
            continue;
        out.push_back(cc1_args[i]);
    }
    return out;
}

// --- PPCallbacks used while building a PCH via GeneratePCHAction ---

class PchBuildCallbacks final : public clang::PPCallbacks {
    clang::Preprocessor &pp;
    std::string cwd;
    const std::unordered_set<FileId, FileIdHash> &parent_files;
    llvm::ArrayRef<std::string> forced_after_push;
    bool in_forced_after_push = false;
    llvm::DenseSet<clang::FileID> forced_after_push_files;
    std::unordered_map<FileId, uint16_t, FileIdHash> file_index;
    std::vector<clang::FileEntryRef> file_refs;
    std::set<std::tuple<std::string, std::string, uint8_t>> seen_lookups;
    std::unordered_set<FileId, FileIdHash> include_next_files;
    std::vector<uint16_t> file_stack;
    std::vector<std::unordered_set<uint64_t>> local_defs;
    std::unordered_set<uint64_t> initial_set;
    std::vector<uint8_t> vis_stack;
    std::vector<uint64_t> tmp_ids;
    bool in_synth_body = false;
    int vis_depth = 0;
    std::vector<uint8_t> pushed_stack;
    void mark_dirty(const char *why) { if (clean) clean_why = why; clean = false; }

    bool is_synth(clang::FileID fid) const {
        return fid.isValid() && fid == pp.getSourceManager().getMainFileID();
    }
    uint8_t cur_vis() const {
        return vis_stack.empty() ? clang_vis_to_u8(pp.getLangOpts().getValueVisibilityMode()) : vis_stack.back();
    }
    int ensure_file(clang::FileEntryRef fe) {
        FileId id = fid_of(fe);
        if (parent_files.count(id)) return -1;
        auto it = file_index.find(id);
        if (it != file_index.end()) return it->second;
        if (files.size() >= kMaxMetaFiles || files.size() >= UINT16_MAX) { clean = false; return -1; }
        std::string path = normalize_path(cwd, fe.getName());
        auto st = pp.getFileManager().getVirtualFileSystem().status(path);
        if (!st) st = pp.getFileManager().getVirtualFileSystem().status(fe.getName());
        if (!st) { clean = false; return -1; }
        uint16_t idx = (uint16_t)files.size();
        files.push_back({std::move(path), id, st->getSize(), timepoint_ns(st->getLastModificationTime()),
                         0, cur_vis(), 1});
        file_refs.push_back(fe);
        file_index.emplace(id, idx);
        return idx;
    }
    int loc_file_idx(clang::SourceLocation loc) const {
        if (loc.isValid()) {
            const auto &sm = pp.getSourceManager();
            if (auto fe = sm.getFileEntryRefForID(sm.getFileID(sm.getSpellingLoc(loc)))) {
                auto it = file_index.find(fid_of(*fe));
                if (it != file_index.end()) return it->second;
            }
        }
        return file_stack.empty() ? -1 : (int)file_stack.back();
    }
    void record_tested(clang::SourceLocation loc, const clang::Token &tok) {
        if (!in_synth_body || !tok.getIdentifierInfo()) return;
        int fi = loc_file_idx(loc);
        if (fi >= 0) tested_macros.push_back({hash_str(tok.getIdentifierInfo()->getName()), (uint16_t)fi});
    }
    void record_expr(clang::SourceLocation loc, clang::SourceRange range) {
        if (!in_synth_body) return;
        int fi = loc_file_idx(loc);
        if (fi < 0) return;
        tmp_ids.clear();
        collect_range_ids(pp, range, tmp_ids);
        for (uint64_t h : tmp_ids) tested_macros.push_back({h, (uint16_t)fi});
    }

public:
    bool clean = true;
    const char *clean_why = nullptr;
    std::vector<FileVer> files;
    std::vector<FileEdge> file_edges;
    std::vector<uint64_t> initial_macros;
    std::vector<IncludeLookup> lookups;
    std::vector<FileMacro> tested_macros;
    std::vector<DefinedMacro> defined_macros;
    std::vector<IdentBucket> pch_idents;

    int find_file(FileId id) const {
        auto it = file_index.find(id);
        return it != file_index.end() ? (int)it->second : -1;
    }
    void check_forced_decl(clang::SourceLocation loc) {
        const auto &sm = pp.getSourceManager();
        if (forced_after_push_files.contains(sm.getFileID(sm.getExpansionLoc(loc))))
            mark_dirty("forced_decl_after_push");
    }
    PchBuildCallbacks(clang::Preprocessor &pp, std::string cwd,
                      const std::unordered_set<FileId, FileIdHash> &parent_files,
                      llvm::ArrayRef<std::string> forced_after_push)
        : pp(pp), cwd(std::move(cwd)), parent_files(parent_files), forced_after_push(forced_after_push) {}

    void FileChanged(clang::SourceLocation loc, FileChangeReason reason,
                     clang::SrcMgr::CharacteristicKind, clang::FileID) override {
        const auto &sm = pp.getSourceManager();
        if (reason == EnterFile) {
            auto fid = sm.getFileID(loc);
            if (!in_synth_body) {
                if (in_forced_after_push && !is_synth(fid))
                    forced_after_push_files.insert(fid);
                return;
            }
            if (is_synth(fid)) return;
            uint8_t pushed = 0;
            if (auto fe = sm.getFileEntryRefForID(fid)) {
                int idx = ensure_file(*fe);
                if (idx >= 0) { file_stack.push_back((uint16_t)idx); local_defs.emplace_back(); pushed = 1; }
            }
            pushed_stack.push_back(pushed);
        } else if (reason == ExitFile && in_synth_body && !pushed_stack.empty()) {
            if (pushed_stack.back() && !file_stack.empty()) {
                file_stack.pop_back();
                local_defs.pop_back();
            }
            pushed_stack.pop_back();
        }
    }

    void InclusionDirective(clang::SourceLocation hash_loc, const clang::Token &inc_tok,
                            llvm::StringRef file_name, bool is_angled, clang::CharSourceRange,
                            clang::OptionalFileEntryRef file, llvm::StringRef search_path,
                            llvm::StringRef, const clang::Module *, bool module_imported,
                            clang::SrcMgr::CharacteristicKind) override {
        if (module_imported) { clean = false; return; }
        const auto &sm = pp.getSourceManager();
        auto inc_fid = sm.getFileID(sm.getSpellingLoc(hash_loc));
        // Clang emits forced includes in its predefines buffer. Nested includes
        // inherit this state until the next command-line include or synth root.
        if (!in_synth_body && inc_fid == pp.getPredefinesFileID())
            in_forced_after_push = llvm::is_contained(forced_after_push, file_name);
        if (is_synth(inc_fid)) {
            if (!in_synth_body) {
                in_synth_body = true;
                for (const auto &m : pp.macros())
                    if (m.second.getLatest() && m.second.getLatest()->isDefined()) {
                        uint64_t h = hash_str(m.first->getName());
                        initial_macros.push_back(h);
                        initial_set.insert(h);
                    }
            }
            return;
        }
        if (!in_synth_body || !file) return;
        // `#include_next` in an absolute-path synthetic root has no CurDir and re-enters
        // the first search dir (silently skipping the wrapped header via its include guard).
        // Note: Clang may pass empty search_path when skipping an already-guarded header.
        bool is_next = inc_tok.getIdentifierInfo() && inc_tok.getIdentifierInfo()->getName() == "include_next";
        if (is_next) {
            if (pushed_stack.size() <= 1) { mark_dirty("include_next_root"); return; }
            if (auto cur_fe = sm.getFileEntryRefForID(inc_fid)) {
                FileId cfid = fid_of(*cur_fe);
                if (fid_of(*file) == cfid) { mark_dirty("include_next_self"); return; }
                include_next_files.insert(cfid);
            }
        }
        int from_idx = -1;
        if (auto inc_fe = sm.getFileEntryRefForID(inc_fid)) {
            auto it = file_index.find(fid_of(*inc_fe));
            if (it != file_index.end()) from_idx = it->second;
            if (!search_path.empty()) {
                bool rel = !is_angled && !is_next &&
                    normalize_path(cwd, search_path) ==
                    normalize_path(cwd, llvm::sys::path::parent_path(inc_fe->getName()));
                if (!rel) {
                    std::string sp = normalize_path(cwd, search_path);
                    uint8_t flags = (is_angled ? 1u : 0u) | (is_next ? 2u : 0u);
                    auto key = std::make_tuple(file_name.str(), sp, flags);
                    if (seen_lookups.insert(key).second)
                        lookups.push_back({file_name.str(), std::move(sp), fid_of(*file), flags});
                }
            }
        }
        int to_idx = ensure_file(*file);
        if (from_idx >= 0 && to_idx >= 0 && from_idx != to_idx)
            file_edges.push_back({(uint16_t)from_idx, (uint16_t)to_idx});
    }

    void MacroExpands(const clang::Token &tok, const clang::MacroDefinition &def,
                      clang::SourceRange, const clang::MacroArgs *) override {
        if (!in_synth_body) return;
        if (auto *mi = def.getMacroInfo(); mi && mi->isBuiltinMacro()) {
            llvm::StringRef name = tok.getIdentifierInfo()->getName();
            if (name == "__DATE__" || name == "__TIME__" || name == "__TIMESTAMP__" ||
                name == "__BASE_FILE__")
                clean = false;
        }
    }
    void MacroDefined(const clang::Token &tok, const clang::MacroDirective *md) override {
        if (!in_synth_body || !tok.getIdentifierInfo()) return;
        int fi = loc_file_idx(tok.getLocation());
        if (fi < 0) return;
        uint64_t h = hash_str(tok.getIdentifierInfo()->getName());
        if (!local_defs.empty()) local_defs.back().insert(h);
        defined_macros.push_back({h, macro_body_hash(pp, tok, md), (uint16_t)fi, 0});
    }
    void MacroUndefined(const clang::Token &tok, const clang::MacroDefinition &,
                        const clang::MacroDirective *) override {
        if (!in_synth_body || !tok.getIdentifierInfo()) return;
        int fi = loc_file_idx(tok.getLocation());
        if (fi < 0) return;
        uint64_t h = hash_str(tok.getIdentifierInfo()->getName());
        bool self_scoped = !local_defs.empty() && local_defs.back().erase(h) > 0 && !initial_set.count(h);
        if (!self_scoped) tested_macros.push_back({h, (uint16_t)fi});
        defined_macros.push_back({h, 0, (uint16_t)fi, 1});
    }
    void Defined(const clang::Token &t, const clang::MacroDefinition &, clang::SourceRange) override {
        record_tested(t.getLocation(), t);
    }
    void Ifdef(clang::SourceLocation l, const clang::Token &t, const clang::MacroDefinition &) override {
        record_tested(l, t);
    }
    void Ifndef(clang::SourceLocation l, const clang::Token &t, const clang::MacroDefinition &) override {
        record_tested(l, t);
    }
    void Elifdef(clang::SourceLocation l, const clang::Token &t, const clang::MacroDefinition &) override {
        record_tested(l, t);
    }
    void Elifndef(clang::SourceLocation l, const clang::Token &t, const clang::MacroDefinition &) override {
        record_tested(l, t);
    }
    void If(clang::SourceLocation l, clang::SourceRange r, ConditionValueKind) override { record_expr(l, r); }
    void Elif(clang::SourceLocation l, clang::SourceRange r, ConditionValueKind, clang::SourceLocation) override {
        record_expr(l, r);
    }
    void PragmaDirective(clang::SourceLocation loc, clang::PragmaIntroducerKind) override {
        const auto &sm = pp.getSourceManager();
        if (!in_synth_body && !is_synth(sm.getFileID(sm.getSpellingLoc(loc)))) return;
        uint8_t mode = 0;
        int d = parse_gcc_visibility_pragma(sm, loc, mode);
        if (d > 0) { ++vis_depth; vis_stack.push_back(mode); }
        else if (d < 0) { --vis_depth; if (!vis_stack.empty()) vis_stack.pop_back(); }
    }
    void moduleImport(clang::SourceLocation, clang::ModuleIdPath, const clang::Module *) override {
        clean = false;
    }
    void EndOfMainFile() override {
        if (vis_depth != 0) clean = false;
        const auto &hs = pp.getHeaderSearchInfo();
        auto &fm = pp.getFileManager();
        for (auto &lk : lookups)
            if (include_next_files.count(lk.target)) lk.is_angled |= 4u;
        for (size_t i = 0; i < files.size() && i < file_refs.size(); ++i) {
            files[i].guarded = hs.isFileMultipleIncludeGuarded(file_refs[i]) ? 1 : 0;
            if (auto buf = fm.getBufferForFile(file_refs[i]))
                files[i].vis_sensitive = has_tokens_at_entry_visibility((*buf)->getBuffer()) ? 1 : 0;
        }
        // Keep only macros exported at EOF or modifying initial_macros (drops transient X-macros).
        std::unordered_set<uint64_t> exported;
        for (const auto &m : pp.macros())
            if (m.second.getLatest() && m.second.getLatest()->isDefined())
                exported.insert(hash_str(m.first->getName()));
        std::vector<DefinedMacro> kept;
        kept.reserve(defined_macros.size());
        for (const auto &dm : defined_macros)
            if (exported.count(dm.hash) || initial_set.count(dm.hash)) kept.push_back(dm);
        defined_macros.swap(kept);
        // Map every live non-conditional identifier/keyword to its 64-bucket file mask so
        // consumer symbol-renaming macros (e.g. `#define Foo __Foo` before declaring Foo)
        // bypass unseen headers without false positives on `#if`-only or already-seen ones.
        const auto &idents = pp.getIdentifierTable();
        std::unordered_map<uint64_t, uint64_t> ident_map;
        ident_map.reserve(idents.size());
        bool any_paste = false;
        for (size_t i = 0; i < files.size() && i < file_refs.size(); ++i) {
            auto buf = fm.getBufferForFile(file_refs[i]);
            if (!buf) continue;
            llvm::StringRef src = (*buf)->getBuffer();
            if (src.empty()) continue;
            uint64_t bit = file_bucket_bit(i, files.size());
            clang::Lexer lex(clang::SourceLocation(), pp.getLangOpts(),
                             src.begin(), src.begin(), src.end());
            clang::Token tok;
            bool skip_dir = false;
            for (;;) {
                bool at_end = lex.LexFromRawLexer(tok);
                if (tok.is(clang::tok::eof)) break;
                if (tok.isAtStartOfLine()) {
                    skip_dir = false;
                    if (tok.is(clang::tok::hash)) {
                        if (at_end) break;
                        at_end = lex.LexFromRawLexer(tok);
                        if (tok.is(clang::tok::eof)) break;
                        if (!tok.isAtStartOfLine() && tok.is(clang::tok::raw_identifier)) {
                            llvm::StringRef kw = tok.getRawIdentifier();
                            if (kw == "if" || kw == "ifdef" || kw == "ifndef" || kw == "elif" ||
                                kw == "elifdef" || kw == "elifndef" || kw == "undef" ||
                                kw == "include" || kw == "include_next" || kw == "else" ||
                                kw == "endif" || kw == "error" || kw == "warning" || kw == "line")
                                skip_dir = true;
                        }
                        if (at_end) break;
                        continue;
                    }
                }
                if (!skip_dir) {
                    if (tok.is(clang::tok::hashhash)) any_paste = true;
                    else if (tok.is(clang::tok::raw_identifier)) {
                        llvm::StringRef raw = tok.getRawIdentifier();
                        if (idents.find(raw) != idents.end()) ident_map[hash_str(raw)] |= bit;
                    }
                }
                if (at_end) break;
            }
        }
        if (any_paste) {
            std::unordered_set<uint64_t> tested_set;
            tested_set.reserve(tested_macros.size());
            for (const auto &tm : tested_macros) tested_set.insert(tm.hash);
            for (const auto &kv : idents) {
                if (kv.second->getTokenID() != clang::tok::identifier ||
                    kv.second->getBuiltinID() != 0 ||
                    kv.second->getObjCKeywordID() != clang::tok::objc_not_keyword)
                    continue;
                uint64_t h = hash_str(kv.getKey());
                if (!ident_map.count(h) && !tested_set.count(h) && !initial_set.count(h))
                    ident_map[h] = ~0ULL;
            }
        }
        pch_idents.reserve(ident_map.size());
        for (const auto &kv : ident_map) pch_idents.push_back({kv.first, kv.second});
    }
};

class ObservedGeneratePCHAction final : public clang::GeneratePCHAction {
    std::string cwd;
    const std::unordered_set<FileId, FileIdHash> &parent_files;
    llvm::ArrayRef<std::string> forced_after_push;
public:
    PchBuildCallbacks *callbacks = nullptr;
    ObservedGeneratePCHAction(std::string cwd, const std::unordered_set<FileId, FileIdHash> &parent_files,
                              llvm::ArrayRef<std::string> forced_after_push)
        : cwd(std::move(cwd)), parent_files(parent_files), forced_after_push(forced_after_push) {}
    bool BeginSourceFileAction(clang::CompilerInstance &ci) override {
        if (!clang::GeneratePCHAction::BeginSourceFileAction(ci)) return false;
        auto cb = std::make_unique<PchBuildCallbacks>(ci.getPreprocessor(), cwd, parent_files, forced_after_push);
        callbacks = cb.get();
        ci.getPreprocessor().addPPCallbacks(std::move(cb));
        return true;
    }
    void EndSourceFileAction() override {
        // Headers declaring only linkage-free aliases (typedef/using/static_assert, e.g. <cstdint>)
        // cannot change symbol visibility under ambient #pragma GCC visibility push(...).
        auto &ci = getCompilerInstance();
        if (callbacks && callbacks->clean && !callbacks->files.empty() && ci.hasASTContext()) {
            const auto &sm = ci.getSourceManager();
            size_t nf = callbacks->files.size();
            std::vector<uint8_t> vis_decl(nf, 0);
            auto mark_loc = [&](clang::SourceLocation loc) {
                if (loc.isInvalid()) return;
                auto fid = sm.getFileID(loc);
                if (auto fe = sm.getFileEntryRefForID(fid)) {
                    int idx = callbacks->find_file(fid_of(*fe));
                    if (idx >= 0) vis_decl[(size_t)idx] = 1;
                }
            };
            std::vector<const clang::DeclContext *> stack{ci.getASTContext().getTranslationUnitDecl()};
            while (!stack.empty()) {
                const clang::DeclContext *dc = stack.back();
                stack.pop_back();
                for (const clang::Decl *d : dc->decls()) {
                    if (d->isFromASTFile() || d->isImplicit()) continue;
                    if (llvm::isa<clang::EmptyDecl, clang::StaticAssertDecl, clang::TypedefNameDecl,
                                  clang::UsingDecl, clang::UsingShadowDecl, clang::UsingDirectiveDecl,
                                  clang::NamespaceAliasDecl, clang::PragmaCommentDecl,
                                  clang::PragmaDetectMismatchDecl>(d))
                        continue;
                    clang::SourceLocation loc = d->getLocation();
                    callbacks->check_forced_decl(loc);
                    if (llvm::isa<clang::NamespaceDecl, clang::LinkageSpecDecl, clang::ExternCContextDecl>(d)) {
                        stack.push_back(llvm::cast<clang::DeclContext>(d));
                        continue;
                    }
                    mark_loc(sm.getExpansionLoc(loc));
                    mark_loc(sm.getSpellingLoc(loc));
                }
            }
            std::vector<std::vector<uint16_t>> rev(nf);
            for (const auto &e : callbacks->file_edges)
                if (e.from < nf && e.to < nf) rev[e.to].push_back(e.from);
            std::vector<uint16_t> q;
            for (size_t i = 0; i < nf; ++i) if (vis_decl[i]) q.push_back((uint16_t)i);
            for (size_t qi = 0; qi < q.size(); ++qi) {
                for (uint16_t p : rev[q[qi]]) {
                    if (!vis_decl[p] && callbacks->files[p].vis_sensitive) {
                        vis_decl[p] = 1;
                        q.push_back(p);
                    }
                }
            }
            for (size_t i = 0; i < nf; ++i)
                if (!vis_decl[i]) callbacks->files[i].vis_sensitive = 0;
        }
        clang::GeneratePCHAction::EndSourceFileAction();
    }
};

// --- Sound consumer verifier backed by Clang's real Preprocessor (with PCH loaded) ---
// By strong induction on the preprocessor event stream, if no non-PCH directive or
// macro expansion observes/mutates an unseen PCH-exported macro, every guarded PCH
// header is reached at brace depth 0 with matching visibility and zero dirty macros
// in its tested set, and every root header is reached, then preprocessing with the
// PCH is identical to preprocessing without it (and zero phantom headers enter .d).

class VerifyPchCallbacks final : public clang::PPCallbacks {
    clang::Preprocessor &pp;
    const MetaData &m;
    std::unordered_map<FileId, uint16_t, FileIdHash> pch_idx;
    std::vector<int16_t> file_to_root;
    std::vector<std::vector<uint16_t>> adj;
    std::vector<std::pair<size_t, size_t>> tested_range;
    std::vector<std::vector<uint32_t>> def_by_file;
    struct MacroInfoSummary { uint32_t unseen = 0; uint64_t val_hash = 0; bool unique_val = true; };
    std::unordered_map<uint64_t, MacroInfoSummary> pch_macros;
    std::unordered_set<uint64_t> all_tested, initial_set, active_macros, dirty;
    std::unordered_map<uint64_t, uint64_t> dirty_idents;
    std::unordered_map<uint64_t, std::string> dirty_names;
    std::vector<uint8_t> file_seen, root_seen, vis_stack;
    std::vector<uint16_t> bfs;
    std::vector<uint64_t> tmp_ids;
    bool main_started = false;
    bool pending_pragma = false, pragma_tainted = false, pack_nondefault = false;
    int push_macro_depth = 0;
    struct PackEntry { std::string id; uint8_t prev; };
    std::vector<PackEntry> pack_stack;
    std::string pending_pragma_text, tainted_pragma_text;
    uint8_t base_vis;

    bool in_main_phase(clang::SourceLocation loc) const {
        if (!main_started || loc.isInvalid()) return false;
        const auto &sm = pp.getSourceManager();
        auto sl = sm.getSpellingLoc(loc);
        return !sm.isWrittenInBuiltinFile(sl) && !sm.isWrittenInCommandLineFile(sl);
    }
    uint8_t cur_vis() const { return vis_stack.empty() ? base_vis : vis_stack.back(); }

    uint64_t pch_ident_buckets(uint64_t h) const {
        auto it = std::lower_bound(m.pch_idents.begin(), m.pch_idents.end(), IdentBucket{h, 0});
        return (it != m.pch_idents.end() && it->hash == h) ? it->buckets : 0ULL;
    }
    const MacroInfoSummary *unseen_macro(uint64_t h) const {
        if (active_macros.count(h)) return nullptr;
        auto it = pch_macros.find(h);
        return (it != pch_macros.end() && it->second.unseen > 0) ? &it->second : nullptr;
    }

    bool file_tests(uint16_t fi, uint64_t h) const {
        auto [b, e] = tested_range[fi];
        return b != e && std::binary_search(m.tested_macros.begin() + (ptrdiff_t)b,
                                            m.tested_macros.begin() + (ptrdiff_t)e,
                                            FileMacro{h, fi});
    }

    // Detect `#ifndef M / #define M <same_val> / #endif` skipped when M is already in PCH.
    bool is_idempotent_ifndef(clang::SourceLocation ifndef_loc, llvm::StringRef name,
                              const MacroInfoSummary &ms) const {
        if (!ms.unique_val) return false;
        const auto &sm = pp.getSourceManager();
        bool inv = false;
        const char *p = sm.getCharacterData(sm.getSpellingLoc(ifndef_loc), &inv);
        if (inv || !p) return false;
        const char *nl1 = strchr(p, '\n');
        if (!nl1) return false;
        llvm::StringRef rest(nl1 + 1);
        auto next_line = [&]() -> std::optional<llvm::StringRef> {
            while (!rest.empty()) {
                size_t nl = rest.find('\n');
                llvm::StringRef line = (nl == llvm::StringRef::npos ? rest : rest.take_front(nl)).trim(" \t\r");
                rest = nl == llvm::StringRef::npos ? llvm::StringRef() : rest.drop_front(nl + 1);
                if (!line.empty() && !line.starts_with("//")) return line;
            }
            return std::nullopt;
        };
        auto l1 = next_line(), l2 = next_line();
        if (!l1 || !l2) return false;
        if (!l1->consume_front("#")) return false;
        *l1 = l1->ltrim(" \t");
        if (!l1->consume_front("define") || l1->empty() || ((*l1)[0] != ' ' && (*l1)[0] != '\t')) return false;
        *l1 = l1->ltrim(" \t");
        if (!l1->consume_front(name)) return false;
        if (!l1->empty() && is_ident_cont((*l1)[0])) return false;
        if (hash_macro_body(*l1) != ms.val_hash) return false;
        if (!l2->consume_front("#")) return false;
        *l2 = l2->ltrim(" \t");
        return l2->starts_with("endif");
    }

    void fail(const char *why, clang::SourceLocation loc, llvm::StringRef macro = {}) {
        if (aborted) return;
        aborted = true;
        abort_why = why;
        if (verbose()) {
            abort_macro = macro.str();
            if (loc.isValid()) {
                const auto &sm = pp.getSourceManager();
                if (auto fe = sm.getFileEntryRefForID(sm.getFileID(sm.getSpellingLoc(loc))))
                    abort_file = fe->getName().str();
            }
        }
    }

    void enter_pch(uint16_t root_fi, clang::SourceLocation loc) {
        if (!file_seen[root_fi]) {
            if (brace_depth != 0) { fail("non_global", loc, m.files[root_fi].path); return; }
            if (m.files[root_fi].vis_sensitive && m.files[root_fi].vis_mode != cur_vis()) {
                fail("vis_mismatch", loc, m.files[root_fi].path);
                return;
            }
            if (pending_pragma) { pragma_tainted = true; tainted_pragma_text = pending_pragma_text; pending_pragma = false; }
            if (pragma_tainted || pack_nondefault || !pack_stack.empty() || push_macro_depth != 0) {
                fail("pragma", loc, pragma_tainted ? tainted_pragma_text :
                     (pack_nondefault || !pack_stack.empty() ? "pack" : "push_macro"));
                return;
            }
        }
        bfs.clear();
        if (!file_seen[root_fi]) bfs.push_back(root_fi);
        for (size_t q = 0; q < bfs.size(); ++q) {
            uint16_t fi = bfs[q];
            if (file_seen[fi]) continue;
            for (uint64_t dm : dirty) {
                if (file_tests(fi, dm)) {
                    auto ni = dirty_names.find(dm);
                    fail("def_tested", loc, ni != dirty_names.end() ? ni->second : std::string());
                    return;
                }
            }
            if (!dirty_idents.empty()) {
                uint64_t fbit = file_bucket_bit(fi, m.files.size());
                for (const auto &kv : dirty_idents) {
                    if (kv.second & fbit) {
                        auto ni = dirty_names.find(kv.first);
                        fail("def_ident", loc, ni != dirty_names.end() ? ni->second : std::string());
                        return;
                    }
                }
            }
            file_seen[fi] = 1;
            int16_t ri = file_to_root[fi];
            if (ri >= 0 && !root_seen[(size_t)ri]) { root_seen[(size_t)ri] = 1; --remaining; }
            for (uint32_t di : def_by_file[fi]) {
                const auto &dm = m.defined_macros[di];
                if (!dm.is_undef) {
                    active_macros.insert(dm.hash);
                    auto it = pch_macros.find(dm.hash);
                    if (it != pch_macros.end() && it->second.unseen > 0) --it->second.unseen;
                } else {
                    active_macros.erase(dm.hash);
                }
            }
            for (uint16_t nxt : adj[fi])
                if (!file_seen[nxt]) bfs.push_back(nxt);
        }
    }

    void check_test_tok(clang::SourceLocation loc, const clang::Token &tok, bool is_ifndef) {
        if (aborted || remaining == 0 || !in_main_phase(loc) || !tok.getIdentifierInfo()) return;
        llvm::StringRef name = tok.getIdentifierInfo()->getName();
        uint64_t h = hash_str(name);
        if (const auto *ms = unseen_macro(h)) {
            if (is_ifndef && is_idempotent_ifndef(loc, name, *ms)) return;
            fail(is_ifndef ? "ifndef_unseen" : "test_unseen", loc, name);
        }
    }

    void check_expr(clang::SourceLocation loc, clang::SourceRange range) {
        if (aborted || remaining == 0 || !in_main_phase(loc)) return;
        tmp_ids.clear();
        collect_range_ids(pp, range, tmp_ids);
        for (uint64_t h : tmp_ids) {
            if (unseen_macro(h)) { fail("expr_unseen", loc); return; }
        }
    }

public:
    int brace_depth = 0;
    size_t remaining = 0;
    bool aborted = false;
    const char *abort_why = nullptr;
    std::string abort_file, abort_macro;

    VerifyPchCallbacks(clang::Preprocessor &pp, const MetaData &m, uint8_t base_vis)
        : pp(pp), m(m), file_to_root(m.files.size(), -1),
          adj(m.files.size()), tested_range(m.files.size(), {0, 0}), def_by_file(m.files.size()),
          initial_set(m.initial_macros.begin(), m.initial_macros.end()),
          active_macros(m.initial_macros.begin(), m.initial_macros.end()),
          file_seen(m.files.size(), 0), root_seen(m.root_ids.size(), 0),
          vis_stack{base_vis}, base_vis(base_vis), remaining(m.root_ids.size()) {
        const size_t nf = m.files.size();
        pch_idx.reserve(nf);
        for (size_t i = 0; i < nf; ++i) pch_idx.emplace(m.files[i].id, (uint16_t)i);
        for (size_t i = 0; i < m.root_ids.size(); ++i)
            if (auto it = pch_idx.find(m.root_ids[i]); it != pch_idx.end())
                file_to_root[it->second] = (int16_t)i;
        for (const auto &e : m.file_edges)
            if (e.from < nf && e.to < nf) adj[e.from].push_back(e.to);
        for (size_t i = 0; i < m.tested_macros.size(); ) {
            uint16_t fi = m.tested_macros[i].file_idx;
            size_t j = i;
            while (j < m.tested_macros.size() && m.tested_macros[j].file_idx == fi) ++j;
            if (fi < nf) tested_range[fi] = {i, j};
            i = j;
        }
        all_tested.reserve(m.tested_macros.size() / 2 + 16);
        for (const auto &tm : m.tested_macros) all_tested.insert(tm.hash);
        pch_macros.reserve(m.defined_macros.size());
        for (size_t i = 0; i < m.defined_macros.size(); ++i) {
            const auto &dm = m.defined_macros[i];
            if (dm.file_idx >= nf) continue;
            def_by_file[dm.file_idx].push_back((uint32_t)i);
            auto &ms = pch_macros[dm.hash];
            if (!dm.is_undef) {
                if (ms.unseen == 0) ms.val_hash = dm.val_hash;
                else if (ms.val_hash != dm.val_hash) ms.unique_val = false;
                ++ms.unseen;
            } else {
                ms.unique_val = false;
            }
        }
    }

    void FileChanged(clang::SourceLocation loc, FileChangeReason reason,
                     clang::SrcMgr::CharacteristicKind, clang::FileID prev_fid) override {
        if (aborted) return;
        const auto &sm = pp.getSourceManager();
        if (reason == ExitFile && !main_started && sm.getFileID(loc) == sm.getMainFileID() &&
            prev_fid.isValid()) {
            // Exited <command line> (including all forced -includes) into the real main file.
            main_started = true;
        }
    }

    void InclusionDirective(clang::SourceLocation hash_loc, const clang::Token &,
                            llvm::StringRef, bool, clang::CharSourceRange,
                            clang::OptionalFileEntryRef file, llvm::StringRef, llvm::StringRef,
                            const clang::Module *, bool module_imported,
                            clang::SrcMgr::CharacteristicKind) override {
        if (aborted) return;
        if (module_imported) { fail("module_import", hash_loc); return; }
        const auto &sm = pp.getSourceManager();
        if (!main_started && sm.getFileID(sm.getSpellingLoc(hash_loc)) == sm.getMainFileID())
            main_started = true;
        if (!main_started || !file) return;
        FileId id = fid_of(*file);
        if (auto it = pch_idx.find(id); it != pch_idx.end() && m.files[it->second].guarded)
            enter_pch(it->second, hash_loc);
    }

    void MacroExpands(const clang::Token &tok, const clang::MacroDefinition &,
                      clang::SourceRange, const clang::MacroArgs *) override {
        if (aborted || remaining == 0 || !in_main_phase(tok.getLocation()) || !tok.getIdentifierInfo())
            return;
        llvm::StringRef name = tok.getIdentifierInfo()->getName();
        if (unseen_macro(hash_str(name))) fail("expand_unseen", tok.getLocation(), name);
    }

    void MacroDefined(const clang::Token &tok, const clang::MacroDirective *md) override {
        if (aborted || remaining == 0 || !in_main_phase(tok.getLocation()) || !tok.getIdentifierInfo())
            return;
        llvm::StringRef name = tok.getIdentifierInfo()->getName();
        uint64_t h = hash_str(name);
        if (unseen_macro(h)) { fail("def_unseen", tok.getLocation(), name); return; }
        // Identical redefinition of an already-active macro is a preprocessor no-op.
        if (md && md->getMacroInfo() && md->getPrevious() && md->getPrevious()->isDefined() &&
            md->getPrevious()->getMacroInfo() &&
            md->getMacroInfo()->isIdenticalTo(*md->getPrevious()->getMacroInfo(), pp, true))
            return;
        bool tested = all_tested.count(h) != 0;
        uint64_t buckets = pch_ident_buckets(h);
        if (tested || buckets) {
            if (tested) dirty.insert(h);
            if (buckets) dirty_idents[h] = buckets;
            if (verbose()) dirty_names[h] = name.str();
        }
    }

    void MacroUndefined(const clang::Token &tok, const clang::MacroDefinition &md,
                        const clang::MacroDirective *) override {
        if (aborted || remaining == 0 || !in_main_phase(tok.getLocation()) || !tok.getIdentifierInfo())
            return;
        llvm::StringRef name = tok.getIdentifierInfo()->getName();
        uint64_t h = hash_str(name);
        if (!initial_set.count(h) && !active_macros.count(h) && !pch_macros.count(h)) {
            dirty.erase(h);
            dirty_idents.erase(h);
            return;
        }
        // #undef of an already-undefined macro is a preprocessor no-op.
        if (!md.getMacroInfo() && !dirty.count(h) && !dirty_idents.count(h) &&
            !active_macros.count(h) && !unseen_macro(h))
            return;
        if (unseen_macro(h)) { fail("undef_unseen", tok.getLocation(), name); return; }
        if (all_tested.count(h)) {
            dirty.insert(h);
            if (verbose()) dirty_names[h] = name.str();
        }
    }

    void Defined(const clang::Token &t, const clang::MacroDefinition &, clang::SourceRange) override {
        check_test_tok(t.getLocation(), t, false);
    }
    void Ifdef(clang::SourceLocation l, const clang::Token &t, const clang::MacroDefinition &) override {
        check_test_tok(l, t, false);
    }
    void Ifndef(clang::SourceLocation l, const clang::Token &t, const clang::MacroDefinition &) override {
        check_test_tok(l, t, true);
    }
    void Elifdef(clang::SourceLocation l, const clang::Token &t, const clang::MacroDefinition &) override {
        check_test_tok(l, t, false);
    }
    void Elifndef(clang::SourceLocation l, const clang::Token &t, const clang::MacroDefinition &) override {
        check_test_tok(l, t, true);
    }
    void If(clang::SourceLocation l, clang::SourceRange r, ConditionValueKind) override { check_expr(l, r); }
    void Elif(clang::SourceLocation l, clang::SourceRange r, ConditionValueKind, clang::SourceLocation) override {
        check_expr(l, r);
    }
    void PragmaDirective(clang::SourceLocation loc, clang::PragmaIntroducerKind intro) override {
        if (aborted) return;
        if (pending_pragma) { pragma_tainted = true; tainted_pragma_text = pending_pragma_text; pending_pragma = false; }
        uint8_t mode = 0;
        int d = parse_gcc_visibility_pragma(pp.getSourceManager(), loc, mode);
        if (d > 0) { vis_stack.push_back(mode); return; }
        if (d < 0) { if (vis_stack.size() > 1) vis_stack.pop_back(); return; }
        if (remaining == 0 || !in_main_phase(loc)) return;
        std::string snip, pack_id;
        switch (classify_pragma(pp.getSourceManager(), loc, intro, verbose() ? &snip : nullptr, &pack_id)) {
        case PragmaKind::Benign: break;
        case PragmaKind::PushMacro: ++push_macro_depth; break;
        case PragmaKind::PopMacro:
            if (push_macro_depth > 0) --push_macro_depth;
            else { pragma_tainted = true; tainted_pragma_text = std::move(snip); }
            break;
        case PragmaKind::PushPack:
            pack_stack.push_back({std::move(pack_id), pack_nondefault ? (uint8_t)1 : (uint8_t)0}); break;
        case PragmaKind::PushPackSet:
            pack_stack.push_back({std::move(pack_id), pack_nondefault ? (uint8_t)1 : (uint8_t)0});
            pack_nondefault = true; break;
        case PragmaKind::PopPack:
            if (pack_id.empty()) {
                if (!pack_stack.empty()) { pack_nondefault = pack_stack.back().prev != 0; pack_stack.pop_back(); }
                else { pragma_tainted = true; tainted_pragma_text = std::move(snip); }
            } else {
                size_t pos = pack_stack.size();
                while (pos > 0 && pack_stack[pos - 1].id != pack_id) --pos;
                if (pos > 0) { pack_nondefault = pack_stack[pos - 1].prev != 0; pack_stack.resize(pos - 1); }
                else { pragma_tainted = true; tainted_pragma_text = std::move(snip); }
            }
            break;
        case PragmaKind::SetPack: pack_nondefault = true; break;
        case PragmaKind::ResetPack: pack_nondefault = false; break;
        case PragmaKind::Bad:
            pragma_tainted = true; tainted_pragma_text = std::move(snip); break;
        case PragmaKind::Unknown:
            pending_pragma = true; pending_pragma_text = std::move(snip); break;
        }
    }
    void PragmaDiagnosticPush(clang::SourceLocation, llvm::StringRef) override { pending_pragma = false; }
    void PragmaDiagnosticPop(clang::SourceLocation, llvm::StringRef) override { pending_pragma = false; }
    void PragmaDiagnostic(clang::SourceLocation, llvm::StringRef, clang::diag::Severity sev, llvm::StringRef) override {
        if (sev == clang::diag::Severity::Ignored || sev == clang::diag::Severity::Warning ||
            sev == clang::diag::Severity::Remark) pending_pragma = false;
        else { pragma_tainted = true; pending_pragma = false; }
    }
    void PragmaComment(clang::SourceLocation, const clang::IdentifierInfo *, llvm::StringRef) override { pending_pragma = false; }
    void PragmaMark(clang::SourceLocation, llvm::StringRef) override { pending_pragma = false; }
    void PragmaMessage(clang::SourceLocation, llvm::StringRef, PragmaMessageKind, llvm::StringRef) override { pending_pragma = false; }
    void PragmaWarning(clang::SourceLocation, PragmaWarningSpecifier, llvm::ArrayRef<int>) override { pending_pragma = false; }
    void PragmaWarningPush(clang::SourceLocation, int) override { pending_pragma = false; }
    void PragmaWarningPop(clang::SourceLocation) override { pending_pragma = false; }
    void moduleImport(clang::SourceLocation l, clang::ModuleIdPath, const clang::Module *) override {
        fail("module_import", l);
    }
};

class VerifyPchAction final : public clang::PreprocessorFrontendAction {
    const MetaData &m;
    std::string pch_path;
    uint8_t base_vis;
public:
    bool verified = false;
    const char *abort_why = nullptr;
    size_t remaining = 0;
    std::string abort_file, abort_macro;

    VerifyPchAction(const MetaData &m, std::string pch_path, uint8_t base_vis)
        : m(m), pch_path(std::move(pch_path)), base_vis(base_vis),
          remaining(m.root_ids.size()) {}

    void ExecuteAction() override {
        auto &ci = getCompilerInstance();
        auto &pp = ci.getPreprocessor();
        // PreprocessorFrontendAction does not auto-load ImplicitPCHInclude; attach ASTReader
        // explicitly (header stat freshness was already verified by verify_meta_files_and_search).
        ci.createASTContext();
        ci.createPCHExternalASTSource(pch_path, clang::DisableValidationForModuleKind::All,
                                      /*AllowPCHWithCompilerErrors=*/false, nullptr, false);
        if (ci.getDiagnostics().hasErrorOccurred()) { abort_why = "pch_load"; return; }
        auto cb_ptr = std::make_unique<VerifyPchCallbacks>(pp, m, base_vis);
        auto *cb = cb_ptr.get();
        pp.addPPCallbacks(std::move(cb_ptr));
        pp.EnterMainSourceFile();
        clang::Token tok;
        do {
            pp.Lex(tok);
            if (tok.is(clang::tok::l_brace)) ++cb->brace_depth;
            else if (tok.is(clang::tok::r_brace) && cb->brace_depth > 0) --cb->brace_depth;
        } while (tok.isNot(clang::tok::eof) && !cb->aborted && cb->remaining > 0);
        verified = !cb->aborted && cb->remaining == 0 && !ci.getDiagnostics().hasErrorOccurred();
        abort_why = cb->abort_why ? cb->abort_why
                  : ci.getDiagnostics().hasErrorOccurred() ? "pp_error" : "missing_roots";
        remaining = cb->remaining;
        abort_file = std::move(cb->abort_file);
        abort_macro = std::move(cb->abort_macro);
    }
};

// --- Lightweight observation collector for un-PCH'd / base-PCH'd TUs ---

class ObserveCallbacks final : public clang::PPCallbacks {
    clang::Preprocessor &pp;
    std::string cwd;
    std::unordered_set<FileId, FileIdHash> skip_ids;
    struct Frame { clang::FileID fid; int32_t obs_idx = -1; uint64_t enter_us = 0, child_us = 0; bool tainted = false; bool no_root = false; };
    std::vector<Frame> stack;
    std::unordered_map<FileId, int32_t, FileIdHash> seen;
    std::vector<uint8_t> vis_stack;
    bool main_entered = false, next_is_include_next = false;
    std::vector<ObsHeader> &out;

    uint8_t cur_vis() const {
        return vis_stack.empty() ? clang_vis_to_u8(pp.getLangOpts().getValueVisibilityMode()) : vis_stack.back();
    }
public:
    ObserveCallbacks(clang::Preprocessor &pp, std::string cwd,
                     std::unordered_set<FileId, FileIdHash> skip_ids, std::vector<ObsHeader> &out)
        : pp(pp), cwd(std::move(cwd)), skip_ids(std::move(skip_ids)), out(out) {}

    void FileChanged(clang::SourceLocation loc, FileChangeReason reason,
                     clang::SrcMgr::CharacteristicKind, clang::FileID) override {
        if (!main_entered) return;
        const auto &sm = pp.getSourceManager();
        uint64_t t = now_us();
        if (reason == EnterFile) {
            auto fid = sm.getFileID(loc);
            int32_t parent_obs = stack.empty() ? -1 : stack.back().obs_idx;
            int32_t idx = -1;
            if (auto fe = sm.getFileEntryRefForID(fid)) {
                FileId id = fid_of(*fe);
                if (!skip_ids.count(id) && !seen.count(id) && out.size() < kMaxMetaFiles) {
                    idx = (int32_t)out.size();
                    seen.emplace(id, idx);
                    out.push_back({normalize_path(cwd, fe->getName()), id, 0, parent_obs, cur_vis()});
                }
            }
            bool nr = next_is_include_next || (!stack.empty() && stack.back().no_root);
            next_is_include_next = false;
            stack.push_back({fid, idx, t, 0, false, nr});
        } else if (reason == ExitFile && stack.size() > 1) {
            Frame f = stack.back();
            stack.pop_back();
            uint64_t elapsed = t > f.enter_us ? t - f.enter_us : 0;
            uint64_t self = elapsed > f.child_us ? elapsed - f.child_us : 0;
            stack.back().child_us += elapsed;
            if (f.obs_idx >= 0) {
                auto fe = sm.getFileEntryRefForID(f.fid);
                if (fe && !f.tainted && pp.getHeaderSearchInfo().isFileMultipleIncludeGuarded(*fe)) {
                    out[(size_t)f.obs_idx].self_us = (uint32_t)std::min<uint64_t>(self, UINT32_MAX);
                    if (f.no_root) out[(size_t)f.obs_idx].vis_mode |= 0x80u;
                } else {
                    out[(size_t)f.obs_idx].id = {0, 0};
                }
            }
        }
    }
    void InclusionDirective(clang::SourceLocation hash_loc, const clang::Token &inc_tok,
                            llvm::StringRef, bool, clang::CharSourceRange,
                            clang::OptionalFileEntryRef, llvm::StringRef, llvm::StringRef,
                            const clang::Module *, bool module_imported,
                            clang::SrcMgr::CharacteristicKind) override {
        if (!main_entered) {
            const auto &sm = pp.getSourceManager();
            auto fid = sm.getFileID(sm.getSpellingLoc(hash_loc));
            if (fid == sm.getMainFileID()) {
                main_entered = true;
                stack.push_back({fid, -1, now_us(), 0, false, false});
            }
        }
        next_is_include_next = false;
        if (inc_tok.getIdentifierInfo() && inc_tok.getIdentifierInfo()->getName() == "include_next") {
            if (!stack.empty()) stack.back().no_root = true;
            next_is_include_next = true;
        }
        if (module_imported) for (auto &f : stack) f.tainted = true;
    }
    void PragmaDirective(clang::SourceLocation loc, clang::PragmaIntroducerKind) override {
        uint8_t mode = 0;
        int d = parse_gcc_visibility_pragma(pp.getSourceManager(), loc, mode);
        if (d > 0) vis_stack.push_back(mode);
        else if (d < 0 && !vis_stack.empty()) vis_stack.pop_back();
    }
    void moduleImport(clang::SourceLocation, clang::ModuleIdPath, const clang::Module *) override {
        for (auto &f : stack) f.tainted = true;
    }
    void MacroExpands(const clang::Token &tok, const clang::MacroDefinition &def,
                      clang::SourceRange, const clang::MacroArgs *) override {
        if (!main_entered || stack.empty()) return;
        if (auto *mi = def.getMacroInfo(); mi && mi->isBuiltinMacro()) {
            llvm::StringRef name = tok.getIdentifierInfo()->getName();
            if (name == "__DATE__" || name == "__TIME__" || name == "__TIMESTAMP__" ||
                name == "__BASE_FILE__")
                for (auto &f : stack) f.tainted = true;
        }
    }
    void EndOfMainFile() override {
        std::vector<int32_t> remap(out.size(), -1);
        std::vector<ObsHeader> compact;
        compact.reserve(out.size());
        for (size_t i = 0; i < out.size(); ++i) {
            if (!out[i].id.valid()) continue;
            int32_t p = out[i].parent_idx;
            while (p >= 0 && !out[(size_t)p].id.valid()) p = out[(size_t)p].parent_idx;
            remap[i] = (int32_t)compact.size();
            ObsHeader h = std::move(out[i]);
            h.parent_idx = p >= 0 ? remap[(size_t)p] : -1;
            compact.push_back(std::move(h));
        }
        out.swap(compact);
    }
};

class ObserverCollector final : public clang::DependencyCollector {
    std::string cwd;
    std::unordered_set<FileId, FileIdHash> skip_ids;
public:
    std::vector<ObsHeader> headers;
    ObserverCollector(std::string cwd, std::unordered_set<FileId, FileIdHash> skip_ids)
        : cwd(std::move(cwd)), skip_ids(std::move(skip_ids)) {}
    bool needSystemDependencies() override { return true; }
    void attachToPreprocessor(clang::Preprocessor &pp) override {
        pp.addPPCallbacks(std::make_unique<ObserveCallbacks>(pp, cwd, skip_ids, headers));
    }
};

// --- Per-compilation two-tier PCH session ---

class Session {
    clang::CompilerInstance &compiler;
    llvm::ArrayRef<const char *> cc1_args;
    std::string cwd, cache_root, cache_dir, main_file, base_key, sub_key, dir_key, sub_obs_stem, dir_obs_stem;
    RemoteBridge *remote = nullptr;
    llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> vfs;

    bool active = false, using_base = false, using_sub = false, using_dir = false;
    CacheLock base_pin, leaf_pin;
    std::string base_missed, sub_missed, dir_missed;
    uint64_t src_dir_hash = 0, src_file_hash = 0;
    std::optional<clang::Visibility> hoisted_vis;
    std::vector<size_t> hoisted_include_indices;
    std::vector<SearchDir> consumer_dirs;
    std::shared_ptr<ObserverCollector> observer;
    std::unordered_set<FileId, FileIdHash> base_file_ids;
    std::unordered_map<std::string, std::unordered_set<std::string>> dir_listing_cache;
    std::unordered_map<std::string, std::optional<FileId>> stat_id_cache;

    struct RootSpec { std::string path; FileId id; uint8_t vis_mode = 0; };

    static const char *ineligible_reason(const clang::CompilerInvocation &inv) {
        const auto &f = inv.getFrontendOpts();
        const auto &c = inv.getCodeGenOpts();
        const auto &p = inv.getPreprocessorOpts();
        const auto &d = inv.getDependencyOutputOpts();
        const auto &g = inv.getDiagnosticOpts();
        const auto &l = inv.getLangOpts();
        using Act = clang::frontend::ActionKind;
        if (f.ProgramAction != Act::EmitObj && f.ProgramAction != Act::EmitBC &&
            f.ProgramAction != Act::EmitAssembly && f.ProgramAction != Act::EmitLLVM &&
            f.ProgramAction != Act::EmitLLVMOnly) return "action";
        if (f.Inputs.size() != 1 || !f.Inputs[0].isFile()) return "inputs";
        auto kind = f.Inputs[0].getKind();
        if (kind.getLanguage() != clang::Language::C && kind.getLanguage() != clang::Language::CXX) return "lang";
        if (kind.isPreprocessed() || kind.getFormat() != clang::InputKind::Source) return "preproc";
        if (f.ShowHelp || f.ShowVersion || f.ShowStats || f.FixAndRecompile ||
            f.EmitSymbolGraph || !f.CodeCompletionAt.FileName.empty()) return "fe";
        if (!f.Plugins.empty() || !f.AddPluginActions.empty() || !f.ASTMergeFiles.empty()) return "plugin";
        if (!f.ModuleFiles.empty() || !f.ModuleMapFiles.empty() || (l.Modules && l.ImplicitModules) ||
            !l.CurrentModule.empty() || !inv.getHeaderSearchOpts().PrebuiltModulePaths.empty()) return "modules";
        if (l.AsmPreprocessor) return "asm";
        if (!inv.getHeaderSearchOpts().VFSOverlayFiles.empty()) return "vfs";
        if (!p.ImplicitPCHInclude.empty() || !p.ChainedIncludes.empty() || !p.MacroIncludes.empty() ||
            p.PCHWithHdrStop || p.PCHWithHdrStopCreate || !p.PCHThroughHeader.empty()) return "pch";
        if (!p.RemappedFiles.empty() || !p.RemappedFileBuffers.empty()) return "remap";
        if (!c.SaveTempsFilePrefix.empty()) return "savetemps";
        if (g.VerifyDiagnostics) return "verify";
        if (d.ShowHeaderIncludes || d.ShowIncludesDest != clang::ShowIncludesDestination::None ||
            !d.HeaderIncludeOutputFile.empty() || !d.DOTOutputFile.empty() ||
            !d.ModuleDependencyOutputDir.empty()) return "dep";
        return nullptr;
    }

    std::string resolve_cache_dir(llvm::StringRef explicit_root, llvm::StringRef client_id,
                                  std::string &quota_root_out) {
        std::string root;
        if (!explicit_root.empty())
            root = explicit_root.str() + "/distcc-pch-" + std::to_string((unsigned long)geteuid());
        else if (const char *env = getenv("DISTCC_PCH_DIR"); env && *env)
            root = env;
        else {
            const char *tmp = getenv("TMPDIR");
            root = std::string(tmp && *tmp ? tmp : "/tmp") + "/distcc-pch-" +
                   std::to_string((unsigned long)geteuid());
        }
        if (!ensure_private_dir(root)) return {};
        if (cache_budget_bytes(root) == 0) return {};
        quota_root_out = root;
        if (!client_id.empty()) {
            char hex[17];
            snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)hash_str(client_id));
            root += '/'; root += hex;
            if (!ensure_private_dir(root)) return {};
        }
        return root;
    }

    bool stat_file(const std::string &path, FileId &id, uint64_t &size, int64_t &mtime_ns) {
        if (remote && remote->stat_cached(path, id, size, mtime_ns)) return true;
        auto st = vfs->status(path);
        if (!st || !st->isRegularFile()) return false;
        auto u = st->getUniqueID();
        id = {u.getDevice(), u.getFile()};
        size = st->getSize();
        mtime_ns = timepoint_ns(st->getLastModificationTime());
        return true;
    }

    std::optional<FileId> quick_stat_id(const std::string &path) {
        auto it = stat_id_cache.find(path);
        if (it != stat_id_cache.end()) return it->second;
        FileId id; uint64_t sz = 0; int64_t mt = 0;
        if (stat_file(path, id, sz, mt)) return stat_id_cache.emplace(path, id).first->second;
        return stat_id_cache.emplace(path, std::nullopt).first->second;
    }

    bool dir_may_contain(const std::string &dir, llvm::StringRef spelling) {
        size_t slash = spelling.find('/');
        llvm::StringRef head = slash == llvm::StringRef::npos ? spelling : spelling.take_front(slash);
        if (head == "." || head == "..") return true;
        auto it = dir_listing_cache.find(dir);
        if (it == dir_listing_cache.end()) {
            std::error_code ec;
            auto di = vfs->dir_begin(dir, ec);
            if (ec) { dir_listing_cache.emplace(dir, std::unordered_set<std::string>{}); return false; }
            std::unordered_set<std::string> names;
            for (; !ec && di != llvm::vfs::directory_iterator(); di.increment(ec))
                names.insert(llvm::sys::path::filename(di->path()).str());
            if (ec) return true;
            it = dir_listing_cache.emplace(dir, std::move(names)).first;
        }
        return it->second.count(head.str()) > 0;
    }

    uint8_t effective_base_vis() const {
        return clang_vis_to_u8(compiler.getInvocation().getLangOpts().getValueVisibilityMode());
    }

    bool compute_keys() {
        const auto &inv = compiler.getInvocation();
        const auto &hs = inv.getHeaderSearchOpts();
        const auto &pp = inv.getPreprocessorOpts();
        consumer_dirs.clear();
        for (const auto &e : hs.UserEntries) {
            if (e.IsFramework) return false;
            consumer_dirs.push_back({normalize_path(cwd, e.Path), (uint8_t)e.Group});
        }
        std::vector<FileVer> forced_vers;
        for (size_t idx = 0; idx < pp.Includes.size(); ++idx) {
            std::string path;
            FileId id;
            uint64_t sz = 0; int64_t mt = 0;
            if (llvm::sys::path::is_absolute(pp.Includes[idx]) ||
                pp.Includes[idx].find('/') != std::string::npos) {
                path = normalize_path(cwd, pp.Includes[idx]);
                if (!stat_file(path, id, sz, mt)) return false;
            } else {
                bool found = false;
                std::string cand = normalize_path(cwd, pp.Includes[idx]);
                if (stat_file(cand, id, sz, mt)) { path = std::move(cand); found = true; }
                for (size_t i = 0; !found && i < consumer_dirs.size(); ++i) {
                    cand = normalize_path(consumer_dirs[i].path, pp.Includes[idx]);
                    if (stat_file(cand, id, sz, mt)) { path = std::move(cand); found = true; }
                }
                if (!found) return false;
            }
            auto buf = vfs->getBufferForFile(path);
            if (!buf) return false;
            clang::Visibility vis = clang::DefaultVisibility;
            VisKind vk = classify_visibility_source((*buf)->getBuffer(), vis);
            if (vk == VisKind::Unbalanced) return false;
            if (vk == VisKind::PurePush) {
                hoisted_vis = vis;
                hoisted_include_indices.push_back(idx);
            } else {
                forced_vers.push_back({std::move(path), id, sz, mt, 0, 0, 0});
            }
        }

        auto make_key = [&](bool include_user_dirs) {
            llvm::SHA256 sha;
            auto feed = [&](llvm::StringRef s) {
                uint32_t len = (uint32_t)s.size();
                sha.update({reinterpret_cast<const uint8_t *>(&len), 4});
                sha.update(s);
            };
            feed("dcc-pch-v6");
            feed(exe_signature());
            feed(include_user_dirs ? "dir" : "base");
            std::string input_raw = inv.getFrontendOpts().Inputs[0].getFile().str();
            std::string input_norm = normalize_path(cwd, input_raw);
            std::unordered_set<std::string> hoisted_set;
            for (size_t hi : hoisted_include_indices) hoisted_set.insert(pp.Includes[hi]);

            for (size_t i = 0; i < cc1_args.size(); ++i) {
                llvm::StringRef a(cc1_args[i]);
                if (a == "-o" || a == "-main-file-name" || a == "-dependency-file" ||
                    a == "-MT" || a == "-MQ" || a == "-dependency-dot" || a == "-dumpdir" ||
                    a == "-object-file-name" || a == "-split-dwarf-file" || a == "-split-dwarf-output" ||
                    a == "-dwarf-debug-flags" || a == "-record-command-line" ||
                    a == "-fprofile-instrument-use-path" || a == "-fprofile-remapping-file" ||
                    a == "-fmemory-profile-use" || a == "-ftime-trace-granularity") { ++i; continue; }
                if (a == "-MP" || a == "-sys-header-deps" || a == "-module-file-deps" ||
                    a == "-ftime-trace" || a == "-disable-free") continue;
                if (a.starts_with("-fdebug-compilation-dir=") || a.starts_with("-fcoverage-compilation-dir=") ||
                    a.starts_with("-fprofile-instrument-use=") || a.starts_with("-fprofile-instrument-use-path=") ||
                    a.starts_with("-fprofile-use=") || a.starts_with("-fprofile-sample-use=") ||
                    a.starts_with("-fprofile-remapping-file=") || a.starts_with("-fmemory-profile-use=") ||
                    a.starts_with("-ftime-trace=") || a.starts_with("-ftime-trace-granularity=") ||
                    a.starts_with("-object-file-name=") || a.starts_with("-dwarf-debug-flags=") ||
                    a.starts_with("-record-command-line=")) continue;
                if (a == "-include" && i + 1 < cc1_args.size()) {
                    llvm::StringRef inc(cc1_args[++i]);
                    if (hoisted_set.count(inc.str())) { feed("visibility-push"); continue; }
                    feed("-include"); feed(normalize_path(cwd, inc)); continue;
                }
                if ((a == "-I" || a == "-iquote") && i + 1 < cc1_args.size()) {
                    llvm::StringRef dir(cc1_args[++i]);
                    if (include_user_dirs) { feed(a); feed(normalize_path(cwd, dir)); }
                    continue;
                }
                if (a.starts_with("-I") && a.size() > 2) {
                    if (include_user_dirs) { feed("-I"); feed(normalize_path(cwd, a.drop_front(2))); }
                    continue;
                }
                if (a == "-isystem" || a == "-internal-isystem" || a == "-internal-externc-isystem" ||
                    a == "-idirafter" || a == "-c-isystem" || a == "-cxx-isystem" ||
                    a == "-isysroot" || a == "-resource-dir") {
                    feed(a);
                    if (i + 1 < cc1_args.size()) feed(normalize_path(cwd, cc1_args[++i]));
                    continue;
                }
                if (a == input_raw || normalize_path(cwd, a) == input_norm) continue;
                feed(a);
            }
            if (hoisted_vis) { feed("hoisted-vis"); feed(std::to_string((int)*hoisted_vis)); }
            const auto &lo = inv.getLangOpts();
            feed("vis-val:" + std::to_string((int)lo.getValueVisibilityMode()));
            feed("vis-typ:" + std::to_string((int)lo.getTypeVisibilityMode()));
            if (!lo.RandstructSeed.empty()) feed("randstruct:" + lo.RandstructSeed);
            for (const auto &fv : forced_vers) {
                feed("fi:" + fv.path);
                feed(std::to_string(fv.size) + ":" + std::to_string(fv.mtime_ns));
            }
            auto digest = sha.final();
            return llvm::toHex(llvm::ArrayRef<uint8_t>(digest.data(), 16), true);
        };
        base_key = make_key(false);
        dir_key = make_key(true);
        return true;
    }

    bool verify_meta_files(const MetaData &m) {
        if (remote && !m.files.empty()) {
            std::vector<std::string> paths;
            paths.reserve(m.files.size());
            for (const auto &f : m.files) paths.push_back(f.path);
            if (!remote->prefetch_status(paths)) return false;
        }
        for (const auto &f : m.files) {
            FileId id; uint64_t sz = 0; int64_t mt = 0;
            if (!stat_file(f.path, id, sz, mt) || !(id == f.id) || sz != f.size || mt != f.mtime_ns)
                return false;
        }
        return true;
    }

    bool verify_meta_search(const MetaData &m) {
        std::unordered_map<std::string, size_t> c_idx, b_idx;
        for (size_t i = 0; i < consumer_dirs.size(); ++i) c_idx.try_emplace(consumer_dirs[i].path, i);
        for (size_t i = 0; i < m.builder_dirs.size(); ++i) b_idx.try_emplace(m.builder_dirs[i].path, i);
        for (const auto &lk : m.lookups) {
            bool angled = (lk.is_angled & 1u) != 0;
            auto ci = c_idx.find(lk.search_path);
            if (ci == c_idx.end()) {
                if (lk.is_angled & 6u) return false;
                // Accept when consumer lacks builder's -I dir (e.g. sibling dir before a symlinked
                // dist/include dir) iff consumer's first match resolves to the identical FileId.
                bool matched = false;
                for (const auto &cd : consumer_dirs) {
                    auto g = (clang::frontend::IncludeDirGroup)cd.group;
                    if (angled && g == clang::frontend::Quoted) continue;
                    if (!dir_may_contain(cd.path, lk.spelling)) continue;
                    auto oid = quick_stat_id(normalize_path(cd.path, lk.spelling));
                    if (oid) { matched = (*oid == lk.target); break; }
                }
                if (!matched) return false;
                continue;
            }
            auto bi = b_idx.find(lk.search_path);
            size_t b_pos = bi != b_idx.end() ? bi->second : SIZE_MAX;
            for (size_t i = 0; i < ci->second; ++i) {
                auto g = (clang::frontend::IncludeDirGroup)consumer_dirs[i].group;
                if (angled && g == clang::frontend::Quoted) continue;
                auto prev = b_idx.find(consumer_dirs[i].path);
                if (prev != b_idx.end() && prev->second < b_pos) continue;
                if (!dir_may_contain(consumer_dirs[i].path, lk.spelling)) continue;
                auto oid = quick_stat_id(normalize_path(consumer_dirs[i].path, lk.spelling));
                if (oid && !(*oid == lk.target)) return false;
            }
        }
        return true;
    }

    bool verify_consumer_sound(const MetaData &m, const std::string &pch_path) {
        auto v_args = filter_cc1_for_pch(cc1_args);
        auto v_inv = std::make_shared<clang::CompilerInvocation>();
        clang::DiagnosticOptions silent_opts;
        clang::IgnoringDiagConsumer silent_diag;
        {
            clang::DiagnosticsEngine de(clang::DiagnosticIDs::create(), silent_opts, &silent_diag, false);
            if (!clang::CompilerInvocation::CreateFromArgs(*v_inv, v_args, de)) return false;
        }
        auto &fo = v_inv->getFrontendOpts();
        fo.ProgramAction = clang::frontend::RunPreprocessorOnly;
        fo.OutputFile.clear();
        fo.DisableFree = false;
        fo.TimeTracePath.clear();
        auto &dep = v_inv->getDependencyOutputOpts();
        dep.OutputFile.clear(); dep.HeaderIncludeOutputFile.clear();
        dep.DOTOutputFile.clear(); dep.ModuleDependencyOutputDir.clear();
        dep.ShowHeaderIncludes = false;
        auto &cg = v_inv->getCodeGenOpts();
        cg.TimeTrace = false;
        cg.ProfileInstrumentUsePath.clear(); cg.SampleProfileFile.clear();
        cg.MemoryProfileUsePath.clear(); cg.ProfileRemappingFile.clear();

        if (remote) {
            if (!m.parent_pch.empty()) remote->allow_local_file(m.parent_pch);
            remote->allow_local_file(pch_path);
        }
        v_inv->getPreprocessorOpts().ImplicitPCHInclude = pch_path;

        uint64_t t0 = now_us();
        clang::CompilerInstance v_ci(v_inv, std::make_shared<clang::PCHContainerOperations>());
        v_ci.setVirtualFileSystem(vfs);
        v_ci.createDiagnostics(&silent_diag, false);
        v_ci.setFileManager(new clang::FileManager(v_inv->getFileSystemOpts(), vfs));
        v_ci.createSourceManager();

        VerifyPchAction action(m, pch_path, effective_base_vis());
        bool exec_ok = v_ci.ExecuteAction(action);
        bool ok = exec_ok && action.verified;
        if (verbose()) {
            uint64_t ms = (now_us() - t0) / 1000ULL;
            if (!ok)
                llvm::errs() << "distcc pch: reject file=" << llvm::sys::path::filename(main_file)
                             << " why=" << (action.abort_why ? action.abort_why : "exec")
                             << " rem=" << action.remaining << "/" << m.root_ids.size()
                             << " macro=" << action.abort_macro
                             << " at=" << action.abort_file
                             << " (" << ms << "ms)\n";
        }
        return ok;
    }

    bool select_roots(const ObsData &obs, const std::unordered_set<FileId, FileIdHash> &skip_ids,
                      uint32_t min_ms, bool is_base, std::vector<RootSpec> &roots, uint32_t &saved_ms_out) {
        if (obs.samples.size() < 2) return false;
        std::unordered_map<FileId, uint32_t, FileIdHash> counts;
        for (const auto &s : obs.samples)
            for (const auto &h : s.headers)
                if (h.id.valid() && !skip_ids.count(h.id)) ++counts[h.id];
        uint32_t need = (uint32_t)obs.samples.size();
        std::unordered_set<FileId, FileIdHash> shared;
        uint64_t total_us = 0;
        const auto &ref = obs.samples.front();
        for (const auto &h : ref.headers) {
            if (!h.id.valid()) continue;
            auto it = counts.find(h.id);
            if (it != counts.end() && it->second == need) {
                shared.insert(h.id);
                total_us += h.self_us;
            }
        }
        uint32_t saved_ms = (uint32_t)(total_us / 1000ULL);
        if (shared.empty() || saved_ms < min_ms) return false;

        // Collect top-level shared roots in ref's DFS order and attribute each shared
        // header's self_us to its outermost shared ancestor in ref.
        struct Cand { size_t dfs_idx; uint64_t incl_us; RootSpec spec; };
        std::vector<Cand> cands;
        std::unordered_map<size_t, size_t> ref_to_cand;
        for (size_t i = 0; i < ref.headers.size(); ++i) {
            const auto &h = ref.headers[i];
            if (!shared.count(h.id)) continue;
            int64_t top_i = visibility_name(h.vis_mode) ? (int64_t)i : -1;
            for (int32_t p = h.parent_idx; p >= 0; p = ref.headers[(size_t)p].parent_idx)
                if (shared.count(ref.headers[(size_t)p].id) && visibility_name(ref.headers[(size_t)p].vis_mode))
                    top_i = (int64_t)p;
            if (top_i < 0) continue;
            size_t top = (size_t)top_i;
            auto [it, ins] = ref_to_cand.try_emplace(top, cands.size());
            if (ins) {
                const auto &th = ref.headers[top];
                cands.push_back({top, 0, {th.path, th.id, th.vis_mode}});
            }
            cands[it->second].incl_us += h.self_us;
        }
        if (cands.empty()) return false;

        // Pareto spine selection: keep heavyweight roots covering ~90% of shared parse
        // time (dropping tiny leaf roots that rarely save time but cause misses across TUs).
        std::vector<size_t> order(cands.size());
        for (size_t i = 0; i < cands.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return cands[a].incl_us != cands[b].incl_us ? cands[a].incl_us > cands[b].incl_us
                                                        : cands[a].dfs_idx < cands[b].dfs_idx;
        });
        uint64_t cand_total_us = 0;
        for (const auto &c : cands) cand_total_us += c.incl_us;
        uint64_t pct = is_base ? 75ULL : 85ULL;
        uint64_t target_us = (cand_total_us * pct) / 100ULL;
        uint64_t min_leaf_us = std::max<uint64_t>(is_base ? 40000ULL : 25000ULL,
                                                  cand_total_us / (is_base ? 28ULL : 48ULL));
        size_t max_roots = is_base ? 8u : 16u;
        std::vector<size_t> chosen;
        uint64_t acc_us = 0;
        for (size_t ci : order) {
            if (!chosen.empty() && (acc_us >= target_us || cands[ci].incl_us < min_leaf_us)) break;
            chosen.push_back(ci);
            acc_us += cands[ci].incl_us;
            if (chosen.size() >= max_roots || chosen.size() >= kMaxRootHeaders) break;
        }
        uint32_t chosen_ms = (uint32_t)(acc_us / 1000ULL);
        if (chosen.empty() || chosen_ms < min_ms) return false;
        // Restore exact first-seen DFS include order from ref.
        std::sort(chosen.begin(), chosen.end(), [&](size_t a, size_t b) {
            return cands[a].dfs_idx < cands[b].dfs_idx;
        });
        roots.clear();
        roots.reserve(chosen.size());
        for (size_t ci : chosen) roots.push_back(std::move(cands[ci].spec));
        saved_ms_out = chosen_ms;
        return true;
    }

    bool build_pch_locked(const std::string &stem, const std::vector<RootSpec> &roots, uint32_t saved_ms,
                          const std::string &parent_pch, const MetaData *parent_meta,
                          MetaData &meta_out, CacheLock &pin) {
        std::string fail_path = cache_dir + "/" + stem + ".fail";
        std::string meta_path = cache_dir + "/" + stem + ".meta";

        uint8_t base_vis = effective_base_vis();
        std::string synth;
        synth.reserve(roots.size() * 96);
        for (const auto &r : roots) {
            bool wrap = r.vis_mode != base_vis;
            if (wrap) { synth += "#pragma GCC visibility push("; synth += visibility_name(r.vis_mode); synth += ")\n"; }
            synth += "#include \""; synth += r.path; synth += "\"\n";
            if (wrap) synth += "#pragma GCC visibility pop\n";
        }

        auto build_args = filter_cc1_for_pch(cc1_args);
        auto pch_inv = std::make_shared<clang::CompilerInvocation>();
        clang::DiagnosticOptions silent_opts;
        clang::IgnoringDiagConsumer silent_diag;
        {
            clang::DiagnosticsEngine de(clang::DiagnosticIDs::create(), silent_opts, &silent_diag, false);
            if (!clang::CompilerInvocation::CreateFromArgs(*pch_inv, build_args, de)) return false;
        }

        llvm::SmallString<256> tmp;
        if (llvm::sys::fs::createUniqueFile(meta_path + ".tmp.%%%%%%%%%%%%%%%%", tmp, 0600)) return false;
        std::string tmp_pch = tmp.str().str();
        auto cleanup_tmp = llvm::scope_exit([&] { unlink(tmp_pch.c_str()); });
        auto lang = compiler.getInvocation().getFrontendOpts().Inputs[0].getKind().getLanguage();
        std::string synth_name = cwd + "/__distcc_auto_pch__." + (lang == clang::Language::CXX ? "hpp" : "h");

        auto &fo = pch_inv->getFrontendOpts();
        fo.ProgramAction = clang::frontend::GeneratePCH;
        fo.OutputFile = tmp_pch;
        fo.DisableFree = false;
        fo.TimeTracePath.clear();
        fo.Inputs.clear();
        fo.Inputs.emplace_back(llvm::MemoryBufferRef(synth, synth_name), clang::InputKind(lang));
        auto &dep = pch_inv->getDependencyOutputOpts();
        dep.OutputFile.clear(); dep.HeaderIncludeOutputFile.clear();
        dep.DOTOutputFile.clear(); dep.ModuleDependencyOutputDir.clear();
        dep.ShowHeaderIncludes = false;
        auto &cg = pch_inv->getCodeGenOpts();
        cg.TimeTrace = false;
        cg.ProfileInstrumentUsePath.clear(); cg.SampleProfileFile.clear();
        cg.MemoryProfileUsePath.clear(); cg.ProfileRemappingFile.clear();

        if (!pch_inv->getLangOpts().CommentOpts.ParseAllComments)
            pch_inv->getPreprocessorOpts().WriteCommentListToPCH = false;
        // Generate a balanced PCH. The consumer replays the original forced
        // pushes, so uncached headers and main-file declarations see them too.
        llvm::ArrayRef<std::string> forced_after_push;
        if (!hoisted_include_indices.empty()) {
            auto &includes = pch_inv->getPreprocessorOpts().Includes;
            for (size_t i : llvm::reverse(hoisted_include_indices))
                includes.erase(includes.begin() + i);
            forced_after_push = llvm::ArrayRef(includes).drop_front(hoisted_include_indices.front());
        }
        if (!parent_pch.empty()) {
            if (remote) remote->allow_local_file(parent_pch);
            pch_inv->getPreprocessorOpts().ImplicitPCHInclude = parent_pch;
        }
        std::unordered_set<FileId, FileIdHash> parent_ids;
        if (parent_meta) for (const auto &f : parent_meta->files) parent_ids.insert(f.id);

        uint64_t t0 = now_us();
        clang::CompilerInstance pch_ci(pch_inv, std::make_shared<clang::PCHContainerOperations>());
        pch_ci.setVirtualFileSystem(vfs);
        pch_ci.createDiagnostics(&silent_diag, false);
        pch_ci.setFileManager(new clang::FileManager(pch_inv->getFileSystemOpts(), vfs));
        pch_ci.createSourceManager();

        ObservedGeneratePCHAction action(cwd, parent_ids, forced_after_push);
        bool exec_ok = pch_ci.ExecuteAction(action);
        bool has_err = pch_ci.getDiagnostics().hasErrorOccurred();
        bool cb_clean = action.callbacks && action.callbacks->clean;
        size_t nfiles = action.callbacks ? action.callbacks->files.size() : 0;
        if (!exec_ok || has_err || !cb_clean || nfiles == 0) {
            write_atomic(fail_path, "1");
            if (verbose())
                llvm::errs() << "distcc pch: build failed stem=" << stem << " roots=" << roots.size()
                             << " exec=" << exec_ok << " err=" << has_err
                             << " clean=" << cb_clean
                             << (action.callbacks && action.callbacks->clean_why ? std::string("(") + action.callbacks->clean_why + ")" : "")
                             << " files=" << nfiles << "\n";
            return false;
        }

        struct stat pst;
        if (chmod(tmp_pch.c_str(), 0600) || stat(tmp_pch.c_str(), &pst)) return false;

        MetaData m;
        m.pch_file = stem + llvm::sys::path::extension(tmp_pch).str() + ".pch";
        if (!parent_pch.empty() && parent_meta) {
            m.parent_pch = parent_pch;
            m.parent_size = parent_meta->pch_size;
            m.parent_mtime_ns = parent_meta->pch_mtime_ns;
        }
        m.pch_size = (uint64_t)pst.st_size;
        m.pch_mtime_ns = (int64_t)pst.st_mtim.tv_sec * 1000000000LL + pst.st_mtim.tv_nsec;
        m.saved_ms = saved_ms;
        for (const auto &r : roots) { m.root_paths.push_back(r.path); m.root_ids.push_back(r.id); }
        m.files = std::move(action.callbacks->files);
        m.builder_dirs = consumer_dirs;
        m.lookups = std::move(action.callbacks->lookups);
        m.file_edges = std::move(action.callbacks->file_edges);
        std::sort(m.file_edges.begin(), m.file_edges.end());
        m.file_edges.erase(std::unique(m.file_edges.begin(), m.file_edges.end()), m.file_edges.end());
        m.initial_macros = std::move(action.callbacks->initial_macros);
        std::sort(m.initial_macros.begin(), m.initial_macros.end());
        m.initial_macros.erase(std::unique(m.initial_macros.begin(), m.initial_macros.end()),
                               m.initial_macros.end());
        m.tested_macros = std::move(action.callbacks->tested_macros);
        std::sort(m.tested_macros.begin(), m.tested_macros.end());
        m.tested_macros.erase(std::unique(m.tested_macros.begin(), m.tested_macros.end()),
                              m.tested_macros.end());
        m.defined_macros = std::move(action.callbacks->defined_macros);
        m.pch_idents = std::move(action.callbacks->pch_idents);
        std::sort(m.pch_idents.begin(), m.pch_idents.end());

        std::string pch_path = cache_dir + "/" + m.pch_file;
        auto bytes = serialize_meta(m);
        {
            // Pruning takes the exclusive side for its entire directory snapshot and eviction.
            CacheLock publication;
            if (!publication.acquire(cache_root + "/.quota.lock", LOCK_SH, O_RDWR | O_CREAT) ||
                renameat2(AT_FDCWD, tmp_pch.c_str(), AT_FDCWD, pch_path.c_str(), RENAME_NOREPLACE))
                return false;
            cleanup_tmp.release();
            if (!pin.pin(pch_path, m.pch_size, m.pch_mtime_ns) || !write_atomic(meta_path, bytes)) {
                unlink(pch_path.c_str());
                return false;
            }
        }
        unlink(fail_path.c_str());
        prune_cache_lru(cache_root);
        if (verbose())
            llvm::errs() << "distcc pch: built stem=" << stem << " roots=" << m.root_paths.size()
                         << " files=" << m.files.size() << " size=" << (m.pch_size >> 20) << "MiB"
                         << " build=" << ((now_us() - t0) / 1000ULL) << "ms est_save=" << saved_ms << "ms"
                         << (parent_pch.empty() ? "" : " chained") << "\n";
        meta_out = std::move(m);
        return true;
    }

    bool try_tier(const std::string &stem, bool check_shadow, size_t need_samples, uint32_t default_min_ms,
                  uint32_t refine_misses, const std::string &parent_pch, const MetaData *parent_meta,
                  const std::unordered_set<FileId, FileIdHash> &skip_ids,
                  MetaData &meta_out, CacheLock &session_pin, std::string &missed_out) {
        std::string meta_path = cache_dir + "/" + stem + ".meta";
        std::string fail_path = cache_dir + "/" + stem + ".fail";
        std::string obs_path = cache_dir + "/" + stem + ".obs";
        CacheLock candidate;
        auto fresh = [&] {
            return meta_out.parent_pch == parent_pch &&
                   (!parent_meta || (meta_out.parent_size == parent_meta->pch_size &&
                                     meta_out.parent_mtime_ns == parent_meta->pch_mtime_ns)) &&
                   candidate.pin(cache_dir + "/" + meta_out.pch_file, meta_out.pch_size,
                                 meta_out.pch_mtime_ns) && verify_meta_files(meta_out);
        };
        auto accept = [&] {
            if ((check_shadow && !verify_meta_search(meta_out)) ||
                !verify_consumer_sound(meta_out, cache_dir + "/" + meta_out.pch_file)) {
                missed_out = meta_out.pch_file;
                return false;
            }
            candidate.swap(session_pin);
            missed_out.clear();
            return true;
        };
        if (load_meta(meta_path, meta_out) && fresh() && accept()) return true;

        CacheLock writer;
        if (!writer.acquire(cache_dir + "/" + stem + ".lock", LOCK_EX | LOCK_NB, O_RDWR | O_CREAT))
            return false;
        bool loaded = load_meta(meta_path, meta_out);
        bool refine = loaded && meta_out.pch_file == missed_out;
        if (!refine && loaded && fresh()) return accept();
        if (!refine && access(fail_path.c_str(), F_OK) == 0) return false;
        ObsData obs;
        if (!load_obs(obs_path, obs) || obs.samples.size() < (refine ? 3u : need_samples)) return false;
        uint32_t floor_ms = min_saved_ms(default_min_ms);
        if (refine) {
            if (obs.refine_count >= kMaxRefines || obs.miss_count < refine_misses) return false;
            floor_ms = std::max(floor_ms, meta_out.saved_ms / 3);
        }
        std::vector<RootSpec> roots;
        uint32_t saved_ms = 0;
        if (!select_roots(obs, skip_ids, floor_ms, check_shadow, roots, saved_ms)) return false;
        if (refine) {
            ++obs.refine_count;
            obs.miss_count = 0;
            if (!write_atomic(obs_path, serialize_obs(obs))) return false;
        }
        return build_pch_locked(stem, roots, saved_ms, parent_pch, parent_meta, meta_out, candidate) &&
               accept();
    }

    void update_obs(const std::string &stem, bool distinct_dirs, const std::string &missed_generation,
                    const std::vector<ObsHeader> &headers) {
        if (headers.empty()) return;
        bool wrote = false;
        {
            CacheLock writer;
            if (!writer.acquire(cache_dir + "/" + stem + ".lock", LOCK_EX | LOCK_NB, O_RDWR | O_CREAT)) return;
            bool bump_miss = !missed_generation.empty();
            if (bump_miss) {
                MetaData current;
                if (!load_meta(cache_dir + "/" + stem + ".meta", current) || current.pch_file != missed_generation)
                    return;
            }
            std::string obs_path = cache_dir + "/" + stem + ".obs";
            ObsData obs;
            (void)load_obs(obs_path, obs);
            if (bump_miss) ++obs.miss_count;
            // Avoid letting tiny stub TUs shrink a heavy group's observation intersection.
            auto sample_us = [](const std::vector<ObsHeader> &hs) {
                uint64_t sum = 0;
                for (const auto &h : hs) sum += h.self_us;
                return sum;
            };
            uint64_t my_us = sample_us(headers);
            if (distinct_dirs && !obs.samples.empty()) {
                uint64_t ref_us = sample_us(obs.samples.front().headers);
                if (ref_us >= 500000ULL && my_us < ref_us / 4) return;
                // If early stubs seeded obs before a base PCH exists, replace them when a heavy TU arrives.
                if (!bump_miss && my_us >= 1000000ULL && my_us >= ref_us * 4 &&
                    access((cache_dir + "/" + stem + ".meta").c_str(), F_OK) != 0) {
                    obs.samples.erase(std::remove_if(obs.samples.begin(), obs.samples.end(),
                        [&](const ObsSample &s) { return sample_us(s.headers) < my_us / 4; }),
                        obs.samples.end());
                }
            }
            bool duplicate = false;
            for (const auto &s : obs.samples) {
                if (s.file_hash == src_file_hash || (distinct_dirs && !bump_miss && s.dir_hash == src_dir_hash)) {
                    if (bump_miss) wrote = write_atomic(obs_path, serialize_obs(obs));
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                if (obs.samples.size() < kMaxObsSamples)
                    obs.samples.push_back({src_dir_hash, src_file_hash, headers});
                wrote = write_atomic(obs_path, serialize_obs(obs));
            }
        }
        if (wrote) maybe_prune_cache_lru(cache_root);
    }

    void attach_pch(const MetaData &m) {
        std::string pch_path = cache_dir + "/" + m.pch_file;
        if (remote) {
            if (!m.parent_pch.empty()) remote->allow_local_file(m.parent_pch);
            remote->allow_local_file(pch_path);
        }
        compiler.getInvocation().getPreprocessorOpts().ImplicitPCHInclude = pch_path;
        touch_atime(pch_path);
        if (!m.parent_pch.empty()) touch_atime(m.parent_pch);
    }

public:
    Session(clang::CompilerInstance &compiler, llvm::ArrayRef<const char *> cc1_args,
            llvm::StringRef cwd, llvm::StringRef explicit_cache_root = {},
            llvm::StringRef client_id = {}, RemoteBridge *remote = nullptr,
            llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> vfs_in = nullptr)
        : compiler(compiler), cc1_args(cc1_args), cwd(cwd.str()), remote(remote),
          vfs(vfs_in ? std::move(vfs_in) : llvm::vfs::getRealFileSystem()) {
        if (!enabled()) return;
        if (const char *why = ineligible_reason(compiler.getInvocation())) {
            if (verbose()) llvm::errs() << "distcc pch: skip " << why << "\n";
            return;
        }
        cache_dir = resolve_cache_dir(explicit_cache_root, client_id, cache_root);
        if (cache_dir.empty()) return;
        main_file = normalize_path(cwd, compiler.getInvocation().getFrontendOpts().Inputs[0].getFile());
        std::string cwd_norm = normalize_path(cwd, ".");
        llvm::StringRef main_dir = llvm::sys::path::parent_path(main_file);
        llvm::StringRef unit_dir =
            !cwd_norm.empty() && llvm::sys::path::filename(cwd_norm) == llvm::sys::path::filename(main_dir)
                ? llvm::StringRef(cwd_norm)
                : main_dir;
        src_dir_hash = hash_str(unit_dir);
        src_file_hash = hash_str(main_file);
        if (!compute_keys()) return;
        llvm::StringRef parent_dir = llvm::sys::path::parent_path(unit_dir);
        if (!parent_dir.empty() && parent_dir != unit_dir &&
            parent_dir != llvm::sys::path::root_path(parent_dir)) {
            llvm::SHA256 sha;
            sha.update(base_key);
            sha.update(llvm::StringRef("\0", 1));
            sha.update(parent_dir);
            auto digest = sha.final();
            sub_key = llvm::toHex(llvm::ArrayRef<uint8_t>(digest.data(), 16), true);
        }
        active = true;
    }

    void prepare() {
        if (!active) return;
        std::unordered_set<FileId, FileIdHash> empty;
        std::string base_stem = "b_" + base_key;
        std::string base_pch;
        MetaData base_meta;
        bool base_ok = try_tier(base_stem, true, 3u, kMinBaseSavedMs, kBaseRefineMisses,
                                {}, nullptr, empty, base_meta, base_pin, base_missed);

        std::string parent_tag = "none";
        if (base_ok) {
            base_pch = cache_dir + "/" + base_meta.pch_file;
            parent_tag = llvm::sys::path::stem(base_meta.pch_file).str();
            base_file_ids.reserve(base_meta.files.size());
            for (const auto &f : base_meta.files) base_file_ids.insert(f.id);
        }

        if (!sub_key.empty()) {
            sub_obs_stem = "s_" + sub_key + "_" + parent_tag;
            MetaData sub_meta;
            bool sub_ok = try_tier(sub_obs_stem, true, 3u,
                                   base_ok ? kMinChainedDirSavedMs : kMinDirSavedMs,
                                   kBaseRefineMisses, base_pch, base_ok ? &base_meta : nullptr,
                                   base_file_ids, sub_meta, leaf_pin, sub_missed);
            if (sub_ok) {
                using_sub = true; using_base = base_ok;
                attach_pch(sub_meta);
                if (verbose())
                    llvm::errs() << "distcc pch: hit sub=" << sub_obs_stem
                                 << (base_ok ? " (chained)" : "")
                                 << " file=" << llvm::sys::path::filename(main_file) << "\n";
                return;
            }
        }

        dir_obs_stem = "d_" + dir_key + "_" + parent_tag;
        MetaData dir_meta;
        bool dir_ok = try_tier(dir_obs_stem, false, 2u, base_ok ? kMinChainedDirSavedMs : kMinDirSavedMs,
                               kDirRefineMisses, base_pch, base_ok ? &base_meta : nullptr,
                               base_file_ids, dir_meta, leaf_pin, dir_missed);

        if (dir_ok) {
            using_dir = true; using_base = base_ok;
            attach_pch(dir_meta);
            if (verbose())
                llvm::errs() << "distcc pch: hit dir=" << dir_obs_stem
                             << (base_ok ? " (chained)" : "")
                             << " file=" << llvm::sys::path::filename(main_file) << "\n";
            return;
        }
        if (base_ok) {
            using_base = true;
            attach_pch(base_meta);
            if (verbose())
                llvm::errs() << "distcc pch: hit base=" << base_stem
                             << " file=" << llvm::sys::path::filename(main_file) << "\n";
        }
        observer = std::make_shared<ObserverCollector>(cwd, base_file_ids);
        compiler.addDependencyCollector(observer);
    }

    void finish(bool succeeded) {
        if (!active || !succeeded || !observer || observer->headers.empty()) return;
        if (compiler.hasDiagnostics() && compiler.getDiagnostics().hasErrorOccurred()) return;
        if (!using_base) update_obs("b_" + base_key, true, base_missed, observer->headers);
        if (!using_sub && !sub_obs_stem.empty())
            update_obs(sub_obs_stem, true, sub_missed, observer->headers);
        if (!using_sub && !using_dir && !dir_obs_stem.empty())
            update_obs(dir_obs_stem, false, dir_missed, observer->headers);
    }
};

}  // namespace dcc_pch
