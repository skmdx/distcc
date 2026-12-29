/* -*- c-file-style: "java"; indent-tabs-mode: nil; tab-width: 4; fill-column: 78 -*-
 *
 * distcc -- A simple distributed compiler system
 *
 * Copyright (C) 2002, 2003, 2004 by Martin Pool <mbp@samba.org>
 * Copyright 2007 Google Inc.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301,
 * USA.
 */


                /* "I have a bone to pick, and a few to break." */

/**
 * @file
 *
 * Functions for understanding and manipulating argument vectors.
 *
 * The few options explicitly handled by the client are processed in its
 * main().  At the moment, this is just --help and --version, so this function
 * never has to worry about them.
 *
 * We recognize two basic forms "distcc gcc ..." and "distcc ...", with no
 * explicit compiler name.  This second one is used if you have a Makefile
 * that can't manage two-word values for $CC; eventually it might support
 * putting a link to distcc on your path as 'gcc'.  We call this second one an
 * implicit compiler.
 *
 * We need to distinguish the two by working out whether the first argument
 * "looks like" a compiler name or not.  I think the two cases in which we
 * should assume it's implicit are "distcc -c hello.c" (starts with a hyphen),
 * and "distcc hello.c" (starts with a source filename.)
 *
 * In the case of implicit compilation "distcc --help" will always give you
 * distcc's help, not gcc's, and similarly for --version.  I don't see much
 * that we can do about that.
 *
 * @todo We don't need to run the full argument scanner on the server, only
 * something simple to recognize input and output files.  That would perhaps
 * make the function simpler, and also mean that if argument recognizer bugs
 * are fixed in the future, they only need to be fixed on the client, not on
 * the server.  An even better solution is to have the client tell the server
 * where to put the input and output files.
 *
 * @todo Perhaps make the argument parser driven by a data table.  (Would that
 * actually be clearer?)  Perhaps use regexps to recognize strings.
 *
 * Assembly requires the native remote filesystem: .include and .incbin may
 * read additional files after preprocessing. The compile dispatcher keeps
 * assembly local when that filesystem is unavailable.
 **/


#include <config.h>

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <fcntl.h>
#include <assert.h>
#include <ctype.h>

#include <sys/stat.h>

#include "distcc.h"
#include "helpers.h"
#include "trace.h"
#include "util.h"
#include "exitcode.h"
#include "snprintf.h"

struct response_args {
    char **args;
    size_t count, capacity;
};

static int expand_response_arg(struct response_args *out, const char *arg, unsigned depth)
{
    if (arg[0] != '@' || !depth) {
        if (out->count + 1 >= out->capacity) {
            size_t capacity = out->capacity ? out->capacity * 2 : 32;
            char **args = reallocarray(out->args, capacity, sizeof(*args));
            if (!args) return EXIT_OUT_OF_MEMORY;
            out->args = args;
            out->capacity = capacity;
        }
        out->args[out->count] = strdup(arg);
        if (!out->args[out->count]) return EXIT_OUT_OF_MEMORY;
        out->args[++out->count] = NULL;
        return 0;
    }
    // On failure the caller retains its original argv for native diagnostics.
    if (depth > 32) return EXIT_DISTCC_FAILED;
    FILE *file = fopen(arg + 1, "re");
    if (!file) return EXIT_DISTCC_FAILED;
    char *data = NULL;
    size_t allocated = 0;
    ssize_t length = getdelim(&data, &allocated, '\0', file);
    int ret = ferror(file) || (length < 0 && !feof(file)) ? EXIT_IO_ERROR : 0;
    fclose(file);
    if (ret || length <= 0) { free(data); return ret; }
    // Binary/encoded files belong to the invoking driver's native parser.
    if (!data[length-1] || (unsigned char)data[0] == 0xff || (unsigned char)data[0] == 0xfe ||
        !strncmp(data, "\xef\xbb\xbf", 3)) { free(data); return EXIT_DISTCC_FAILED; }
    char *p = data;
    while (*p && !ret) {
        while (isspace((unsigned char)*p)) ++p;
        if (!*p) break;
        char *word = p, *end = p;
        char quote = 0;
        while (*p && (quote || !isspace((unsigned char)*p))) {
            char ch = *p++;
            if (ch == '\\') {
                if (!*p) { ret = EXIT_DISTCC_FAILED; break; }
                *end++ = *p++;
            } else if (quote && ch == quote) quote = 0;
            else if (!quote && (ch == '\'' || ch == '"')) quote = ch;
            else *end++ = ch;
        }
        if (*p) ++p;
        *end = '\0';
        if (quote) ret = EXIT_DISTCC_FAILED;
        if (!ret) ret = expand_response_arg(out, word, depth + 1);
    }
    free(data);
    return ret;
}

