// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

// See merge_blocks.h. Compiled without RTTI, as CIRCT is: a class derived from one of MLIR's needs its typeinfo
// otherwise, which MLIR's archives do not have. The rules are those of lib/Dialect/SV/Transforms/HWCleanup.cpp.

#include "merge_blocks.h"

#include <cassert>
#include <vector>

#include <circt/Dialect/HW/HWOps.h>
#include <circt/Dialect/SV/SVAttributes.h>
#include <circt/Dialect/SV/SVOps.h>
#include <circt/Support/ProceduralRegionTrait.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/STLExtras.h>
#include <mlir/IR/OperationSupport.h>
#include <mlir/Interfaces/SideEffectInterfaces.h>

namespace
{
using mlir::Operation;
using mlir::Region;

// Operations of which each is to be merged into the next, in the order of the region
using Run = llvm::SmallVector<Operation *, 2>;

// Same operation, attributes and operands, whatever is in the regions
struct AlwaysInfo : public llvm::DenseMapInfo<Operation *>
{
    static unsigned getHashValue(const Operation *const op)
    {
        return mlir::OperationEquivalence::computeHash(
            const_cast<Operation *>(op), mlir::OperationEquivalence::directHashValue,
            mlir::OperationEquivalence::ignoreHashValue, mlir::OperationEquivalence::IgnoreLocations);
    }

    static bool isEqual(const Operation *const a, const Operation *const b)
    {
        if (a == b)
        {
            return true;
        }

        if (!a || !b)
        {
            return false;
        }

        Operation *const lhs = const_cast<Operation *>(a);
        Operation *const rhs = const_cast<Operation *>(b);

        return (lhs->getName() == rhs->getName()) && (lhs->getAttrDictionary() == rhs->getAttrDictionary()) &&
               llvm::equal(lhs->getOperands(), rhs->getOperands());
    }
};

// Puts what is in region from before what is in region to
void Prepend(Region &to, Region &from)
{
    assert(to.getBlocks().size() <= 1 && from.getBlocks().size() <= 1);

    if (from.empty())
    {
        return;
    }

    if (to.empty())
    {
        to.getBlocks().splice(to.end(), from.getBlocks());
        return;
    }

    to.front().getOperations().splice(to.front().begin(), from.front().getOperations());
}

// The last operation is the one that stays. It is given the others' contents from the back, so that each moves once
void Merge(const llvm::ArrayRef<Operation *> run)
{
    Operation *last = nullptr;

    for (Operation *const op : llvm::reverse(run))
    {
        // An operation with attributes is merged with neither neighbour
        if (last && !circt::sv::hasSVAttributes(op) && !circt::sv::hasSVAttributes(last))
        {
            for (unsigned i = 0; i < last->getNumRegions(); i++)
            {
                Prepend(last->getRegion(i), op->getRegion(i));
            }

            op->erase();
        }
        else
        {
            last = op;
        }
    }
}

void MergeInRegionsOf(Operation &op);

void MergeInNestedRegions(mlir::Block &body)
{
    for (Operation &op : body)
    {
        if (op.getNumRegions() != 0)
        {
            MergeInRegionsOf(op);
        }
    }
}

// Always blocks, `ifdefs and initial blocks, anywhere in the region
void MergeInGraphRegion(Region &region)
{
    if (region.getBlocks().size() != 1)
    {
        return;
    }

    mlir::Block &body = region.front();

    std::vector<Run> runs;
    llvm::DenseMap<Operation *, size_t, AlwaysInfo> alwaysRuns;
    llvm::SmallDenseMap<mlir::Attribute, size_t, 4> ifdefRuns;
    Run initial;

    const auto append = [&](auto &indices, const auto &key, Operation &op)
    {
        const auto [it, inserted] = indices.try_emplace(key, runs.size());

        if (inserted)
        {
            runs.emplace_back();
        }

        runs[it->second].push_back(&op);
    };

    for (Operation &op : body)
    {
        if (mlir::isa<circt::sv::AlwaysOp, circt::sv::AlwaysFFOp>(op))
        {
            append(alwaysRuns, &op, op);
        }
        else if (auto ifdef = mlir::dyn_cast<circt::sv::IfDefOp>(op))
        {
            append(ifdefRuns, mlir::Attribute(ifdef.getCondAttr()), op);
        }
        else if (mlir::isa<circt::sv::InitialOp>(op))
        {
            initial.push_back(&op);
        }
    }

    for (const Run &run : runs)
    {
        Merge(run);
    }

    Merge(initial);

    MergeInNestedRegions(body);
}

// Ifs and `ifdefs of the same condition that nothing with a side effect separates
void MergeInProceduralRegion(Region &region)
{
    if (region.getBlocks().size() != 1)
    {
        return;
    }

    mlir::Block &body = region.front();

    const auto canFollow = [](Operation *const previous, Operation &op)
    {
        if (auto ifdef = mlir::dyn_cast<circt::sv::IfDefProceduralOp>(op))
        {
            auto previousIfdef = mlir::dyn_cast_or_null<circt::sv::IfDefProceduralOp>(previous);

            return previousIfdef && (ifdef.getCond() == previousIfdef.getCond());
        }

        if (auto ifOp = mlir::dyn_cast<circt::sv::IfOp>(op))
        {
            auto previousIf = mlir::dyn_cast_or_null<circt::sv::IfOp>(previous);

            return previousIf && (ifOp.getCond() == previousIf.getCond());
        }

        return false;
    };

    std::vector<Run> runs;
    Operation *lastWithSideEffect = nullptr;

    for (Operation &op : body)
    {
        if (mlir::isMemoryEffectFree(&op))
        {
            continue;
        }

        if (canFollow(lastWithSideEffect, op))
        {
            runs.back().push_back(&op);
        }
        else if (mlir::isa<circt::sv::IfDefProceduralOp, circt::sv::IfOp>(op))
        {
            runs.push_back({&op});
        }

        lastWithSideEffect = &op;
    }

    for (const Run &run : runs)
    {
        Merge(run);
    }

    MergeInNestedRegions(body);
}

void MergeInRegionsOf(Operation &op)
{
    const bool isProcedural = op.hasTrait<circt::ProceduralRegion>();

    for (Region &region : op.getRegions())
    {
        if (isProcedural)
        {
            MergeInProceduralRegion(region);
        }
        else
        {
            MergeInGraphRegion(region);
        }
    }
}

struct MergeBlocksPass : public mlir::PassWrapper<MergeBlocksPass, mlir::OperationPass<circt::hw::HWModuleOp>>
{
    MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(MergeBlocksPass)

    llvm::StringRef getName() const override { return "MergeBlocks"; }

    void runOnOperation() override { MergeInGraphRegion(getOperation().getBody()); }
};
} // namespace

std::unique_ptr<mlir::Pass> CreateMergeBlocksPass() { return std::make_unique<MergeBlocksPass>(); }
