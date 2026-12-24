// See export_modules.h. Compiled without RTTI, as CIRCT is: the exporter's state contains classes that are derived from
// CIRCT's, whose typeinfo is needed otherwise, which CIRCT's archives do not have.

#include "export_modules.h"

#include <algorithm>
#include <atomic>
#include <numeric>

#include <circt/Conversion/ExportVerilog.h>
#include <circt/Support/LoweringOptions.h>
#include <llvm/Support/FormattedStream.h>
#include <llvm/Support/ThreadPool.h>
#include <mlir/IR/Threading.h>

#include "Conversion/ExportVerilog/ExportVerilogInternals.h"

std::vector<size_t> LargestFirst(mlir::MLIRContext *context, const std::vector<mlir::Operation *> &ops)
{
    std::vector<size_t> sizes(ops.size());

    mlir::parallelFor(context, 0, ops.size(),
                      [&](const size_t i)
                      {
                          size_t size = 0;

                          if (ops[i])
                          {
                              ops[i]->walk([&](mlir::Operation *) { size++; });
                          }

                          sizes[i] = size;
                      });

    std::vector<size_t> order(ops.size());
    std::iota(order.begin(), order.end(), 0);

    llvm::stable_sort(order, [&](const size_t a, const size_t b) { return sizes[a] > sizes[b]; });

    return order;
}

// That pass starts the modules in the order of the design, so that all may wait for a large one in the end. It then
// copies all text into one string, through a stream that looks at each character.
mlir::LogicalResult ExportModules(mlir::ModuleOp design, std::vector<std::string> &text)
{
    using circt::ExportVerilog::SharedEmitterState;

    mlir::MLIRContext *const context = design.getContext();

    const circt::LoweringOptions options(design);

    SharedEmitterState emitter(design, options, circt::ExportVerilog::legalizeGlobalNames(design, options));

    emitter.gatherFiles(false);

    // The output stage makes no operations for these, which need more than is done here
    if (!emitter.files.empty() || !emitter.fileLists.empty() || !emitter.modulesContainingBinds.empty())
    {
        return design.emitError("the design has operations that ExportModules does not write");
    }

    SharedEmitterState::EmissionList entries;
    emitter.collectOpsForFile(emitter.rootFile, entries);

    text.resize(entries.size());

    const mlir::StringAttr fileName = mlir::StringAttr::get(context, "");

    std::vector<mlir::Operation *> ops;

    for (const circt::ExportVerilog::StringOrOpToEmit &entry : entries)
    {
        ops.push_back(entry.getOperation());
    }

    const std::vector<size_t> order = LargestFirst(context, ops);

    // mlir::parallelFor, except that the errors come in the order of the design instead of the one that modules start in:
    // the text of a print statement can cause some
    mlir::ParallelDiagnosticHandler diagnostics(context);
    std::atomic<size_t> next(0);

    const auto exportModules = [&]()
    {
        for (size_t i = next++; i < order.size(); i = next++)
        {
            const size_t index = order[i];

            if (mlir::Operation *const op = ops[index])
            {
                diagnostics.setOrderIDForThread(index);

                SharedEmitterState::EmissionList entry;
                entry.emplace_back(op);

                llvm::raw_string_ostream stream(text[index]);
                llvm::formatted_raw_ostream formattedStream(stream);

                emitter.emitOps(entry, formattedStream, fileName, /*parallelize=*/false);

                diagnostics.eraseOrderIDForThread();
            }
            else
            {
                text[index] = entries[index].getStringData().str();
            }
        }
    };

    llvm::ThreadPoolTaskGroup tasks(context->getThreadPool());

    for (size_t i = 0; i < std::min<size_t>(order.size(), context->getThreadPool().getMaxConcurrency()); i++)
    {
        tasks.async(exportModules);
    }

    tasks.wait();

    return mlir::failure(emitter.encounteredError);
}