int dcc_expand_response_files(char ***argv)
{
    char **p = *argv + 1;
    while (*p && **p != '@') ++p;
    if (!*p) return 0;
    struct response_args out = {0};
    for (p = *argv; *p; ++p) {
        int ret = expand_response_arg(&out, *p, p != *argv);
        if (ret) { if (out.args) dcc_free_argv(out.args); return ret; }
    }
    dcc_free_argv(*argv);
    *argv = out.args;
    return 0;
}

/* Offload preprocessing is a compiler-generated bundle of target-specific
 * translation units. It must not go through the single-frontend compiler path. */
const char *dcc_offload_language(char *const argv[])
{
    const char *language = NULL;
    int amdgpu = 0;
    if (!dcc_clang_driver_mode(argv[0])) return NULL;
    for (int i = 1; argv[i]; ++i) {
        if (!strcmp(argv[i], "-x") && argv[i + 1]) language = argv[++i];
        else if (!strncmp(argv[i], "-x", 2) && argv[i][2]) language = argv[i] + 2;
        else if ((!strcmp(argv[i], "-target") || !strcmp(argv[i], "--target")) && argv[i + 1])
            amdgpu = !strncmp(argv[++i], "amdgcn", 6);
        else if (!strncmp(argv[i], "--target=", 9)) amdgpu = !strncmp(argv[i] + 9, "amdgcn", 6);
        else if (argv[i][0] != '-') {
            const char *ext = dcc_find_extension_const(argv[i]);
            if (!language && ext) {
                if (!strcmp(ext, ".hip") || !strcmp(ext, ".hipi")) language = "hip";
                else if (!strcmp(ext, ".cl") || !strcmp(ext, ".cli")) language = "cl";
                else if (!strcmp(ext, ".clcpp") || !strcmp(ext, ".clii")) language = "clcpp";
                else if (dcc_is_source(argv[i])) {
                    const char *preprocessed = dcc_preproc_exten(ext);
                    language = (strstr(dcc_find_basename(argv[0]), "++") ||
                                (preprocessed && !strcmp(preprocessed, ".ii"))) ? "c++" : "c";
                }
            }
        }
    }
    if (language && !strncmp(language, "hip", 3)) return "hip-cpp-output";
    if (!amdgpu) return NULL;
    if (language && !strncmp(language, "clcpp", 5)) return "clcpp-cpp-output";
    if (language && !strncmp(language, "cl", 2)) return "cl-cpp-output";
    return language && (!strncmp(language, "c++", 3)) ? "c++-cpp-output" : "cpp-output";
}

int dcc_argv_append(char **argv, char *toadd)
{
    int l = dcc_argv_len(argv);
    argv[l] = toadd;
    argv[l+1] = NULL;           /* just make sure */
    return 0;
}

static void dcc_note_compiled(const char *input_file, const char *output_file)
{
    const char *input_base, *output_base;

    input_base = dcc_find_basename(input_file);
    output_base = dcc_find_basename(output_file);

    rs_log(RS_LOG_INFO|RS_LOG_NONAME,
           "compile from %s to %s", input_base, output_base);
}

/* These options carry literal operands, including names used for auxiliary
 * output. They must not be mistaken for driver inputs or action options. */
int dcc_is_literal_option(const char *arg)
{
    return !strcmp(arg, "-Xclang") || !strcmp(arg, "-mllvm") || !strcmp(arg, "--config") ||
           !strcmp(arg, "-dumpbase") || !strcmp(arg, "-dumpbase-ext") ||
           !strcmp(arg, "-dumpdir");
}

static int is_header_input(const char *sfile)
{
    const char *dot = dcc_find_extension_const(sfile);
    if (!dot) return 0;
    const char *ext = dot + 1;
    return !strcmp(ext, "h") || !strcmp(ext, "hh") || !strcmp(ext, "hp") ||
           !strcmp(ext, "hxx") || !strcmp(ext, "hpp") || !strcmp(ext, "HPP") ||
           !strcmp(ext, "h++") || !strcmp(ext, "H") || !strcmp(ext, "tcc");
}

