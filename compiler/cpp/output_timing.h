// Fine-grained timers for the output stage (MLIR construction, CIRCT
// lowering, ExportVerilog, file output, reports).
//
// Off unless the environment sets KG_BACKEND_TIMING (kg_switches.h): each timer then adds
// a row to the "Compilation times" table that `-v` prints, and the CIRCT
// pass pipeline prints MLIR's own per-pass time report to stdout. Without
// the variable neither happens, so the output stays what upstream prints.
//
// (The per-pass report is MLIR's DefaultTimingManager, not a
// PassInstrumentation of ours: LLVM/MLIR are built without RTTI and this
// library with it, so a class derived from an MLIR class with an
// out-of-line key function does not link — no typeinfo for the base.)
#pragma once

#include <optional>

#include "compiler.h"
#include "kg_switches.h"

inline bool BackendTimingEnabled()
{
    static const bool enabled = kg::EnvSwitch("KG_BACKEND_TIMING");

    return enabled;
}

// KG_BACKEND_VERIFY: the CIRCT pass manager verifies the result of every
// pass of the lowering pipeline, as upstream's does. Without it, the module
// is verified before and after ExportVerilog instead (MlirModule::Generate).
// The output is the same either way unless a CIRCT pass breaks the module.
inline bool VerifyAllPasses()
{
    static const bool enabled = kg::EnvSwitch("KG_BACKEND_VERIFY");

    return enabled;
}

// A CompileTimer that exists only when KG_BACKEND_TIMING=1.
class OutputStageTimer
{
  public:
    explicit OutputStageTimer(const char* const name)
    {
        if (BackendTimingEnabled())
        {
            _timer.emplace(*g_compiler, name);
        }
    }

    // Ends the measurement before the end of the scope.
    void Stop() { _timer.reset(); }

  private:
    std::optional<CompileTimer> _timer;
};
