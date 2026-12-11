/* GCC's private dependency state adapter. SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Build against the exact source and plugin headers of the selected GCC.
 * The compiler owns parsing, macro expansion, feature tests and header search.
 * Including its implementation gives this adapter the native search chain.
 * Hidden unused libcpp sections are removed when linking the module.
 */
#define INCLUDE_STRING
#include <config.h>
#include "system.h"
#include "intl.h"
#include "coretypes.h"
#include "ggc.h"
#include "input.h"
// Plugin headers already supplied GCC's system layer. A complete source tree
// also contains libcpp/system.h; do not initialize/poison libc a second time.
#define LIBCPP_SYSTEM_H
#include "files.cc"

// c-family/c-common.h. Only C-family frontends export a PCH identity.
extern const unsigned char executable_checksum[16];

namespace {
// Native records in GCC's gpch 014 format (c-pch.cc, libcpp/pch.cc and
// ggc-common.cc). The frontend checksum also covers its generated root tables.
struct pch_validity {
    uint32_t write_symbols;
    signed char match[1];
    size_t target_data_length;
};
struct macro_record {
    unsigned int definition_length;
    unsigned short name_length, flags;
};
struct heap_image {
    size_t offset, size;
    uintptr_t base;

    bool contains(uintptr_t ptr, size_t bytes) const {
        return ptr >= base && ptr - base < size && bytes <= size - (ptr - base);
    }
    off_t file_offset(uintptr_t ptr) const { return static_cast<off_t>(offset) + (ptr - base); }
};

std::string primary_header(FILE *file, off_t file_size)
{
    pch_validity validity;
    if (fread(&validity, sizeof validity, 1, file) != 1 ||
        validity.target_data_length > static_cast<uintmax_t>(file_size) ||
        fseeko(file, validity.target_data_length, SEEK_CUR)) return {};
    macro_record macro;
    do {
        if (fread(&macro, sizeof macro, 1, file) != 1 ||
            fseeko(file, macro.definition_length, SEEK_CUR)) return {};
    } while (macro.name_length);

    // GCC saves the macro counter, scalar roots, then one pointer per GGC
    // root element. Only the line_table slot is needed from those records.
    size_t skip = sizeof(unsigned int);
    for (auto table = gt_pch_scalar_rtab; *table; ++table)
        for (auto root = *table; root->base; ++root)
            skip += root->stride;
    off_t start = ftello(file);
    size_t line_slot = SIZE_MAX;
    for (auto table = gt_ggc_rtab; *table; ++table)
        for (auto root = *table; root->base; ++root)
            for (size_t i = 0; i < root->nelt; ++i, skip += sizeof(void *))
                if (static_cast<char *>(root->base) + root->stride * i ==
                    reinterpret_cast<char *>(&line_table)) line_slot = skip;
    if (start < 0 || start > file_size || line_slot == SIZE_MAX ||
        skip > static_cast<uintmax_t>(file_size - start)) return {};
    int fd = fileno(file);
    uintptr_t saved_table;
    heap_image heap;
    if (pread(fd, &saved_table, sizeof saved_table, start + line_slot) != sizeof saved_table ||
        pread(fd, &heap, sizeof heap, start + skip) != sizeof heap ||
        heap.size > UINTPTR_MAX - heap.base || heap.offset > static_cast<uintmax_t>(file_size) ||
        heap.size > static_cast<uintmax_t>(file_size) - heap.offset ||
        !heap.contains(saved_table, sizeof(line_maps))) return {};

    // These pointers belong to the saved image. In particular, never run
    // ~line_maps() on the unrelocated hash table.
    alignas(line_maps) unsigned char raw_lm[sizeof(line_maps)];
    if (pread(fd, raw_lm, sizeof raw_lm, heap.file_offset(saved_table)) != sizeof raw_lm)
        return {};
    const auto &ordinary = reinterpret_cast<const line_maps *>(raw_lm)->info_ordinary;
    auto maps = reinterpret_cast<uintptr_t>(ordinary.maps);
    line_map_ordinary first;
    if (!ordinary.used || !heap.contains(maps, sizeof first) ||
        pread(fd, &first, sizeof first, heap.file_offset(maps)) != sizeof first) return {};
    auto name = reinterpret_cast<uintptr_t>(ORDINARY_MAP_FILE_NAME(&first));
    if (!heap.contains(name, 1)) return {};
    char path[PATH_MAX];
    size_t count = MIN(sizeof path, heap.size - (name - heap.base));
    if (pread(fd, path, count, heap.file_offset(name)) != static_cast<ssize_t>(count)) return {};
    auto end = static_cast<const char *>(memchr(path, 0, count));
    return end ? std::string(path, end - path) : std::string();
}

bool read_matching_pch(const std::string &path, std::string &source)
{
    // A directory of PCH variants may also contain non-regular entries.
    int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    FILE *file = fdopen(fd, "rb");
    if (!file) { close(fd); return false; }
    unsigned char header[24];
    struct stat st;
    bool matches = !fstat(fd, &st) && S_ISREG(st.st_mode) &&
        fread(header, sizeof header, 1, file) == 1 &&
        !memcmp(header, "gpch", 4) && !memcmp(header + 5, "014", 3) &&
        !memcmp(header + 8, executable_checksum, sizeof executable_checksum);
    if (matches) source = primary_header(file, st.st_size);
    fclose(file);
    return matches;
}

bool existing_header(const std::string &path)
{
    struct stat st;
    return !stat(path.c_str(), &st) && !S_ISDIR(st.st_mode);
}
} // namespace