static int has_separate_operand(const char *arg)
{
    return !strcmp(arg, "-I") || !strcmp(arg, "-D") || !strcmp(arg, "-U") ||
           !strcmp(arg, "-A") || !strcmp(arg, "-B") || !strcmp(arg, "-L") ||
           !strcmp(arg, "-T") || !strcmp(arg, "-u") || !strcmp(arg, "-F") ||
           !strcmp(arg, "-include") || !strcmp(arg, "-imacros") ||
           !strcmp(arg, "-isystem") || !strcmp(arg, "-iquote") ||
           !strcmp(arg, "-idirafter") || !strcmp(arg, "-iprefix") ||
           !strcmp(arg, "-iwithprefix") || !strcmp(arg, "-iwithprefixbefore") ||
           !strcmp(arg, "-isysroot") || !strcmp(arg, "--sysroot") ||
           !strcmp(arg, "-imultilib") || !strcmp(arg, "-iframework") ||
           !strcmp(arg, "-ivfsoverlay") || !strcmp(arg, "--param") ||
           !strcmp(arg, "-aux-info") || !strcmp(arg, "-target") ||
           !strcmp(arg, "--target") || !strcmp(arg, "-wrapper") ||
           !strcmp(arg, "-Xpreprocessor") || !strcmp(arg, "-Xassembler") ||
           !strcmp(arg, "-Xlinker") || !strcmp(arg, "-Xarch_host") ||
           !strcmp(arg, "-Xarch_device");
}

/**
 * Parse arguments, extract ones we care about, and also work out
 * whether it will be possible to distribute this invocation remotely.
 *
 * This is a little hard because the cc argument rules are pretty complex, but
 * the function still ought to be simpler than it already is.
 *
 * This code is called on both the client and the server, though they use the
 * results differently.
 *
 * This function makes a copy of the arguments, modified to ensure that
 * the arguments include '-o <filename>', except for -E output to stdout.
 * This is returned in *ret_newargv.
 * The copy is dynamically allocated and the caller is responsible for
 * deallocating it.
 *
 * @returns 0 if it's ok to distribute this compilation, or an error code.
 **/
