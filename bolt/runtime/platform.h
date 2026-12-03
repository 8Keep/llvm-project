//===- bolt/runtime/platform.h - Runtime target features --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef BOLT_RUNTIME_PLATFORM_H
#define BOLT_RUNTIME_PLATFORM_H

// BOLT links the arm64 Darwin runtime as ELF, with Darwin's syscall ABI.
#if defined(__APPLE__) && defined(__aarch64__) && defined(__ELF__)
#define BOLT_RT_DARWIN_ELF
#endif

// Hugify uses Linux transparent huge pages and a target-specific trampoline.
#if !defined(__APPLE__) &&                                                     \
    (defined(__x86_64__) || defined(__aarch64__) || defined(__arm64__))
#define BOLT_RT_HAS_HUGIFY
#endif

#endif
