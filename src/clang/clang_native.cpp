/* Execute local driver jobs with resident libraries and isolated compiler state.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include <clang/Driver/Compilation.h>
#include <clang/Driver/Driver.h>
#include <clang/Driver/Job.h>
#include <clang/Driver/ToolChain.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <clang/FrontendTool/Utils.h>
#include <clang/Tooling/Tooling.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <lld/Common/Driver.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <functional>
#include "clang_codegen.h"
#include "clang_compiler.h"
#include "clang_pch.h"
#include "compiler_command.h"
#include "link_inputs.h"
#include "lto_backend.h"
#include "../native_worker.h"

LLD_HAS_DRIVER(elf)

extern "C" int dcc_clang_frontend(char **, char ***, char ***, int, bool);
extern "C" int dcc_clang_link_plan(char **, char ***);
extern "C" int dcc_clang_inputs(char **, char ***, char ***);

namespace {
int isolated(const std::function<int()> &run) {
    llvm::outs().flush(); llvm::errs().flush();
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        int status = run();
        llvm::outs().flush(); llvm::errs().flush();
        _exit(status);
    }
    int status;
    while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

class ResidentCommand : public clang::driver::Command {
    bool single;
public:
    ResidentCommand(const Command &command, bool single) : Command(command), single(single) {}
    int Execute(llvm::ArrayRef<std::optional<llvm::StringRef>> redirects,
                std::string *error, bool *failed) const override {
        if (!redirects.empty())
            return Command::Execute(redirects, error, failed);
        // Clang reads this output even when the linker returns success.
        // A stale true value makes it treat a null command as a failed job.
        if (failed) *failed = false;
        auto link = [&] {
            llvm::SmallVector<const char *> command{getExecutable()};
            command.append(getArguments());
            return lld::lldMain(command, llvm::outs(), llvm::errs(),
                                {{lld::Gnu, &lld::elf::link}}).retCode;
        };
        return single ? link() : isolated(link);
    }
};

int compile_cc1(llvm::ArrayRef<const char *> command) {
    auto invocation = std::make_shared<clang::CompilerInvocation>();
    DccChildCompiler instance(new clang::CompilerInstance(invocation));
    auto cc1 = command.drop_front(2);
    if (!dcc_parse_compiler_invocation(*instance, cc1, command.front())) return 1;
    llvm::SmallString<256> cwd;
    bool have_cwd = !llvm::sys::fs::current_path(cwd);
    std::optional<dcc_pch::Session> pch;
    if (have_cwd) {
        pch.emplace(*instance, cc1, cwd);
        pch->prepare();
    }
    bool ok;
    if (auto result = dcc_clang_codegen(*instance)) ok = *result;
    else ok = clang::ExecuteCompilerInvocation(instance.get());
    if (pch) pch->finish(ok);
    return ok ? 0 : 1;
}

int run(llvm::ArrayRef<const char *> original) {
    if (original.size() >= 2 && llvm::StringRef(original[1]) == "-cc1")
        return compile_cc1(original);
    // Let Clang expand driver-name defaults before explicit options override them.
    std::vector<std::string> command(original.begin(), original.end());
    clang::tooling::addTargetAndModeForProgramName(command, original.front());
    llvm::SmallVector<const char *> args;
    for (const auto &argument : command) args.push_back(argument.c_str());
    int status = 1;
    {
        auto options = clang::CreateAndPopulateDiagOpts(args);
        auto *printer = new clang::TextDiagnosticPrinter(llvm::errs(), *options);
        printer->setPrefix(llvm::sys::path::filename(args[0]).str());
        auto diagnostics = clang::CompilerInstance::createDiagnostics(
            *llvm::vfs::getRealFileSystem(), *options, printer);
        clang::driver::Driver driver(args[0], llvm::sys::getDefaultTargetTriple(), *diagnostics);
        driver.setTargetAndMode(clang::driver::ToolChain::getTargetAndModeFromProgramName(args[0]));
        bool single = false;
        auto cc1 = [&](llvm::SmallVectorImpl<const char *> &command) {
            // Assembly and other specialized cc1 tools retain native execution.
            if (command.size() < 2 || llvm::StringRef(command[1]) != "-cc1") {
                llvm::SmallVector<llvm::StringRef> strings(command.begin(), command.end());
                return llvm::sys::ExecuteAndWait(command[0], strings);
            }
            auto compile = [&] { return compile_cc1(command); };
            // The enclosing driver is already a per-invocation child. A single
            // phase cannot leak compiler state into another phase or job.
            return single ? compile() : isolated(compile);
        };
        driver.CC1Main = cc1;
        std::unique_ptr<clang::driver::Compilation> compilation(driver.BuildCompilation(args));
        if (compilation && !compilation->containsError() && !diagnostics->hasErrorOccurred()) {
            std::vector<std::unique_ptr<clang::driver::Command>> originals;
            // This Compilation owns a mutable list. LLVM 22 exposes it only
            // through a const accessor; preserve all other job subclasses.
            auto &jobs = const_cast<clang::driver::JobList::list_type &>(compilation->getJobs().getJobs());
            single = jobs.size() == 1;
            for (auto &job : jobs) {
                if (llvm::sys::fs::equivalent(job->getExecutable(), DCC_LLD_PATH)) {
                    auto replacement = std::make_unique<ResidentCommand>(*job, single);
                    originals.push_back(std::move(job));
                    job = std::move(replacement);
                }
            }
            llvm::SmallVector<std::pair<int, const clang::driver::Command *>> failed;
            status = driver.ExecuteCompilation(*compilation, failed);
            if (!status && !failed.empty()) status = failed.front().first;
        }
        llvm::outs().flush(); llvm::errs().flush();
    }
    return status;
}
int prepare(int fd, char **args, unsigned operation, int journal, bool templated) {
    char **command = nullptr, **roots = nullptr;
    auto cleanup = llvm::scope_exit([&] {
        for (auto values : {command, roots}) {
            if (values) for (char **p = values; *p; ++p) free(*p);
            free(values);
        }
    });
    int error;
    switch (operation) {
    case 'L': error = dcc_clang_link_plan(args, &command); break;
    case 'I': error = dcc_clang_inputs(args, &command, &roots); break;
    case 'P': error = dcc_clang_frontend(args, &command, &roots, journal, templated); break;
    default: return 1;
    }
    if (error) return 1;
    // The complete input is now owned in memory. Reuse its file for the reply.
    if (ftruncate(fd, 0) || lseek(fd, 0, SEEK_SET) < 0) return 1;
    if (operation == 'L') {
        int32_t bytes = dcc_small_link_bytes(command);
        if (write(fd, &bytes, sizeof(bytes)) != sizeof(bytes)) return 1;
    }
    return dcc_argv_file_write(fd, "ARGC", "ARGV", command) ||
           (roots && dcc_argv_file_write(fd, "ARGC", "ARGV", roots));
}
int execute(int fd, unsigned operation, int journal) {
    CompilerCommand command;
    if (!command.read(fd, 3)) {
        llvm::errs() << "distcc: invalid complete compiler command file\n";
        return 1;
    }
    char **directory = command[0], **argv = command[1];
    if (!directory[0] || !directory[1] || !argv[0] ||
        (directory[2] && (operation != 'P' || strcmp(directory[2], "template") || directory[3]))) {
        llvm::errs() << "distcc: invalid local compiler command\n";
        return 1;
    }
    if (chdir(directory[0])) {
        llvm::errs() << "distcc: " << directory[0] << ": " << strerror(errno) << '\n';
        return 1;
    }
    char **previous = environ;
    auto restore = llvm::scope_exit([&] { environ = previous; });
    environ = command[2];
    argv[0] = directory[1];
    llvm::SmallVector<const char *> args;
    if (operation == 'N')
        return argv[1] && !argv[2] ? dcc_lto_plan(argv[1], fd) : 1;
    if (operation == 'A' || operation == 'M')
        return argv[1] && !argv[2] ? dcc_lto_local(argv[1], operation) : 1;
    if (operation == 'B') {
        if (!argv[1]) return 1;
        if (!llvm::sys::fs::equivalent(argv[1], DCC_LLD_PATH)) {
            execvp(argv[1], argv+1);
            llvm::errs() << argv[1] << ": " << strerror(errno) << '\n';
            return 1;
        }
        for (char **p = argv+1; *p; ++p) args.push_back(*p);
        return lld::lldMain(args, llvm::outs(), llvm::errs(), {{lld::Gnu, &lld::elf::link}}).retCode;
    }
    if (operation == 'C') {
        for (char **p = argv; *p; ++p) args.push_back(*p);
        return run(args);
    }
    return prepare(fd, argv, operation, journal, directory[2] != nullptr);
}
}

int dcc_clang_native_worker(int fd) {
    return dcc_native_worker(fd, [](int request, unsigned operation) {
        int result = execute(request, operation, -1);
        llvm::outs().flush(); llvm::errs().flush();
        return result;
    }, [](int request, unsigned operation, int journal) {
        int result = execute(request, operation, journal);
        llvm::outs().flush(); llvm::errs().flush();
        return result;
    });
}
