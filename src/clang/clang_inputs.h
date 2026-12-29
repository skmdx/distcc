/* Auxiliary compiler inputs, owned and interpreted by Clang.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DCC_CLANG_INPUTS_H
#define DCC_CLANG_INPUTS_H
#include <string.h>

/* Both the literal seed and the seed file are frontend-only inputs. */
static inline int dcc_clang_layout_seed(const char *arg) {
    if (!strncmp(arg, "-Xclang=", sizeof("-Xclang=") - 1))
        arg += sizeof("-Xclang=") - 1;
    return !strncmp(arg, "-frandomize-layout-seed=", sizeof("-frandomize-layout-seed=") - 1) ||
           !strncmp(arg, "-frandomize-layout-seed-file=", sizeof("-frandomize-layout-seed-file=") - 1);
}

#ifdef __cplusplus
#include <clang/Basic/CodeGenOptions.h>
template<class Visitor>
void dcc_clang_profile_inputs(clang::CodeGenOptions &options, Visitor visit) {
    for (auto *path : {&options.ProfileInstrumentUsePath, &options.SampleProfileFile,
                       &options.MemoryProfileUsePath, &options.ProfileRemappingFile})
        if (!path->empty()) visit(*path);
}
#endif
#endif
