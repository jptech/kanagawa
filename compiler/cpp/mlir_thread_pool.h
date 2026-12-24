// The threads that MLIR runs passes on (MlirModule::Generate).
//
// LLVM's own pool starts its threads with the platform's default stack. On
// Windows that is what the executable that loaded this library reserves, 1 MB
// for kanagawa.exe, which CIRCT's recursive passes can use up on the deep
// expressions of an unoptimised design. The threads of this one have more than
// any main thread has.
#pragma once

#include <memory>

#include <llvm/Support/ThreadPool.h>

// Threads start when there is work for them, up to maxThreads
std::unique_ptr<llvm::ThreadPoolInterface> CreateMlirThreadPool(unsigned maxThreads);
