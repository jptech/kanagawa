// The part of circt::createExportVerilogPass that writes the modules out, for a context with threads (MlirModule::Generate).
#pragma once

#include <string>
#include <vector>

#include <mlir/IR/BuiltinOps.h>

// The order to give operations to threads in: those that contain most first. One module can be a third of a design, and
// the other threads would wait for it if it were started late. Operations can be null
std::vector<size_t> LargestFirst(mlir::MLIRContext *context, const std::vector<mlir::Operation *> &ops);

// Appends the text of the design's modules to text, in the order of the design. They have to be prepared for emission
mlir::LogicalResult ExportModules(mlir::ModuleOp design, std::vector<std::string> &text);