int dcc_scan_args(char *argv[], char **input_file, char **output_file,
                  char ***ret_newargv, int allow_native)
{
    int seen_opt_c = 0, seen_opt_s = 0, seen_opt_e = 0;
    int seen_md = 0, seen_mf = 0, trace_headers = 0, extra_positional = 0;
    int i;
    char *a;
    int ret;

     /* allow for -o foo.o */
    if ((ret = dcc_copy_argv(argv, ret_newargv, 4)) != 0)
        return ret;
    argv = *ret_newargv;

    /* FIXME: new copy of argv is leaked */

    dcc_trace_argv("scanning arguments", argv);

    /* Things like "distcc -c hello.c" with an implied compiler are
     * handled earlier on by inserting a compiler name.  At this
     * point, argv[0] should always be a compiler name. */
    if (argv[0][0] == '-') {
        rs_log_error("unrecognized distcc option: %s", argv[0]);
        exit(EXIT_BAD_ARGUMENTS);
    }

    *input_file = *output_file = NULL;

    for (i = 1; (a = argv[i]); i++) {
        if (!strcmp(a, "-")) {
            if (*input_file) return EXIT_DISTCC_FAILED;
            *input_file = a;
        } else if (a[0] == '-') {
            if (!strcmp(a, "-E")) {
                seen_opt_e = 1;
            } else if (!strcmp(a, "-v") || !strcmp(a, "--verbose") ||
                       !strcmp(a, "-###")) {
                /* Driver inspection flags print host search paths and commands
                 * (e.g. CMake ABI discovery); remote execution leaks worker
                 * staging roots into stderr. */
                rs_trace("%s inspects driver paths/commands; must be local", a);
                return EXIT_DISTCC_FAILED;
            } else if (!strcmp(a, "-H")) {
                trace_headers = 1;
            } else if (!strcmp(a, "-MD") || !strcmp(a, "-MMD")) {
                seen_md = 1;
                /* These two generate dependencies as a side effect.  They
                 * should work with the way we call cpp. */
            } else if (!strcmp(a, "-MG") || !strcmp(a, "-MP")) {
                /* These just modify the behaviour of other -M* options and do
                 * nothing by themselves. */
            } else if (!strcmp(a, "-MF") || !strcmp(a, "-MT") ||
                       !strcmp(a, "-MQ")) {
                if (!strcmp(a, "-MF")) {
                    seen_mf = 1;
                    if (argv[i+1] && !strcmp(argv[i+1], "-"))
                        return EXIT_LOCAL_CPP;
                }
                /* As above but with extra argument. */
                i++;
            } else if (!strncmp(a, "-MF", 3) || !strncmp(a, "-MT", 3) ||
                       !strncmp(a, "-MQ", 3)) {
                if (!strncmp(a, "-MF", 3)) {
                    seen_mf = 1;
                    if (!strcmp(a + 3, "-")) return EXIT_LOCAL_CPP;
                }
                /* As above, without extra argument. */
            } else if (a[1] == 'M') {
                /* -M(anything else) causes the preprocessor to
                    produce a list of make-style dependencies on
                    header files, either to stdout or to a local file.
                    It implies -E, so only the preprocessor is run,
                    not the compiler.  There would be no point trying
                    to distribute it even if we could. */
                rs_trace("%s implies -E (maybe) and must be local", a);
                return EXIT_DISTCC_FAILED;
            } else if (dcc_is_literal_option(a) || has_separate_operand(a)) {
                /* Skip separate option operands so headers/sources after
                 * -include/-I/etc. are not mistaken for positional inputs. */
                if (!argv[++i]) return EXIT_DISTCC_FAILED;
            } else if (!strcmp(a, "-march=native")) {
                if (allow_native) continue;
                rs_trace("-march=native generates code for local machine; "
                         "must be local");
                return EXIT_DISTCC_FAILED;
            } else if (!strcmp(a, "-mtune=native") || !strcmp(a, "-mcpu=native")) {
                if (allow_native) continue;
                rs_trace("-mtune=native optimizes for local machine; "
                         "must be local");
                return EXIT_DISTCC_FAILED;
            } else if (str_startswith("-Wa,", a)) {
                /* Look for assembler options that would produce output
                 * files and must be local.
                 *
                 * Writing listings to stdout could be supported but it might
                 * be hard to parse reliably. */
                if (strstr(a, ",-a") || strstr(a, "--MD")) {
                    rs_trace("%s must be local", a);
                    return EXIT_DISTCC_FAILED;
                }
            } else if (!strcmp(a, "-S")) {
                seen_opt_s = 1;
            } else if (!strcmp(a, "-fprofile-arcs")
                       || !strcmp(a, "-ftest-coverage")
		       || !strcmp(a, "--coverage")
		       || ((!strcmp(a, "-fprofile-generate") ||
                            str_startswith("-fprofile-generate=", a)) &&
                           !dcc_clang_driver_mode(argv[0]))
		       || ((!strncmp(a, "-fprofile-use", 13) ||
                            !strncmp(a, "-fauto-profile", 14)) &&
                           !dcc_clang_driver_mode(argv[0]))
		       || !strcmp(a, "-fprofile-correction")) {
                rs_log_info("compiler will emit/use profile info; must be local");
                return EXIT_DISTCC_FAILED;
            } else if (!strcmp(a, "-fpch-preprocess")) {
                return EXIT_DISTCC_FAILED;
            } else if (!strcmp(a, "-frepo")) {
                rs_log_info("compiler will emit .rpo files; must be local");
                return EXIT_DISTCC_FAILED;
            } else if (!strcmp(a, "-fmodules-ts") || !strcmp(a, "-fmodules") ||
                       str_startswith("-fmodule-", a) || str_startswith("-fdeps-", a)) {
                /* Module scans and compilation exchange local mapper, BMI and
                 * dependency files beyond the object/depfile RPC contract. */
                rs_trace("%s requires local module artifacts", a);
                return EXIT_DISTCC_FAILED;
            } else if (str_startswith("-x", a)) {
                const char *language = a[2] ? a + 2 : argv[++i];
                if (!language || str_endswith("-header", language) ||
                    (!str_startswith("c", language) &&
                     !str_startswith("objective-c", language) &&
                     strcmp("assembler", language) && strcmp("assembler-with-cpp", language) &&
                     strcmp("ir", language) &&
                     !str_startswith("go", language) &&
                     !str_startswith("hip", language))) {
                    rs_log_info("unsupported distributed language: %s", language ? language : "empty");
                    return EXIT_DISTCC_FAILED;
                }
            } else if (str_startswith("-dr", a)) {
                rs_log_info("gcc's debug option %s may write extra files; "
                            "running locally", a);
                return EXIT_DISTCC_FAILED;
            } else if (!strcmp(a, "-c")) {
                seen_opt_c = 1;
            } else if (!strcmp(a, "-o")) {
                /* Whatever follows must be the output */
                a = argv[++i];
                goto GOT_OUTPUT;
            } else if (str_startswith("-o", a)) {
                a += 2;         /* skip "-o" */
                goto GOT_OUTPUT;
            }
        } else {
            if (dcc_is_source(a)) {
                rs_trace("found input file \"%s\"", a);
                if (*input_file) {
                    rs_log_info("do we have two inputs?  i give up");
                    return EXIT_DISTCC_FAILED;
                }
                *input_file = a;
            } else if (str_endswith(".o", a)) {
              GOT_OUTPUT:
                if (!a || str_endswith(".gch", a) || str_endswith(".pch", a))
                    return EXIT_DISTCC_FAILED;
                rs_trace("found object/output file \"%s\"", a);
                if (*output_file) {
                    rs_log_info("called for link?  i give up");
                    return EXIT_DISTCC_FAILED;
                }
                *output_file = a;
            } else if (is_header_input(a)) {
                rs_log_info("header input \"%s\"; running locally", a);
                return EXIT_DISTCC_FAILED;
            } else {
                extra_positional = 1;
            }
        }
    }

    /* TODO: ccache has the heuristic of ignoring arguments that are not
     * extant files when looking for the input file; that's possibly
     * worthwhile.  Of course we can't do that on the server. */

    /* A literal -E operand (e.g. -MT -E) cannot select the worker's
     * preprocessed-text result contract for an object compilation. */
    if (!seen_opt_e && dcc_argv_search(argv, "-E"))
        return EXIT_LOCAL_CPP;
    /* With -E -MD, -o names the dependency file unless -MF is explicit.
     * -H reports header paths on stderr, including the worker's mount point. */
    if (seen_opt_e && ((seen_md && !seen_mf) || trace_headers || extra_positional))
        return EXIT_LOCAL_CPP;

    if (!seen_opt_c && !seen_opt_s && !seen_opt_e) {
        rs_log_info("compiler apparently called not for compile");
        return EXIT_DISTCC_FAILED;
    }

    if (!*input_file) {
        rs_log_info("no visible input file");
        return EXIT_DISTCC_FAILED;
    }

    if (dcc_source_needs_local(*input_file))
        return EXIT_DISTCC_FAILED;

    if (seen_opt_e && !*output_file) {
        static char stdout_name[] = "-";
        *output_file = stdout_name;
        dcc_note_compiled(*input_file, *output_file);
        return 0;
    }

    if (!*output_file) {
        /* This is a commandline like "gcc -c hello.c".  They want
         * hello.o, but they don't say so.  For example, the Ethereal
         * makefile does this.
         *
         * Note: this doesn't handle a.out, the other implied
         * filename, but that doesn't matter because it would already
         * be excluded by not having -c or -S.
         */
        char *ofile;

        /* -S takes precedence over -c, because it means "stop after
         * preprocessing" rather than "stop after compilation." */
        if (seen_opt_s) {
            if (dcc_output_from_source(*input_file, ".s", &ofile))
                return EXIT_DISTCC_FAILED;
        } else if (seen_opt_c) {
            if (dcc_output_from_source(*input_file, ".o", &ofile))
                return EXIT_DISTCC_FAILED;
        } else {
            rs_log_crit("this can't be happening(%d)!", __LINE__);
            return EXIT_DISTCC_FAILED;
        }
        rs_log_info("no visible output file, going to add \"-o %s\" at end",
                      ofile);
        dcc_argv_append(argv, strdup("-o"));
        dcc_argv_append(argv, ofile);
        *output_file = ofile;
    }

    dcc_note_compiled(*input_file, *output_file);

    if (!seen_opt_e && strcmp(*output_file, "-") == 0) {
        /* Different compilers may treat "-o -" as either "write to
         * stdout", or "write to a file called '-'".  We can't know,
         * so we just always run it locally.  Hopefully this is a
         * pretty rare case. */
        rs_log_info("output to stdout?  running locally");
        return EXIT_DISTCC_FAILED;
    }

    return 0;
}



