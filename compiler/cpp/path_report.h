// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#pragma once

#include "side_task.h"

// Put together beside the Verilog from construction on, during which the program must not change
class PathLengthReport
{
  public:
    explicit PathLengthReport(const Program& program);

    void Write(const std::string& fileName);

  private:
    const Program& _program;
    SideTask _text;
};
