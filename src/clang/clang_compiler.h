/* Compiler ownership in a disposable job process.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef DCC_CLANG_COMPILER_H
#define DCC_CLANG_COMPILER_H

#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/TextDiagnosticBuffer.h>
#include <llvm/Support/BuryPointer.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <memory>

// The driver normally requests DisableFree because the process exits after
// compilation. Honor that contract in our isolated children as well. This
// owner must not be used by the long-lived analyzer or library-cache parent.
struct DccCompilerDeleter {
    void operator()(clang::CompilerInstance *compiler) const {
        if (!compiler->getFrontendOpts().DisableFree) { delete compiler; return; }
        // Serialized diagnostics and their streams must still be finalized.
        // ToolInvocation may lend a consumer; its caller retains ownership.
        if (compiler->hasDiagnostics()) compiler->getDiagnostics().takeClient().reset();
        llvm::BuryPointer(compiler);
    }
};
using DccChildCompiler = std::unique_ptr<clang::CompilerInstance, DccCompilerDeleter>;

inline bool dcc_parse_compiler_invocation(clang::CompilerInstance &compiler,
    llvm::ArrayRef<const char *> args, const char *argv0 = nullptr) {
    // Like cc1_main, buffer argument diagnostics until the invocation supplies
    // the warning policy and diagnostic output settings for the real engine.
    clang::DiagnosticOptions options;
    clang::TextDiagnosticBuffer buffer;
    clang::DiagnosticsEngine diagnostics(clang::DiagnosticIDs::create(), options, &buffer, false);
    bool parsed = clang::CompilerInvocation::CreateFromArgs(
        compiler.getInvocation(), args, diagnostics, argv0);
    if (!compiler.hasVirtualFileSystem())
        compiler.createVirtualFileSystem(llvm::vfs::getRealFileSystem(), &buffer);
    compiler.createDiagnostics();
    buffer.FlushDiagnostics(compiler.getDiagnostics());
    return parsed && !compiler.getDiagnostics().hasErrorOccurred();
}

#endif