/**
 * Used to change "-c" or "-S" to "-E", so that we get preprocessed
 * source.
 **/
int dcc_set_action_opt(char **a, const char *new_c)
{
    int gotone = 0;

    for (; *a; a++)
        if (dcc_is_literal_option(*a) && a[1]) {
            a++;
        } else if (!strcmp(*a, "-c") || !strcmp(*a, "-S")) {
            *a = strdup(new_c);
            if (*a == NULL) {
                rs_log_error("strdup failed");
                exit(EXIT_OUT_OF_MEMORY);
            }
            gotone = 1;
            /* keep going; it's not impossible they wrote "gcc -c -c
             * -c hello.c" */
        }

    if (!gotone) {
        rs_log_error("failed to find -c or -S");
        return EXIT_DISTCC_FAILED;
    } else {
        return 0;
    }
}



/**
 * Set -o to @p ofname. Callers reserve two extra argv slots if the
 * command can have implicit stdout.
 *
 * It's crucially important that in every case where an output file is
 * detected by dcc_scan_args(), it's also correctly identified here.
 * It might be better to make the code shared.
 **/
int dcc_set_output(char **a, const char *ofname)
{
    int i;

    for (i = 0; a[i]; i++)
        if (dcc_is_literal_option(a[i]) && a[i+1]) {
            i++;
        } else if (0 == strcmp(a[i], "-o") && a[i+1] != NULL) {
            rs_trace("changed output from \"%s\" to \"%s\"", a[i+1], ofname);
            free(a[i+1]);
            a[i+1] = strdup(ofname);
            if (a[i+1] == NULL) {
                rs_log_crit("failed to allocate space for output parameter");
                return EXIT_OUT_OF_MEMORY;
            }
            dcc_trace_argv("command after", a);
            return 0;
        } else if (0 == strncmp(a[i], "-o", 2)) {
            char *newptr;
            rs_trace("changed output from \"%s\" to \"%s\"", a[i]+2, ofname);
            free(a[i]);
            if (asprintf(&newptr, "-o%s", ofname) == -1) {
                rs_log_crit("failed to allocate space for output parameter");
                return EXIT_OUT_OF_MEMORY;
            }
            a[i] = newptr;
            dcc_trace_argv("command after", a);
            return 0;
        }

    a[i] = strdup("-o");
    if (!a[i]) return EXIT_OUT_OF_MEMORY;
    a[i+1] = strdup(ofname);
    a[i+2] = NULL;
    return a[i+1] ? 0 : EXIT_OUT_OF_MEMORY;
}

