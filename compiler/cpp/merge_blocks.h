// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

// kgrust: what circt::sv::createHWCleanup merges, in linear time.
//
// That pass goes through a module and merges each always block, `ifdef and initial block into the next one of its kind,
// and does the same with neighbouring ifs inside. All that was merged before moves again each time, and moving an
// operation from block to block costs a write to it: with n blocks of one clock that is n * n / 2. An unoptimised design
// has tens of thousands in one module.
#pragma once

#include <memory>

#include <mlir/Pass/Pass.h>

// To run on each circt::hw::HWModuleOp before createHWCleanup, which then has nothing left to merge. The result is what
// that pass would have made
std::unique_ptr<mlir::Pass> CreateMergeBlocksPass();
