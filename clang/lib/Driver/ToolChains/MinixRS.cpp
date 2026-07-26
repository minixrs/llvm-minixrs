//===--- MinixRS.cpp - minixrs ToolChain Implementation ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MinixRS.h"
#include "clang/Driver/CommonArgs.h"
#include "clang/Driver/Compilation.h"
#include "clang/Driver/Driver.h"
#include "clang/Options/Options.h"
#include "llvm/Option/ArgList.h"
#include "llvm/Support/Path.h"

using namespace clang::driver;
using namespace clang::driver::toolchains;
using namespace clang::driver::tools;
using namespace clang;
using namespace llvm::opt;

void minixrs::Linker::ConstructJob(Compilation &C, const JobAction &JA,
                                   const InputInfo &Output,
                                   const InputInfoList &Inputs,
                                   const ArgList &Args,
                                   const char *LinkingOutput) const {
  const auto &ToolChain = static_cast<const MinixRS &>(getToolChain());
  const Driver &D = ToolChain.getDriver();

  ArgStringList CmdArgs;

  // Silence warning for "clang -g foo.o -o foo"
  Args.ClaimAllArgs(options::OPT_g_Group);
  // and "clang -emit-llvm foo.o -o foo"
  Args.ClaimAllArgs(options::OPT_emit_llvm);
  // and for "clang -w foo.o -o foo". Other warning options are already
  // handled somewhere else.
  Args.ClaimAllArgs(options::OPT_w);
  // -shared asks for an output kind the platform does not have: no shared
  // objects, no dynamic linker (docs/sysroot-layout.md). Ignoring it would
  // hand back a static executable under a .so name, so it is an error and not
  // an unused-argument warning.
  if (const Arg *A = Args.getLastArg(options::OPT_shared))
    D.Diag(diag::err_drv_unsupported_opt_for_target)
        << A->getSpelling() << ToolChain.getTripleString();

  // -pie, -no-pie and -rdynamic name properties of an executable that this
  // platform pins rather than a different output kind, so accept and ignore
  // them: build systems pass them unconditionally, and the artifact is the one
  // minixrs wants either way.
  Args.ClaimAllArgs(options::OPT_pie);
  Args.ClaimAllArgs(options::OPT_no_pie);
  Args.ClaimAllArgs(options::OPT_rdynamic);

  if (!D.SysRoot.empty())
    CmdArgs.push_back(Args.MakeArgString("--sysroot=" + D.SysRoot));

  // Static-only platform: no .so, no dynamic linker, no syslibdir. -static is
  // unconditional rather than a default, so it holds even when the user passes
  // options that would otherwise imply dynamic linking.
  CmdArgs.push_back("-static");

  // minixrs D13: the kernel's loader requires every PT_LOAD to be page aligned
  // in both vaddr and file offset, at a 4 KiB page.
  CmdArgs.push_back("-z");
  CmdArgs.push_back("max-page-size=4096");
  CmdArgs.push_back("-z");
  CmdArgs.push_back("separate-loadable-segments");

  CmdArgs.push_back("--eh-frame-hdr");

  if (Args.hasArg(options::OPT_s))
    CmdArgs.push_back("-s");

  assert((Output.isFilename() || Output.isNothing()) && "Invalid output.");
  if (Output.isFilename()) {
    CmdArgs.push_back("-o");
    CmdArgs.push_back(Output.getFilename());
  }

  // crt1.o is the C-side brand emitter (tooling/docs/abi-note.md); it has to
  // come from the sysroot, not from a host toolchain.
  if (!Args.hasArg(options::OPT_nostdlib, options::OPT_nostartfiles,
                   options::OPT_r)) {
    CmdArgs.push_back(Args.MakeArgString(ToolChain.GetFilePath("crt1.o")));
    CmdArgs.push_back(Args.MakeArgString(ToolChain.GetFilePath("crti.o")));
  }

  Args.addAllArgs(CmdArgs, {options::OPT_L, options::OPT_u,
                            options::OPT_T_Group, options::OPT_t});
  ToolChain.AddFilePathLibArgs(Args, CmdArgs);

  if (D.isUsingLTO())
    addLTOOptions(ToolChain, Args, CmdArgs, Output, Inputs,
                  D.getLTOMode() == LTOK_Thin);

  addLinkerCompressDebugSectionsOption(ToolChain, Args, CmdArgs);
  AddLinkerInputs(ToolChain, Inputs, Args, CmdArgs, JA);

  if (!Args.hasArg(options::OPT_nostdlib, options::OPT_nodefaultlibs,
                   options::OPT_r)) {
    if (D.CCCIsCXX() && ToolChain.ShouldLinkCXXStdlib(Args)) {
      ToolChain.AddCXXStdlibLibArgs(Args, CmdArgs);
      CmdArgs.push_back("-lm");
    }
    // Silence warnings when linking C code with a C++ '-stdlib' argument.
    Args.ClaimAllArgs(options::OPT_stdlib_EQ);

    ToolChain.addProfileRTLibs(Args, CmdArgs);
    AddRunTimeLibs(ToolChain, D, CmdArgs, Args);

    // musl is a single library: -lpthread, -lm and friends have no separate
    // implementation, so libc is the whole C runtime.
    if (!Args.hasArg(options::OPT_nolibc))
      CmdArgs.push_back("-lc");
  }

  if (!Args.hasArg(options::OPT_nostdlib, options::OPT_nostartfiles,
                   options::OPT_r))
    CmdArgs.push_back(Args.MakeArgString(ToolChain.GetFilePath("crtn.o")));

  const char *Exec = Args.MakeArgString(ToolChain.GetLinkerPath());
  C.addCommand(std::make_unique<Command>(JA, *this,
                                         ResponseFileSupport::AtFileCurCP(),
                                         Exec, CmdArgs, Inputs, Output));
}