std::string distcc_gcc_pch_source(cpp_reader *reader, const char *request)
{
    // IT_CMDLINE starts in the working directory, then uses quote_include.
    std::string candidate(request);
    auto dir = reader->quote_include;
    for (;;) {
        if (existing_header(candidate)) return {};
        std::string pch = candidate + ".gch";
        struct stat st;
        if (!stat(pch.c_str(), &st) && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
            std::string source;
            if (S_ISDIR(st.st_mode)) {
                DIR *variants = opendir(pch.c_str());
                if (!variants) return {};
                while (auto *entry = readdir(variants)) {
                    if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
                    auto variant = pch + "/" + entry->d_name;
                    if (!stat(variant.c_str(), &st) && S_ISREG(st.st_mode) &&
                        read_matching_pch(variant, source)) break;
                }
                closedir(variants);
            } else {
                read_matching_pch(pch, source);
            }
            if (source.empty() || existing_header(source)) return source;
            if (IS_ABSOLUTE_PATH(source.c_str())) return {};
            source = candidate.substr(0, candidate.find_last_of('/') + 1) + source;
            return existing_header(source) ? source : std::string();
        }
        if (IS_ABSOLUTE_PATH(request) || !dir) return {};
        char *path = append_file_to_dir(request, dir);
        candidate = path;
        free(path);
        dir = dir->next;
    }
}

// -1: file; 0..2: explicit directory; 3..5: default directory; 6: preinclude.
using input_callback = bool (*)(const char *, const struct stat *, int, void *);

extern "C" bool distcc_gcc_plan(cpp_reader *reader, input_callback callback, void *context)
{
    if (!reader) return false;
    for (const auto *dir = reader->quote_include; dir; dir = dir->next)
        if (!callback(dir->name, nullptr, dir->sysp + (dir->user_supplied_p ? 0 : 3), context))
            return false;
    return true;
}

static const char *input_root;

static char *absolute_input(const char *name, cpp_dir *)
{
    size_t length = strlen(input_root);
    // Command-line paths have already been rooted by distccd. Operands in
    // source files have not. GCC still owns lookup, caching and preprocessing.
    if (!strncmp(name, input_root, length) && name[length] == '/')
        return xstrdup(name);
    return concat(input_root, name, nullptr);
}

extern "C" bool distcc_gcc_input_root(cpp_reader *reader, const char *root)
{
    if (reader->no_search_path.construct == absolute_input) return false;
    input_root = root;
    reader->no_search_path.construct = absolute_input;
    return true;
}

extern "C" void distcc_gcc_cxx_system(cpp_reader *reader, const char *path)
{
    // -isystem uses the extern-C system class. GCC's built-in C++ directories
    // use class 1 instead; restore it before any headers are entered.
    for (auto *dir = reader->quote_include; dir; dir = dir->next)
        if (!strcmp(dir->name, path)) dir->sysp = 1;
}

extern "C" void distcc_gcc_client_search(cpp_reader *reader)
{
    // The driver has initialized the complete native search chain. The
    // client-provided defaults arrived as explicit include options; remove
    // only the worker's implicit directories. Keeping std_inc unchanged lets
    // GCC itself handle its target preinclude and PCH initialization order.
    cpp_dir *quote = nullptr, *bracket = nullptr, **tail = &quote;
    bool angled = false;
    for (auto *dir = reader->quote_include; dir;) {
        auto *next = dir->next;
        if (dir == reader->bracket_include) angled = true;
        if (dir->user_supplied_p) {
            *tail = dir; tail = &dir->next;
            if (angled && !bracket) bracket = dir;
        }
        dir = next;
    }
    *tail = nullptr;
    reader->quote_include = quote;
    reader->bracket_include = bracket;
}