/**
 * Change input file to a copy of @p ifname; called on compiler.
 * Frees the old value.
 *
 * @todo Unify this with dcc_scan_args
 *
 * @todo Test this by making sure that when the modified arguments are
 * run through scan_args, the new ifname is identified as the input.
 **/
int dcc_set_input(char **a, char *ifname)
{
    int i;

    /* Only positional arguments can be sources. With -S, both -o out.s
     * and -oout.s can precede the input and look like assembler sources. */
    for (i = 1; a[i]; i++)
        if ((dcc_is_literal_option(a[i]) || has_separate_operand(a[i]) ||
             !strcmp(a[i], "-o")) && a[i+1]) {
            i++;
        } else if (a[i][0] != '-' && dcc_is_source(a[i])) {
            rs_trace("changed input from \"%s\" to \"%s\"", a[i], ifname);
            free(a[i]);
            a[i] = strdup(ifname);
            if (a[i] == NULL) {
                rs_log_crit("failed to allocate space for input parameter");
                return EXIT_OUT_OF_MEMORY;
            }
            dcc_trace_argv("command after", a);
            return 0;
        }

    rs_log_error("failed to find input file");
    return EXIT_DISTCC_FAILED;
}

/* Own the rewritten vector and preserve the original source identity when
 * Clang needs a rooted frontend or uses the module name for PGO. */
int dcc_clang_command(char ***argv, const char *root, const char *original,
                      const char *cwd, int inputs, int *using_helper)
{
    int argc = dcc_argv_len(*argv), frontend = inputs > 1;
    for (int i = 1; i < argc; ++i)
        if (!strcmp((*argv)[i], "-fprofile-generate") ||
            !strncmp((*argv)[i], "-fprofile-generate=", 19)) frontend = 1;
    if (using_helper) *using_helper = frontend;
    if (!frontend) return 0;
    char path[PATH_MAX];
    const char *prefix[] = {dcc_helper_path("distcc-clang", path),
                           root, original, cwd, "preprocessed"};
    char **wrapped = calloc(argc + 6, sizeof(char *));
    if (!wrapped) return EXIT_OUT_OF_MEMORY;
    for (int i = 0; i < 5; ++i) {
        if (!(wrapped[i] = strdup(prefix[i]))) {
            dcc_free_argv(wrapped);
            return EXIT_OUT_OF_MEMORY;
        }
    }
    memcpy(wrapped + 5, *argv, (argc + 1) * sizeof(char *));
    free(*argv);
    *argv = wrapped;
    return 0;
}