MinixRS::MinixRS(const Driver &D, const llvm::Triple &Triple,
                 const ArgList &Args)
    : ToolChain(D, Triple, Args) {
  // ld.lld is installed alongside clang in $MINIXRS_SDK/bin.
  getProgramPaths().push_back(getDriver().Dir);

  SmallString<128> P(computeSysRoot());
  llvm::sys::path::append(P, "usr", "lib");
  getFilePaths().push_back(std::string(P));
}

std::string MinixRS::computeSysRoot() const {
  const Driver &D = getDriver();
  if (!D.SysRoot.empty())
    return D.SysRoot;

  // The SDK is relocatable — only $MINIXRS_SDK is contractual, and nothing may
  // hard-code it (tooling/docs/sysroot-layout.md). clang lives in
  // $MINIXRS_SDK/bin and the sysroot in $MINIXRS_SDK/sysroot, so derive one
  // from the other instead of baking in a configure-time DEFAULT_SYSROOT. The
  // dots are folded out so the crt and -L paths that reach the link line are
  // the canonical sysroot paths rather than "bin/../sysroot".
  SmallString<128> P(D.Dir);
  llvm::sys::path::append(P, "..", "sysroot");
  llvm::sys::path::remove_dots(P, /*remove_dot_dot=*/true);
  return std::string(P);
}

Tool *MinixRS::buildLinker() const { return new tools::minixrs::Linker(*this); }

ToolChain::RuntimeLibType
MinixRS::GetRuntimeLibType(const ArgList &Args) const {
  if (Arg *A = Args.getLastArg(options::OPT_rtlib_EQ)) {
    StringRef Value = A->getValue();
    if (Value != "compiler-rt")
      getDriver().Diag(clang::diag::err_drv_invalid_rtlib_name)
          << A->getAsString(Args);
  }

  return ToolChain::RLT_CompilerRT;
}

ToolChain::CXXStdlibType MinixRS::GetCXXStdlibType(const ArgList &Args) const {
  if (Arg *A = Args.getLastArg(options::OPT_stdlib_EQ)) {
    StringRef Value = A->getValue();
    if (Value != "libc++")
      getDriver().Diag(diag::err_drv_invalid_stdlib_name)
          << A->getAsString(Args);
  }

  return ToolChain::CST_Libcxx;
}

void MinixRS::AddClangSystemIncludeArgs(const ArgList &DriverArgs,
                                        ArgStringList &CC1Args) const {
  const Driver &D = getDriver();

  if (DriverArgs.hasArg(options::OPT_nostdinc))
    return;

  if (!DriverArgs.hasArg(options::OPT_nobuiltininc)) {
    SmallString<128> ResourceInc(D.ResourceDir);
    llvm::sys::path::append(ResourceInc, "include");
    addSystemInclude(DriverArgs, CC1Args, ResourceInc);
  }

  if (DriverArgs.hasArg(options::OPT_nostdlibinc))
    return;

  SmallString<128> SysInc(computeSysRoot());
  llvm::sys::path::append(SysInc, "usr", "include");
  addExternCSystemInclude(DriverArgs, CC1Args, SysInc.str());
}