/* Subroutine of dcc_expand_preprocessor_options().
 * Calculate how many extra arguments we'll need to convert
 * a "-Wp,..." option into regular gcc options.
 * Returns the number of extra arguments needed.
 */
static int count_extra_args(char *dash_Wp_option) {
    int extra_args = 0;
    char *comma = dash_Wp_option + strlen("-Wp");
    while (comma != NULL) {
        char *opt = comma + 1;
        comma = strchr(opt, ',');
        if (str_startswith("-MD,", opt) ||
            str_startswith("-MMD,", opt))
        {
            char *filename = comma + 1;
            comma = strchr(filename, ',');
            extra_args += 3;  /* "-MD", "-MF", filename. */
        } else {
            extra_args++;
        }
    }
    return extra_args;
}

/* Subroutine of dcc_expand_preprocessor_options().
 * Convert a "-Wp,..." option into one or more regular gcc options.
 * Copy the resulting gcc options to dest_argv, which should be
 * pre-allocated by the caller.
 * Destructively modifies dash_Wp_option as it goes.
 * Returns 0 on success, nonzero for error (out of memory).
 */
static int copy_extra_args(char **dest_argv, char *dash_Wp_option,
                           int extra_args) {
    int i = 0;
    char *comma = dash_Wp_option + strlen("-Wp");
    while (comma != NULL) {
        char *opt = comma + 1;
        comma = strchr(opt, ',');
        if (comma) *comma = '\0';
        dest_argv[i] = strdup(opt);
        if (!dest_argv[i]) return EXIT_OUT_OF_MEMORY;
        i++;
        if (strcmp(opt, "-MD") == 0 || strcmp(opt, "-MMD") == 0) {
            char *filename;
            if (!comma) {
                rs_log_warning("'-Wp,-MD' or '-Wp,-MMD' option is missing "
                               "filename argument");
                break;
            }
            filename = comma + 1;
            comma = strchr(filename, ',');
            if (comma) *comma = '\0';
            dest_argv[i] = strdup("-MF");
            if (!dest_argv[i]) return EXIT_OUT_OF_MEMORY;
            i++;
            dest_argv[i] = strdup(filename);
            if (!dest_argv[i]) return EXIT_OUT_OF_MEMORY;
            i++;
        }
    }
    assert(i == extra_args);
    return 0;
}


/*
 * Convert any "-Wp," options into regular gcc options.
 * We do this because it simplifies the command-line
 * option handling elsewhere; this is the only place
 * that needs to parse "-Wp," options.
 * Returns 0 on success, nonzero for error (out of memory).
 *
 * The argv array pointed to by argv_ptr when this function
 * is called must have been dynamically allocated.  It remains
 * the caller's responsibility to deallocate it.
 */
int dcc_expand_preprocessor_options(char ***argv_ptr) {
    int i, j, ret;
    char **argv = *argv_ptr;
    char **new_argv;
    int argc = dcc_argv_len(argv);
    for (i = 0; argv[i]; i++) {
        if (str_startswith("-Wp,", argv[i])) {
            /* First, calculate how many extra arguments we'll need. */
            int extra_args = count_extra_args(argv[i]);
            assert(extra_args >= 1);

            new_argv = calloc(argc + extra_args, sizeof(char *));
            if (!new_argv) {
                return EXIT_OUT_OF_MEMORY;
            }
            for (j = 0; j < i; j++) {
                new_argv[j] = argv[j];
            }
            if ((ret = copy_extra_args(new_argv + i, argv[i],
                                       extra_args)) != 0) {
                free(new_argv);
                return ret;
            }
            for (j = i + 1; j <= argc; j++) {
                new_argv[j + extra_args - 1] = argv[j];
            }
            free(argv);
            *argv_ptr = argv = new_argv;
            i += extra_args - 1;
            argc += extra_args - 1;
        }
    }
    return 0;
}
