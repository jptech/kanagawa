// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#include "pch.h"

#include <llvm/ADT/bit.h>

#include <cstring>
#include <queue>

// LUT-related IR optimizations

Lut InitializeLut(std::vector<LutEntry>& lutEntries)
{
    Lut result = {};

    result._numDestinationBits = lutEntries.size();

    result._lutEntries = lutEntries.data();

    // Zero-initialize - just to be safe
    memset(result._lutEntries, 0, sizeof(LutEntry) * lutEntries.size());

    return result;
}

Lut AllocateLut(const size_t numDstBits)
{
    // Allocate LutEntry array - which will be freed when the compiler object is freed
    std::vector<LutEntry>* lutEntries = g_compiler->Create<std::vector<LutEntry>>(numDstBits);

    return InitializeLut(*lutEntries);
}

// Deep copy of a Lut struct
Lut DeepCopyLut(const Lut& src, const AllocateLutFn& allocateLut)
{
    Lut result = allocateLut(src._numDestinationBits);

    std::copy(src._lutEntries, src._lutEntries + src._numDestinationBits, result._lutEntries);

    return result;
}

AllocateLutFn LutArenaAllocator::LutFn()
{
    const AllocateLutFn result = [this](const size_t numDstBits)
    {
        std::vector<LutEntry> lutEntries(numDstBits);

        _allocated.push_back(lutEntries);

        return InitializeLut(_allocated.back());
    };

    return result;
}

OperationList ReduceBinaryOpLut(Program& program, const AccessedRegister& srcReg, const uint64_t twoInputLut,
                                const DestinationOperand& dstOp)
{
    OperationList operationList;

    AccessedRegister currSrcReg = srcReg;

    // _smallLutSize is used rather than c_maxLutSources
    // to enable 1 FPGA resource (ALM, CLB) to do 2 reductions of size c_maxLutSources
    // rather than 1 reduction of size c_maxLutSources
    const size_t maxLutSources = GetCodeGenDeviceConfig()._smallLutSize;

    while (true)
    {
        const size_t srcWidth = program._registerTable[currSrcReg._registerIndex]._width;

        const std::string srcName = program._registerTable[currSrcReg._registerIndex]._name;

        const size_t dstWidth = (srcWidth + maxLutSources - 1) / maxLutSources;
        assert(dstWidth > 0);

        AccessedRegister destReg = {};

        if (dstWidth > 1)
        {
            // Allocate a local register to hold the reduction output
            destReg._registerIndex = AllocateRegister(&program, dstWidth, RegisterType::Local, srcName + "_reduce");
        }
        else
        {
            // This is the final pass, write results to output register
            destReg = dstOp.GetAccessedRegister();
        }

        Lut lut = AllocateLut(dstWidth);

        // Break the source into groups of width no greather than maxLutSources
        // Reduce each group into 1 output bit
        for (size_t dstBit = 0; dstBit < dstWidth; dstBit++)
        {
            const size_t startSrcBit = (dstBit * maxLutSources);
            const size_t endSrcBit = std::min<size_t>(startSrcBit + maxLutSources, srcWidth);
            const size_t numSrcBits = endSrcBit - startSrcBit;

            assert(startSrcBit < srcWidth);
            assert(endSrcBit <= srcWidth);
            assert(numSrcBits > 0);

            LutEntry& lutEntry = lut._lutEntries[dstBit];

            lutEntry._numSources = numSrcBits;

            for (size_t i = 0; i < numSrcBits; i++)
            {
                lutEntry._sourceIndices[i] = 0;
                lutEntry._sourceBit[i] = startSrcBit + i;
            }

            // Convert the input table "twoInputLut", which defines how to combine 2 src bits
            // Into a table that defines how to combine numSrcBits bits
            lutEntry._table = 0;

            const size_t tableSize = 1ull << numSrcBits;

            for (size_t tableIndex = 0; tableIndex < tableSize; tableIndex++)
            {
                // tableIndex contains 1 row of the lookup table
                uint64_t reducedBits = tableIndex;

                for (size_t i = 0; i < (numSrcBits - 1); i++)
                {
                    // Get to 2 least significant bits form reducedBits
                    const uint64_t indexIntoLut = reducedBits & 3;

                    // Look up the reduced value for those bits
                    const uint64_t output = (twoInputLut >> indexIntoLut) & 1;

                    // Replace that pair of values in reducedBits with the reduced result
                    reducedBits = ((reducedBits >> 1) & ~1) | output;
                }

                // The least significant bit of reducedBits contains the value in the larger lookup table
                lutEntry._table |= (reducedBits & 1) << tableIndex;
            }
        }

        Operation reduceOp = {};

        reduceOp._opcode = Opcode::Lut;

        reduceOp._flags._lut = lut;

        reduceOp._src.push_back(currSrcReg);
        reduceOp._dst.push_back(destReg);

        operationList.push_back(reduceOp);

        // This dest for this iteration becomes the source for the next
        currSrcReg = destReg;

        if (dstWidth == 1)
        {
            // The reduction is complete
            break;
        }
    }

    return operationList;
}

OperationList ReduceBinaryOpNoLut(Program& program, const AccessedRegister& srcReg,
                                  const ParseTreeBinaryOpType reduceOp, const DestinationOperand& dstOp)
{
    OperationList operationList;

    AccessedRegister currSrcReg = srcReg;

    // Decompose the source register into N 1-bit wide registers
    const size_t srcWidth = program._registerTable[currSrcReg._registerIndex]._width;

    std::vector<AccessedRegister> srcRegs(srcWidth);

    for (size_t i = 0; i < srcWidth; i++)
    {
        srcRegs[i] = {AllocateRegister(&program, 1, RegisterType::Local, "ReductionBit")};

        Operation op = {};

        op._opcode = Opcode::BinaryOp;
        op._flags._binaryOpType = ParseTreeBinaryOpTypeShr;
        op._dst.push_back(srcRegs[i]);

        op.PushOperand(srcReg, false);
        op.PushOperand(i, false);

        operationList.push_back(op);
    }

    while (srcRegs.size() > 1)
    {
        std::vector<AccessedRegister> dstRegs;

        // combine pairs
        const size_t numPairs = srcRegs.size() / 2;

        for (size_t i = 0; i < numPairs; i++)
        {
            const AccessedRegister dstReg = {AllocateRegister(&program, 1, RegisterType::Local, "ReductionBit")};
            dstRegs.push_back(dstReg);

            Operation op = {};

            op._opcode = Opcode::BinaryOp;
            op._flags._binaryOpType = reduceOp;
            op._dst.push_back(dstReg);

            op.PushOperand(srcRegs.at(i * 2 + 0), false);
            op.PushOperand(srcRegs.at(i * 2 + 1), false);

            operationList.push_back(op);
        }

        // If the size is odd, then one left over result will be carried to the next iteration
        if (1 == (srcRegs.size() % 2))
        {
            dstRegs.push_back(srcRegs.back());
        }

        srcRegs = dstRegs;
    }

    // Move result into dstOp
    {
        Operation op = {};

        op._opcode = Opcode::Mov;
        op._dst.push_back(dstOp);
        op.PushOperand(srcRegs[0], false);

        operationList.push_back(op);
    }

    return operationList;
}

// Produces operations to perform a reduction tree
// The reduction input is 1 register (of arbitrary width)
// The reduction output is 1 bit wide
OperationList ReduceBinaryOp(Program& program, const AccessedRegister& srcReg, const ParseTreeBinaryOpType reduceOp,
                             const DestinationOperand& dstOp, const Operation& srcLocationOp)
{
    OperationList result;

    {
        SetOperationLocation sol(result, srcLocationOp);

        // Implementing reduction with N input LUTs is more efficient than
        // using 2:1 reduction operators that are later packed into N input LUTs on FPGA
        if (GetCodeGenDeviceConfig()._supportsLuts)
        {
            uint64_t lut = 0;

            if (ParseTreeBinaryOpTypeAnd == reduceOp)
            {
                // 8 here is the lookup table for AND ("result" interpreted as a 4-bit integer)
                // src2 src1 | result
                //    0    0 | 0
                //    0    1 | 0
                //    1    0 | 0
                //    1    1 | 1
                lut = 8;
            }
            else
            {
                assert(ParseTreeBinaryOpTypeOr == reduceOp);

                // 14 here is the lookup table for OR ("result" interpreted as a 4-bit integer)
                // src2 src1 | result
                //    0    0 | 0
                //    0    1 | 1
                //    1    0 | 1
                //    1    1 | 1
                lut = 14;
            }

            result = ReduceBinaryOpLut(program, srcReg, lut, dstOp);
        }
        else
        {
            result = ReduceBinaryOpNoLut(program, srcReg, reduceOp, dstOp);
        }
    }

    return result;
}

// Emit a reduction tree
// that reduces a vector of N M-bit wide registers
// down to 1 M-bit wide register
// If N is 0, then the default value is used
OperationList ReduceVecBinaryOp(Program& program, const std::vector<AccessedRegister>& srcRegs,
                                const ParseTreeBinaryOpType reduceOp, const AccessedRegister& dstReg,
                                const Location& location, const std::string& intermediateRegName,
                                const mp_int& defaultValue)
{
    const size_t width = program._registerTable[dstReg._registerIndex]._width;

    std::vector<AccessedRegister> regs = srcRegs;

    OperationList result;

    while (regs.size() > 1)
    {
        std::vector<AccessedRegister> newRegs;

        // pair-wise reduction
        for (size_t i = 0; (i + 1) < regs.size(); i += 2)
        {
            const AccessedRegister mergedReg = {
                AllocateRegister(&program, width, RegisterType::Local, intermediateRegName + "_Reduced")};

            newRegs.push_back(mergedReg);

            Operation op = {};

            op._opcode = Opcode::BinaryOp;
            op._flags._binaryOpType = reduceOp;

            op._dst.push_back(mergedReg);

            for (size_t j = 0; j < 2; j++)
            {
                const AccessedRegister ar = regs[i + j];

                assert(width == program._registerTable[ar._registerIndex]._width);

                op._src.push_back(ar);
            }

            op.InsertLocation(location);

            result.push_back(op);
        }

        // If regs is odd sized
        // then pass through the final register
        if (1 == (regs.size() % 2))
        {
            newRegs.push_back(regs[regs.size() - 1]);
        }

        regs = newRegs;
    }

    // Final move to dstReg
    Operation op = {};

    op._opcode = Opcode::Mov;
    op._dst.push_back(dstReg);

    if (!regs.empty())
    {
        op._src.push_back(regs[0]);
    }
    else
    {
        const Literal literal = {Truncate(defaultValue, width), width};

        op._src.push_back(literal);
    }

    result.push_back(op);

    return result;
}

// Returns 0 or 1, coressponding to the value of a literal source operand at a particular bit index
uint64_t GetLiteralBit(const Operation& op, const size_t operandIndex, const size_t bitIndex)
{
    const SourceOperand& srcOp = op._src[operandIndex];

    assert(SourceOperandType::Literal == srcOp.Type());

    const Literal& lit = srcOp.GetLiteral();

    // Sign-extension requires this
    assert(lit._width > 0);

    uint64_t result = 0;

    size_t bitIndexToSelect = 0;

    bool readFromLiteral = false;

    if (bitIndex < lit._width)
    {
        bitIndexToSelect = bitIndex;

        readFromLiteral = true;
    }
    else
    {
        if (op.ShouldSignExtend(operandIndex))
        {
            // Sign extend
            bitIndexToSelect = lit._width - 1;

            readFromLiteral = true;
        }
        else
        {
            // Zero-extend
            readFromLiteral = false;
        }
    }

    if (readFromLiteral)
    {
        result = bit_test(lit._value, bitIndexToSelect);
    }
    else
    {
        result = 0;
    }

    return result;
}

struct LutSourceDesc
{
    bool _isLiteral;
    uint64_t _literalVal;

    size_t _srcBitIndex;
};

// result: cleared and filled with one description per source operand
// (a caller that asks once per destination bit keeps one vector for all of them)
void GetSourceOperandDescriptions(const Program& program, const Operation& op, const size_t srcIdx,
                                  std::vector<LutSourceDesc>& result)
{
    result.clear();

    for (size_t srcOperandIndex = 0; srcOperandIndex < op._src.size(); ++srcOperandIndex)
    {
        LutSourceDesc lutSourceDesc = {};

        const SourceOperand& srcOperand = op._src[srcOperandIndex];

        if (SourceOperandType::Literal == srcOperand.Type())
        {
            lutSourceDesc._isLiteral = true;
            lutSourceDesc._literalVal = GetLiteralBit(op, srcOperandIndex, srcIdx);
        }
        else
        {
            const size_t srcWidth = srcOperand.Width(program);

            // Needed for sign-extension
            assert(srcWidth > 0);

            if (srcIdx < srcWidth)
            {
                // In-bounds - src bit "srcIdx" affects the output bit
                lutSourceDesc._isLiteral = false;
                lutSourceDesc._srcBitIndex = srcIdx;
            }
            else
            {
                if (op.ShouldSignExtend(srcOperandIndex))
                {
                    // Sign extend - the most-significant bit of the source affects the output bit
                    lutSourceDesc._isLiteral = false;
                    lutSourceDesc._srcBitIndex = srcWidth - 1;
                }
                else
                {
                    // Zero-extend
                    lutSourceDesc._isLiteral = true;
                    lutSourceDesc._literalVal = 0;
                }
            }
        }

        result.push_back(lutSourceDesc);
    }
}

// Used to convert pointwise operators to LUT (output bit "i" is affected by input bit "i")
void ConvertPointwiseOpToLut(const Program& program, Operation& op, const uint64_t inputTable,
                             const AllocateLutFn& allocateLutFn)
{
    assert(1 == op._dst.size());

    const size_t dstWidth = op._dst[0].Width(program);

    assert(op._src.size() <= c_maxLutSources);

    Lut lut = allocateLutFn(dstWidth);

    std::vector<LutSourceDesc> sourceDescs;

    for (size_t dstIdx = 0; dstIdx < dstWidth; dstIdx++)
    {
        LutEntry& entry = lut._lutEntries[dstIdx];

        GetSourceOperandDescriptions(program, op, dstIdx, sourceDescs);

        // For each source
        size_t numSources = 0;

        for (size_t srcOperandIndex = 0; srcOperandIndex < op._src.size(); ++srcOperandIndex)
        {
            const LutSourceDesc& lutSourceDesc = sourceDescs[srcOperandIndex];

            if (!lutSourceDesc._isLiteral)
            {
                entry._sourceIndices[numSources] = srcOperandIndex;
                entry._sourceBit[numSources] = lutSourceDesc._srcBitIndex;

                numSources++;
            }
        }

        assert(numSources <= c_maxLutSources);

        entry._numSources = numSources;

        // Compute the LUT for this destination bit
        const size_t lutSize = 1ull << numSources;

        uint64_t outputTable = 0;

        for (size_t outputTableIndex = 0; outputTableIndex < lutSize; outputTableIndex++)
        {
            // Convert output table index into input table index
            size_t inputTableIndex = 0;

            numSources = 0;

            for (size_t srcOperandIndex = 0; srcOperandIndex < op._src.size(); ++srcOperandIndex)
            {
                uint64_t val = std::numeric_limits<uint64_t>::max();

                const LutSourceDesc& lutSourceDesc = sourceDescs[srcOperandIndex];

                if (lutSourceDesc._isLiteral)
                {
                    val = lutSourceDesc._literalVal;
                }
                else
                {
                    // Determine the value of this bit in the output table
                    val = (outputTableIndex >> numSources) & 0x1;

                    numSources++;
                }

                assert(val < 2);
                inputTableIndex |= (val << srcOperandIndex);
            }

            // Read the bit in the input table
            const uint64_t inputVal = (inputTable >> inputTableIndex) & 0x1;

            // Write this bit into the output table
            outputTable |= (inputVal << outputTableIndex);
        }

        entry._table = outputTable;
    }

    op._opcode = Opcode::Lut;
    op._flags._lut = lut;

    op._signExtendSourceMask = 0;
}

// Converts a left or right shift, (where 1 operand is constant)
// in to a LUT operation
void ConvertShiftOpToLut(const Program& program, Operation& op, const AllocateLutFn& allocateLutFn)
{
    assert(Opcode::BinaryOp == op._opcode);

    assert(2 == op._src.size());
    assert(1 == op._dst.size());

    const bool src0IsLiteral = op._src[0].Type() == SourceOperandType::Literal;
    const bool src1IsLiteral = op._src[1].Type() == SourceOperandType::Literal;

    const bool lhsSigned = op.ShouldSignExtend(0);
    const bool rhsSigned = op.ShouldSignExtend(1);

    // Signed shift amounts are reinterpreted as unsigned
    assert(!rhsSigned);

    if (!src0IsLiteral && src1IsLiteral)
    {
        // RHS is constant
        const uint64_t shiftAmount = MpToSizeT(op._src[1].GetLiteral()._value);

        const size_t srcWidth = op._src[0].Width(program);

        const size_t dstWidth = op._dst[0].Width(program);

        Lut lut = allocateLutFn(dstWidth);

        for (size_t dstIdx = 0; dstIdx < dstWidth; dstIdx++)
        {
            LutEntry& entry = lut._lutEntries[dstIdx];

            bool outputIsConst = false;
            size_t srcBit = std::numeric_limits<size_t>::max();

            if (ParseTreeBinaryOpTypeShl == op._flags._binaryOpType)
            {
                outputIsConst = (dstIdx < shiftAmount) || (dstIdx >= (srcWidth + shiftAmount));

                if (dstIdx < shiftAmount)
                {
                    // output constant 0
                    outputIsConst = true;
                }
                else if (dstIdx >= (srcWidth + shiftAmount))
                {
                    if (lhsSigned)
                    {
                        // replicate the sign bit of the input
                        outputIsConst = false;
                        srcBit = (srcWidth - 1);
                    }
                    else
                    {
                        // output constant 0
                        outputIsConst = true;
                    }
                }
                else
                {
                    outputIsConst = false;
                    srcBit = dstIdx - shiftAmount;
                }
            }
            else
            {
                assert(ParseTreeBinaryOpTypeShr == op._flags._binaryOpType);

                if (srcWidth >= shiftAmount)
                {
                    const size_t srcWidthMinusShift = srcWidth - shiftAmount;

                    if (lhsSigned)
                    {
                        // arithmetic shift
                        outputIsConst = false;

                        srcBit = (dstIdx >= srcWidthMinusShift) ? (srcWidth - 1) : dstIdx + shiftAmount;
                    }
                    else
                    {
                        // logical shift
                        outputIsConst = (dstIdx >= srcWidthMinusShift);

                        srcBit = dstIdx + shiftAmount;
                    }
                }
                else
                {
                    // Shift amount is greater than the operand width
                    if (lhsSigned)
                    {
                        // arithmetic shift
                        // Replicate sign bit
                        outputIsConst = false;

                        srcBit = srcWidth - 1;
                    }
                    else
                    {
                        // logical shift
                        // output constant 0
                        outputIsConst = true;
                    }
                }
            }

            if (outputIsConst)
            {
                // Output is constant 0
                entry._numSources = 0;
                entry._table = 0;
            }
            else
            {
                // Output is 1 of the sources
                entry._numSources = 1;

                entry._sourceIndices[0] = 0; // src operand 0 is the variable

                assert(srcBit < srcWidth);

                entry._sourceBit[0] = srcBit;

                entry._table = 2; // pass through
            }
        }

        op._opcode = Opcode::Lut;
        op._flags._lut = lut;
        op._signExtendSourceMask = 0;
    }
}

// Converts any binary operation into a lut as long as the total number of inputs bits is small enough
void ConvertBinaryOpToLut(const Program& program, Operation& op, const AllocateLutFn& allocateLutFn)
{
    assert(Opcode::BinaryOp == op._opcode);

    assert(2 == op._src.size());
    assert(1 == op._dst.size());

    // Count the total number of input bits
    size_t inputBitCount = 0;

    for (const SourceOperand& srcOp : op._src)
    {
        if (srcOp.Type() == SourceOperandType::Register)
        {
            inputBitCount += srcOp.Width(program);
        }
    }

    const size_t dstWidth = op._dst[0].Width(program);

    if (inputBitCount <= c_maxLutSources)
    {
        // Compute all possible results
        const size_t outputTableSize = 1ull << inputBitCount;

        std::vector<mp_int> resultTable(outputTableSize, 0);

        for (size_t outputTableIndex = 0; outputTableIndex < outputTableSize; outputTableIndex++)
        {
            Literal srcVals[2] = {};

            size_t outputTableOffset = 0;

            for (size_t srcOpIdx = 0; srcOpIdx < 2; srcOpIdx++)
            {
                const SourceOperand& srcOp = op._src[srcOpIdx];

                const size_t srcWidth = srcOp.Width(program);

                if (srcOp.Type() == SourceOperandType::Literal)
                {
                    srcVals[srcOpIdx] = srcOp.GetLiteral();
                }
                else
                {
                    const size_t mask = (1ull << srcWidth) - 1;

                    srcVals[srcOpIdx]._value = (outputTableIndex >> outputTableOffset) & mask;
                    srcVals[srcOpIdx]._width = srcWidth;

                    outputTableOffset += srcWidth;
                }
            }

            assert(outputTableOffset == inputBitCount);

            resultTable[outputTableIndex] = ImplementBinaryOp(srcVals[0], srcVals[1], dstWidth, op.ShouldSignExtend(0),
                                                              op.ShouldSignExtend(1), op._flags._binaryOpType);
        }

        Lut lut = allocateLutFn(dstWidth);

        for (size_t dstIdx = 0; dstIdx < dstWidth; ++dstIdx)
        {
            LutEntry& lutEntry = lut._lutEntries[dstIdx];

            lutEntry._numSources = inputBitCount;

            size_t numSources = 0;

            // Setup _sourceIndices and _sourceBit
            for (size_t srcOpIdx = 0; srcOpIdx < 2; srcOpIdx++)
            {
                const SourceOperand& srcOp = op._src[srcOpIdx];

                if (srcOp.Type() == SourceOperandType::Register)
                {
                    const size_t srcOpWidth = srcOp.Width(program);

                    for (size_t i = 0; i < srcOpWidth; i++)
                    {
                        lutEntry._sourceIndices[numSources] = srcOpIdx;

                        lutEntry._sourceBit[numSources] = i;

                        ++numSources;
                    }
                }
            }

            assert(numSources == inputBitCount);

            // Build _table
            lutEntry._table = 0;

            // For each entry in the output table
            for (size_t outputTableIndex = 0; outputTableIndex < outputTableSize; outputTableIndex++)
            {
                const mp_int resultVal = resultTable[outputTableIndex];

                const uint64_t resultBit = bit_test(resultVal, dstIdx) ? 1 : 0;

                // Table is 64-bits
                assert(outputTableIndex < 64);

                // Select the approriate bit from the pre-computed result
                lutEntry._table |= (resultBit << outputTableIndex);
            }
        }

        op._opcode = Opcode::Lut;
        op._flags._lut = lut;
        op._signExtendSourceMask = 0;
    }
}

// Converts select operations with small indices into LUT operations
void ConvertSelectOpToLut(const Program& program, Operation& op, const AllocateLutFn& allocateLutFn)
{
    assert(Opcode::Select == op._opcode);
    assert(1 == op._dst.size());

    const SourceOperandType indexType = op._src[0].Type();

    if (indexType == SourceOperandType::Register)
    {
        const size_t numChoices = op._src.size() - 1;
        assert(IsPow2(numChoices));

        const size_t numIndexBits = Log2(numChoices);
        assert(op._src[0].Width(program) >= numIndexBits);

        const size_t dstWidth = op._dst[0].Width(program);

        Lut lut = allocateLutFn(dstWidth);

        std::vector<LutSourceDesc> sourceDescs;

        // Operand indices and bit indices are written to std::vector first
        // then copied into only if they fit
        std::vector<size_t> sourceIndices;
        std::vector<size_t> sourceBits;

        for (size_t dstIdx = 0; dstIdx < dstWidth; ++dstIdx)
        {
            GetSourceOperandDescriptions(program, op, dstIdx, sourceDescs);

            LutEntry& lutEntry = lut._lutEntries[dstIdx];

            sourceIndices.clear();
            sourceBits.clear();

            // each bit of the index counts as 1 source
            for (size_t i = 0; i < numIndexBits; i++)
            {
                sourceIndices.push_back(0);
                sourceBits.push_back(i);
            }

            // Each source operand gets 0 or 1 bit (because select is a pointwise operator with respect to all but the
            // index)
            for (size_t i = 1; i < op._src.size(); i++)
            {
                const LutSourceDesc& lutSourceDesc = sourceDescs[i];

                if (!lutSourceDesc._isLiteral)
                {
                    sourceIndices.push_back(i);
                    sourceBits.push_back(lutSourceDesc._srcBitIndex);
                }
            }

            assert(sourceIndices.size() == sourceBits.size());

            const size_t numSources = sourceIndices.size();

            if (numSources > c_maxLutSources)
            {
                // Too many non-literal source operands
                return;
            }

            assert(numSources <= c_maxLutSources);
            lutEntry._numSources = numSources;

            for (size_t i = 0; i < numSources; i++)
            {
                lutEntry._sourceIndices[i] = sourceIndices[i];
                lutEntry._sourceBit[i] = sourceBits[i];
            }

            // Build output table
            const size_t outputTableSize = 1ull << numSources;

            uint64_t outputTable = 0;

            const uint64_t indexMask = (1 << numIndexBits) - 1;

            for (size_t outputValue = 0; outputValue < outputTableSize; outputValue++)
            {
                // Determine the index
                const uint64_t index = outputValue & indexMask;
                assert(index < numChoices);

                // Determine the value of the choices for dstBit
                size_t numSources = 0;

                uint64_t choiceBits = 0;

                for (size_t i = 1; i < op._src.size(); i++)
                {
                    const LutSourceDesc& lutSourceDesc = sourceDescs[i];

                    uint64_t choiceBit = 0;

                    if (lutSourceDesc._isLiteral)
                    {
                        choiceBit = lutSourceDesc._literalVal;
                    }
                    else
                    {
                        choiceBit = (outputValue >> (numSources + numIndexBits)) & 1;

                        numSources++;
                    }

                    choiceBits |= (choiceBit << (i - 1));
                }

                const uint64_t outputBit = (choiceBits >> index) & 1;

                outputTable |= (outputBit << outputValue);
            }

            lutEntry._table = outputTable;
        }

        op._opcode = Opcode::Lut;
        op._flags._lut = lut;
        op._signExtendSourceMask = 0;
    }
}

void ConvertGatherOpToLut(const Program& program, Operation& op, const AllocateLutFn& allocateLutFn)
{
    assert(Opcode::Gather == op._opcode);
    assert(1 == op._dst.size());

    const std::vector<GatherEntry>& gatherEntries = *op._flags._gather._entries;

    assert(gatherEntries.size() == op._src.size());

    const size_t dstWidth = op._dst[0].Width(program);

    Lut lut = allocateLutFn(dstWidth);

    for (size_t i = 0; i < op._src.size(); ++i)
    {
        const GatherEntry& gatherEntry = gatherEntries[i];

        const SourceOperand& srcOp = op._src[i];

        const bool isLiteral = (SourceOperandType::Literal == srcOp.Type());

        for (size_t j = 0; j < gatherEntry._numBits; j++)
        {
            const size_t srcBit = gatherEntry._sourceOffset + j;

            const size_t dstBit = gatherEntry._destOffset + j;

            assert(dstBit < dstWidth);

            LutEntry& lutEntry = lut._lutEntries[dstBit];

            if (isLiteral)
            {
                lutEntry._numSources = 0;

                lutEntry._table = GetLiteralBit(op, i, srcBit);
            }
            else
            {
                lutEntry._numSources = 1;

                lutEntry._sourceIndices[0] = i;

                lutEntry._sourceBit[0] = srcBit;

                lutEntry._table = 2; // pass-through
            }
        }
    }

    op._opcode = Opcode::Lut;
    op._flags._lut = lut;
    op._signExtendSourceMask = 0;
}

// Called during PackLuts
// Converts an operation to be a LUT operation
// so that it can be combined with other operations
bool LowerToLut(const Program& program, Operation& op, const AllocateLutFn& allocateLutFn,
                const LowerToLutBehavior behavior)
{
    assert(CanOpcodeBeLoweredToLut(op._opcode));

    switch (op._opcode)
    {
    case Opcode::Mov:
    {
        assert(1 == op._src.size());
        assert(1 == op._dst.size());

        // Table 2'b10 = pass through
        ConvertPointwiseOpToLut(program, op, 2, allocateLutFn);
    }
    break;

    case Opcode::Clear:
    {
        assert(0 == op._src.size());
        assert(1 == op._dst.size());

        // Table 0 = set to 0
        ConvertPointwiseOpToLut(program, op, 0, allocateLutFn);
    }
    break;

    case Opcode::UnaryOp:
    {
        assert(1 == op._src.size());
        assert(1 == op._dst.size());

        assert(ParseTreeUnaryOpTypeInvert == op._flags._unaryOpType);

        // Table 2'b01 = flip
        ConvertPointwiseOpToLut(program, op, 1, allocateLutFn);
    }
    break;

    case Opcode::BinaryOp:
    {
        assert(2 == op._src.size());
        assert(1 == op._dst.size());

        switch (op._flags._binaryOpType)
        {
        case ParseTreeBinaryOpTypeAnd:
            // Table 4'b1000 = and
            ConvertPointwiseOpToLut(program, op, 8, allocateLutFn);
            break;

        case ParseTreeBinaryOpTypeOr:
            // Table 4'b1110 = or
            ConvertPointwiseOpToLut(program, op, 14, allocateLutFn);
            break;

        case ParseTreeBinaryOpTypeXor:
            // Table 4'b0110 = or
            ConvertPointwiseOpToLut(program, op, 6, allocateLutFn);
            break;

        case ParseTreeBinaryOpTypeShl:
        case ParseTreeBinaryOpTypeShr:
            ConvertShiftOpToLut(program, op, allocateLutFn);
            break;

        default:
            break;
        }

        // ConvertShiftOpToLut will skip if the rhs is not known
        if (Opcode::BinaryOp == op._opcode)
        {
            // If the total number of input bits to the entire operator is < c_maxSourceOperands
            // Then the operator can be converted no matter what the opcode
            ConvertBinaryOpToLut(program, op, allocateLutFn);
        }
    }
    break;

    case Opcode::Select:
        ConvertSelectOpToLut(program, op, allocateLutFn);
        break;

    case Opcode::Gather:
        ConvertGatherOpToLut(program, op, allocateLutFn);
        break;

    case Opcode::Lut:
        if (behavior == LowerToLutBehavior::DeepCopy)
        {
            // Caller needs to be able to modify the returned LUTs
            // without modifying original LUTs
            op._flags._lut = DeepCopyLut(op._flags._lut, allocateLutFn);
        }
        else
        {
            assert(behavior == LowerToLutBehavior::Default);
        }
        break;

    default:
        // Catch opcode that should be lowered here but accidentally are not
        assert(false);
        break;
    }

    // Clear sign-extension mask for all LUT operations
    // The sign extension is baked into the lut metadata
    if (Opcode::Lut == op._opcode)
    {
        op._signExtendSourceMask = 0;
    }

    return Opcode::Lut == op._opcode;
}

// Detects the case where the LUT table is all 0's or all 1's
// in this case, numSources can be set to 0
void OptimizeLutOpt(Operation& op)
{
    assert(Opcode::Lut == op._opcode);

    // Remove lut resources that have no affect on the output
    // This is important, because it can cause a lut to cross below a threshold
    // of accepting the lut or not (which is checked after this call returns)
    while (RemoveUnusedLutSourceRegisters(op))
    {
    }

    for (size_t dstIdx = 0; dstIdx < op._flags._lut._numDestinationBits; ++dstIdx)
    {
        LutEntry& lutEntry = op._flags._lut._lutEntries[dstIdx];

        if (lutEntry._numSources > 0)
        {
            const size_t tableSize = 1ull << lutEntry._numSources;

            assert(tableSize <= 64);
            const size_t mask = (tableSize == 64) ? std::numeric_limits<size_t>::max() : (1ull << tableSize) - 1;

            const uint64_t maskedTable = lutEntry._table & mask;

            if ((maskedTable == mask) || (maskedTable == 0))
            {
                // The table always outputs the same result - no need to have the source values
                lutEntry._numSources = 0;

                lutEntry._table = (maskedTable == 0) ? 0 : 1;
            }
        }
    }

    // Remove op._src if possible - to allow the producing operations to be optimized out
    bool needsSrcOp = false;

    for (size_t dstIdx = 0; dstIdx < op._flags._lut._numDestinationBits; ++dstIdx)
    {
        LutEntry& lutEntry = op._flags._lut._lutEntries[dstIdx];

        if (lutEntry._numSources != 0)
        {
            needsSrcOp = true;
        }
    }

    if (!needsSrcOp)
    {
        op._src.clear();
    }
}

// The rows of a lookup table, as a mask, where source i is 1
static const uint64_t c_sourceIsOne[c_maxLutSources] = {0xAAAAAAAAAAAAAAAAull, 0xCCCCCCCCCCCCCCCCull,
                                                        0xF0F0F0F0F0F0F0F0ull, 0xFF00FF00FF00FF00ull,
                                                        0xFFFF0000FFFF0000ull, 0xFFFFFFFF00000000ull};

// Helper for PackLuts
// Attempts to combine the lut operation in prevOp with op
bool CombineLuts(const Program& program, Operation& opInOut, const Operation& prevOpIn, const size_t selectedSrcOpIdx,
                 const size_t maxLutSources)
{
    // This optimization requires local operands for the previous operation
    // The trouble with global operands is:
    //
    // y = Op1(global)
    // z = Op2(y)
    // If this is transformed to
    //
    // y = Op1(global)
    // z = OpMerged(global)
    // then the read of the global can be moved outside of a basic block

    // Callers must ensure this
    assert(OperationUsesOnlyLocalSrcReg(program, prevOpIn));

    // Make copies of both operations, and convert them into LUT operations.
    // Only what LowerToLut and this function read is copied: the opcode, the flags,
    // the sign extension mask and the operands (not the locations or the renaming tables).
    // The LUTs of the copies, and the merged LUT until the merge is known to succeed, are scratch:
    // most attempts fail, and a LUT from AllocateLut lives as long as the compiler object.
    std::vector<std::vector<LutEntry>> scratchLuts;

    // Each of the 3 LUTs is allocated at most once
    scratchLuts.reserve(3);

    const AllocateLutFn allocateScratchLut = [&scratchLuts](const size_t numDstBits)
    {
        scratchLuts.emplace_back(numDstBits);

        return InitializeLut(scratchLuts.back());
    };

    const auto copyForLowering = [](const Operation& src)
    {
        Operation result;

        result._opcode = src._opcode;
        result._flags = src._flags;
        result._signExtendSourceMask = src._signExtendSourceMask;
        result._src = src._src;
        result._dst = src._dst;

        return result;
    };

    Operation op = copyForLowering(opInOut);
    Operation prevOp = copyForLowering(prevOpIn);

    if (!LowerToLut(program, op, allocateScratchLut) || !LowerToLut(program, prevOp, allocateScratchLut))
    {
        return false;
    }

    assert(Opcode::Lut == op._opcode);
    assert(Opcode::Lut == prevOp._opcode);

    const size_t dstWidth = op._dst[0].Width(program);

    assert(dstWidth == op._flags._lut._numDestinationBits);

    Lut lut = allocateScratchLut(dstWidth);

    // The source operands of the new operation, which are registers
    std::vector<size_t> newSrcRegs;

    // Maps a register index into the index in newSrcRegs, + 1. 0 if it is not there
    // Kept between calls, because it has the size of the register table
    static thread_local RegisterMap<uint32_t> regIndexToSrcOpIndexMap;

    regIndexToSrcOpIndexMap.Begin(program._registerTable.size());

    const auto getOrAddSrcReg = [&](const size_t srcReg) -> size_t
    {
        uint32_t& index = regIndexToSrcOpIndexMap.Get(srcReg);

        if (0 == index)
        {
            newSrcRegs.push_back(srcReg);

            index = static_cast<uint32_t>(newSrcRegs.size());
        }

        return index - 1;
    };

    // Add all src ops from op (except selectedSrcOpIdx) to newSrcRegs
    for (size_t srcOpIdx = 0; srcOpIdx < op._src.size(); ++srcOpIdx)
    {
        // skip selectedSrcOpIdx because it is being optimized out
        if (srcOpIdx != selectedSrcOpIdx)
        {
            const SourceOperand& srcOp = op._src[srcOpIdx];

            if (SourceOperandType::Register == srcOp.Type())
            {
                getOrAddSrcReg(srcOp.GetAccessedRegister()._registerIndex);
            }
        }
    }

    // Looks up all rows at once: bit r of the result is the output if source i of the LUT is bit r of columns[i]
    const auto evaluateRows = [](const LutEntry& lutEntry, const std::array<uint64_t, c_maxLutSources>& columns)
    {
        std::array<uint64_t, 1ull << c_maxLutSources> results;

        size_t numResults = 1ull << lutEntry._numSources;

        for (size_t i = 0; i < numResults; i++)
        {
            results[i] = 0 - ((lutEntry._table >> i) & 1);
        }

        // Each source selects between 2 results
        for (size_t source = 0; source < lutEntry._numSources; source++)
        {
            numResults /= 2;

            for (size_t i = 0; i < numResults; i++)
            {
                results[i] = (results[2 * i] & ~columns[source]) | (results[2 * i + 1] & columns[source]);
            }
        }

        return results[0];
    };

    typedef std::pair<size_t, size_t> SourceIndexAndBitIndex;

    // Defines the sources that make up the LUT of a destination bit
    std::vector<SourceIndexAndBitIndex> newSources;

    // Returns the index in newSources, which has no duplicates
    const auto getOrAddSource = [&newSources](const SourceIndexAndBitIndex& source) -> size_t
    {
        const auto it = std::find(newSources.begin(), newSources.end(), source);

        const size_t index = it - newSources.begin();

        if (it == newSources.end())
        {
            newSources.push_back(source);
        }

        return index;
    };

    for (size_t dstIdx = 0; dstIdx < dstWidth; ++dstIdx)
    {
        const LutEntry& originalEntry = op._flags._lut._lutEntries[dstIdx];

        newSources.clear();

        // Maps a source of originalEntry to the index in newSources. If it is replaced by the LUT encoded in prevOp,
        // then that is one index for each source of prevOp's LUT
        std::array<std::array<size_t, c_maxLutSources>, c_maxLutSources> newSourceIndices;

        // For each source bit in op
        for (size_t i = 0; i < originalEntry._numSources; i++)
        {
            if (selectedSrcOpIdx == originalEntry._sourceIndices[i])
            {
                // This is the source operand that is going to be replaced by the LUT encoded in prevOp
                const size_t bitInPrevOp = originalEntry._sourceBit[i];
                assert(bitInPrevOp < prevOp._flags._lut._numDestinationBits);

                const LutEntry& prevEntry = prevOp._flags._lut._lutEntries[bitInPrevOp];

                // All sources from the prev table must be added to the new table
                for (size_t j = 0; j < prevEntry._numSources; j++)
                {
                    const SourceOperand& srcOp = prevOp._src[prevEntry._sourceIndices[j]];
                    assert(SourceOperandType::Register == srcOp.Type());

                    newSourceIndices[i][j] = getOrAddSource(SourceIndexAndBitIndex(
                        getOrAddSrcReg(srcOp.GetAccessedRegister()._registerIndex), prevEntry._sourceBit[j]));
                }
            }
            else
            {
                const SourceOperand& srcOp = op._src[originalEntry._sourceIndices[i]];
                assert(SourceOperandType::Register == srcOp.Type());

                // This source operand remains unchanged
                newSourceIndices[i][0] = getOrAddSource(SourceIndexAndBitIndex(
                    getOrAddSrcReg(srcOp.GetAccessedRegister()._registerIndex), originalEntry._sourceBit[i]));
            }
        }

        const size_t newNumSources = newSources.size();

        // If any output bit would exceed c_maxLutSources, then bail out
        if (newNumSources > c_maxLutSources)
        {
            return false;
        }

        // Fill out new LutEntry
        LutEntry& newEntry = lut._lutEntries[dstIdx];

        newEntry._numSources = newNumSources;

        for (size_t i = 0; i < newNumSources; i++)
        {
            const SourceIndexAndBitIndex& sourceIndexAndBitIndex = newSources[i];

            newEntry._sourceIndices[i] = sourceIndexAndBitIndex.first;
            newEntry._sourceBit[i] = sourceIndexAndBitIndex.second;
        }

        // Compute the new table
        // First the value of each source of the original table, for all entries in the new LUT
        std::array<uint64_t, c_maxLutSources> originalColumns;

        for (size_t i = 0; i < originalEntry._numSources; i++)
        {
            if (selectedSrcOpIdx == originalEntry._sourceIndices[i])
            {
                // The value that the previous operation would produce
                const LutEntry& prevEntry = prevOp._flags._lut._lutEntries[originalEntry._sourceBit[i]];

                std::array<uint64_t, c_maxLutSources> prevColumns;

                for (size_t j = 0; j < prevEntry._numSources; j++)
                {
                    prevColumns[j] = c_sourceIsOne[newSourceIndices[i][j]];
                }

                // The low bit is the value of a table without sources
                assert((prevEntry._numSources > 0) || (prevEntry._table < 2));

                originalColumns[i] = evaluateRows(prevEntry, prevColumns);
            }
            else
            {
                originalColumns[i] = c_sourceIsOne[newSourceIndices[i][0]];
            }
        }

        newEntry._table = evaluateRows(originalEntry, originalColumns) & newEntry.TableMask();
    }

    // On success, opInOut is converted to a LUT operation
    // This is not done on failure to keep the generated code
    // readable, and to make it compile quickly
    Operation newOp = {};

    newOp._opcode = Opcode::Lut;

    // Combine locations from both sources
    Union(newOp._locations, opInOut._locations);
    Union(newOp._locations, prevOpIn._locations);

    newOp._flags._lut = lut;
    newOp._signExtendSourceMask = 0;

    newOp._src.reserve(newSrcRegs.size());

    for (const size_t srcReg : newSrcRegs)
    {
        const AccessedRegister ar = {srcReg};

        newOp._src.push_back(SourceOperand(ar));
    }

    newOp._dst.push_back(op._dst[0]);

    OptimizeLutOpt(newOp);

    // After optimizing (which can remove unneeded sources),
    // check the input count against maxLutSources
    for (size_t i = 0; i < newOp._flags._lut._numDestinationBits; i++)
    {
        const LutEntry& lutEntry = newOp._flags._lut._lutEntries[i];

        if (lutEntry._numSources > maxLutSources)
        {
            return false;
        }
    }

    // The merge stands: now the merged LUT gets storage that outlives this function
    newOp._flags._lut = DeepCopyLut(newOp._flags._lut, AllocateLut);

    opInOut = newOp;

    return true;
}

// Detects Opcode::Lut operations where all destination bits have a compile-time known value
// Converts them to a mov of a literal (to enable ConstantPropagation to do more optimizations)
bool DetectConstantLut(Operation& op)
{
    assert(Opcode::Lut == op._opcode);
    assert(1 == op._dst.size());

    bool didChangeIR = false;

    bool allDestinationBitsKnown = true;

    for (size_t dstIndex = 0; dstIndex < op._flags._lut._numDestinationBits; dstIndex++)
    {
        const LutEntry& lutEntry = op._flags._lut._lutEntries[dstIndex];

        if (lutEntry._numSources == 0)
        {
            if (lutEntry._table != 0)
            {
                assert(lutEntry._table == 1);
            }
        }
        else
        {
            allDestinationBitsKnown = false;
        }
    }

    if (allDestinationBitsKnown)
    {
        // The value is only needed now (most luts are not constant)
        mp_int knownValue = 0;

        for (size_t dstIndex = 0; dstIndex < op._flags._lut._numDestinationBits; dstIndex++)
        {
            if (op._flags._lut._lutEntries[dstIndex]._table != 0)
            {
                knownValue |= (mp_int(1) << dstIndex);
            }
        }

        Operation newOp = {};

        newOp._opcode = Opcode::Mov;
        newOp._locations = op._locations;
        newOp._src.push_back(SourceOperand(knownValue));
        newOp._dst.push_back(op._dst[0]);

        op = newOp;

        didChangeIR = true;
    }

    return didChangeIR;
}

using LutLiteralValueTable = std::array<boost::optional<uint64_t>, c_maxLutSources>;

// Changes to LutEntry to account for the fact that some inputs are known
void SetConstantLutSources(
    const Operation& op, LutEntry& originalLutEntry,
    const LutLiteralValueTable& literalValueTable) // maps source index (in the lut) to the known value
{
    size_t numLiteralBits = 0;

    // bit[i] is set if source "i" is known
    size_t literalSrcOperandMask = 0;

    // Maps literal index to source operand index in original table
    std::array<size_t, c_maxLutSources> literalSrcOpTable;

    // Maps literal index into the value of the literal
    std::array<uint64_t, c_maxLutSources> literalValues;

    assert(originalLutEntry._numSources <= c_maxLutSources);

    for (size_t i = 0; i < originalLutEntry._numSources; i++)
    {
        const boost::optional<uint64_t> optionalVal = literalValueTable[i];
        if (optionalVal)
        {
            literalSrcOperandMask |= (1ull << i);

            literalSrcOpTable[numLiteralBits] = i;

            literalValues[numLiteralBits] = *optionalVal;

            numLiteralBits++;
        }
    }

    assert(numLiteralBits > 0);

    LutEntry newLutEntry = {};

    // Maps source operand index in new table to source operand index in original table
    std::array<size_t, c_maxLutSources> srcOpTable;

    assert(numLiteralBits <= originalLutEntry._numSources);
    newLutEntry._numSources = originalLutEntry._numSources - numLiteralBits;

    // Generate newLutEntry._sourceIndices and newLutEntry._sourceBit
    size_t numSourcesGenerated = 0;

    for (size_t srcOp = 0; srcOp < originalLutEntry._numSources; srcOp++)
    {
        if (0 == (literalSrcOperandMask & (1ull << srcOp)))
        {
            // This operand is not known
            assert(op._src[originalLutEntry._sourceIndices[srcOp]].Type() == SourceOperandType::Register);

            srcOpTable[numSourcesGenerated] = srcOp;

            newLutEntry._sourceIndices[numSourcesGenerated] = originalLutEntry._sourceIndices[srcOp];

            newLutEntry._sourceBit[numSourcesGenerated] = originalLutEntry._sourceBit[srcOp];

            numSourcesGenerated++;
        }
    }

    assert((numSourcesGenerated + numLiteralBits) == originalLutEntry._numSources);

    // Generate newLutEntry._table
    newLutEntry._table = 0;

    const size_t newTableSize = 1ull << newLutEntry._numSources;

    for (size_t newTableSlotIndex = 0; newTableSlotIndex < newTableSize; newTableSlotIndex++)
    {
        // Generate an index into originalLutEntry._table
        size_t indexIntoOriginalTable = 0;

        // For each (non-literal) src in the new operation
        for (size_t srcOpInNewLut = 0; srcOpInNewLut < numSourcesGenerated; srcOpInNewLut++)
        {
            // This operand is set in the new table at this slot
            if (0 != (newTableSlotIndex & (1ull << srcOpInNewLut)))
            {
                // Determine which source operand this corresponds to in the original lut
                const size_t srcOpInOriginalLut = srcOpTable[srcOpInNewLut];

                indexIntoOriginalTable |= (1ull << srcOpInOriginalLut);
            }
        }

        // For each literal src in the original operation
        for (size_t literalIndex = 0; literalIndex < numLiteralBits; literalIndex++)
        {
            const uint64_t literalVal = literalValues[literalIndex];
            assert(literalVal < 2); // should be 0 or 1

            if (literalVal != 0)
            {
                // Determine which source operand this corresponds to in the original lut
                const size_t srcOpInOriginalLut = literalSrcOpTable[literalIndex];

                indexIntoOriginalTable |= (1ull << srcOpInOriginalLut);
            }
        }

        // Lookup the value in the original table
        const uint64_t valueInOriginalTable = (originalLutEntry._table >> indexIntoOriginalTable) & 1;

        // Store this value in the new table
        newLutEntry._table |= (valueInOriginalTable << newTableSlotIndex);
    }

    originalLutEntry = newLutEntry;
}

// PackLuts assumes that the source operands referenced by LutEntry::_numsources
// are register operands (not literals)
// If an optimization after PackLuts *(for example, KillMoves) turns a source operand into a literal
// then this assumption may be violated
// This "optimization" detects this case and ensures that PackLuts can assume that sources are register operands
bool FixupLutOp(Operation& op)
{
    assert(Opcode::Lut == op._opcode);

    bool didChangeIR = false;

    for (size_t dstIndex = 0; dstIndex < op._flags._lut._numDestinationBits; dstIndex++)
    {
        LutEntry& originalLutEntry = op._flags._lut._lutEntries[dstIndex];

        size_t numLiteralSrcOperands = 0;

        LutLiteralValueTable literalValueTable;

        for (size_t srcOp = 0; srcOp < originalLutEntry._numSources; srcOp++)
        {
            const size_t srcIndex = originalLutEntry._sourceIndices[srcOp];

            const SourceOperand& srcOperand = op._src[srcIndex];

            if (SourceOperandType::Literal == srcOperand.Type())
            {
                const size_t whichBit = originalLutEntry._sourceBit[srcOp];

                const uint64_t literalBit = GetLiteralBit(op, srcIndex, whichBit);

                literalValueTable[srcOp] = boost::optional<uint64_t>(literalBit);

                // Remember that this operand is a literal
                numLiteralSrcOperands++;
            }
        }

        if (numLiteralSrcOperands != 0)
        {
            SetConstantLutSources(op, originalLutEntry, literalValueTable);

            didChangeIR = true;
        }
    }

    return didChangeIR;
}

// Given an existing LutEntry
// Generate a new one with 1 particular source operand removed.
// The source operand can be removed, because the value of that operand is provided
LutEntry RemoveSourceFromLut(const LutEntry& inputLutEntry, const size_t srcIndex, const size_t knownValue)
{
    assert(srcIndex < inputLutEntry._numSources);
    assert(knownValue < 2); // binary number

    const size_t oldTableSize = (1ull << inputLutEntry._numSources);

    LutEntry newLutEntry = {};

    newLutEntry._numSources = inputLutEntry._numSources - 1;

    newLutEntry._table = 0;

    size_t numRowsCopied = 0;

    // For each row in the old table
    // Only 1/2 of the rows will be taken (the 1/2 that correspond to knownValue)
    for (size_t oldOutputIndex = 0; oldOutputIndex < oldTableSize; oldOutputIndex++)
    {
        const size_t srcValue = (oldOutputIndex >> srcIndex) & 1;

        if (srcValue == knownValue)
        {
            // Copy this row
            const uint64_t oldValue = (inputLutEntry._table >> oldOutputIndex) & 1;

            newLutEntry._table |= (oldValue << numRowsCopied);
            numRowsCopied++;
        }
    }

    assert(numRowsCopied == (oldTableSize / 2));

    // fill in _sourceIndices and _sourceBit
    size_t newSrcIndex = 0;

    for (size_t oldSrcIndex = 0; oldSrcIndex < inputLutEntry._numSources; oldSrcIndex++)
    {
        if (oldSrcIndex != srcIndex)
        {
            newLutEntry._sourceIndices[newSrcIndex] = inputLutEntry._sourceIndices[oldSrcIndex];
            newLutEntry._sourceBit[newSrcIndex] = inputLutEntry._sourceBit[oldSrcIndex];
            newSrcIndex++;
        }
    }

    return newLutEntry;
}

// Detects Opcode::Lut operations where some source registers do not affect the output
// These source registers are removed
bool RemoveUnusedLutSourceRegisters(Operation& op)
{
    assert(Opcode::Lut == op._opcode);
    assert(1 == op._dst.size());

    bool didChangeIR = false;

    for (size_t dstIndex = 0; dstIndex < op._flags._lut._numDestinationBits; dstIndex++)
    {
        const LutEntry& lutEntry = op._flags._lut._lutEntries[dstIndex];

        // Loop over each source operand
        for (size_t candidateSrcIndex = 0; candidateSrcIndex < lutEntry._numSources; candidateSrcIndex++)
        {
            if (lutEntry._numSources <= c_maxLutSources)
            {
                // The 2 tables below are the rows where the candidate is 0 and the rows where it is 1,
                // each in row order: they are equal exactly when every row equals
                // the row that differs from it in the candidate only
                const size_t tableSize = 1ull << lutEntry._numSources;

                const uint64_t rowMask = (tableSize == 64) ? std::numeric_limits<uint64_t>::max()
                                                             : ((1ull << tableSize) - 1);

                const uint64_t rowsWithZero = rowMask & ~c_sourceIsOne[candidateSrcIndex];

                const uint64_t tableWithZero = lutEntry._table & rowsWithZero;

                const uint64_t tableWithOne = (lutEntry._table >> (1ull << candidateSrcIndex)) & rowsWithZero;

                if (tableWithZero != tableWithOne)
                {
                    // This source register affects the output
                    continue;
                }
            }

            // Generate 2 tables
            // 0: assuming the candidate operand has the value 0
            // 1: assuming the candidate operand has the value 1
            std::array<LutEntry, 2> tables;

            for (size_t whichTable = 0; whichTable < 2; whichTable++)
            {
                tables[whichTable] = RemoveSourceFromLut(lutEntry, candidateSrcIndex, whichTable);
            }

            if (tables[0]._table == tables[1]._table)
            {
                // Both tables are identical
                // Which indicates that this source register does not affect the output
                // Remove it
                op._flags._lut._lutEntries[dstIndex] = tables[0];

                didChangeIR = true;

                // Don't try other candidates after modifying the table
                break;
            }
        }
    }

    return didChangeIR;
}

// Find cases where entire source operands are not referenced
// Removes them so that other optimizations don't detect a false dependency
bool RemoveUnusedLutSourceOperands(Operation& op)
{
    assert(Opcode::Lut == op._opcode);
    assert(1 == op._dst.size());

    bool didChangeIR = false;

    // The usual case, decided without building the set: every source operand is referenced
    // and no lut names an operand that does not exist
    const size_t numSrc = op._src.size();

    if (numSrc <= 64)
    {
        // Bit i: source operand i is referenced
        uint64_t usedMask = 0;

        bool inRange = true;

        for (size_t dstIndex = 0; inRange && (dstIndex < op._flags._lut._numDestinationBits); dstIndex++)
        {
            const LutEntry& lutEntry = op._flags._lut._lutEntries[dstIndex];

            for (size_t i = 0; i < lutEntry._numSources; i++)
            {
                const size_t sourceOperandIndex = lutEntry._sourceIndices[i];

                if (sourceOperandIndex >= numSrc)
                {
                    inRange = false;
                    break;
                }

                usedMask |= (1ull << sourceOperandIndex);
            }
        }

        const uint64_t allMask = (numSrc == 64) ? std::numeric_limits<uint64_t>::max() : ((1ull << numSrc) - 1);

        if (inRange && (usedMask == allMask))
        {
            return false;
        }
    }

    std::set<size_t> usedSourceIndices;

    // Iterate over all LUTs, forming the set of all source operands that are referenced
    for (size_t dstIndex = 0; dstIndex < op._flags._lut._numDestinationBits; dstIndex++)
    {
        const LutEntry& lutEntry = op._flags._lut._lutEntries[dstIndex];

        for (size_t i = 0; i < lutEntry._numSources; i++)
        {
            usedSourceIndices.insert(lutEntry._sourceIndices[i]);
        }
    }

    assert(usedSourceIndices.size() <= op._src.size());

    if (usedSourceIndices.size() < op._src.size())
    {
        // At least one source operand is not referenced

        // Maps old source operands to new ones
        std::map<size_t, size_t> operandMap;

        size_t newIndex = 0;

        for (const size_t index : usedSourceIndices)
        {
            SafeInsert(operandMap, index, newIndex);
            newIndex++;
        }

        assert(newIndex == usedSourceIndices.size());

        // Generate new vector of SourceOperands - removing unreferenced operands
        std::vector<SourceOperand> newSourceOperands(operandMap.size());

        for (const auto& p : operandMap)
        {
            assert(p.first < op._src.size());
            assert(p.second < newSourceOperands.size());
            newSourceOperands[p.second] = op._src[p.first];
        }

        op._src = newSourceOperands;

        // Update LutEntry
        for (size_t dstIndex = 0; dstIndex < op._flags._lut._numDestinationBits; dstIndex++)
        {
            LutEntry& lutEntry = op._flags._lut._lutEntries[dstIndex];

            for (size_t i = 0; i < lutEntry._numSources; i++)
            {
                lutEntry._sourceIndices[i] = SafeLookup(operandMap, lutEntry._sourceIndices[i]);
            }
        }

        didChangeIR = true;
    }

    return didChangeIR;
}

// Detects LUT operations where the source register
// appears in multiple source operands
bool RemoveDuplicateLutSourceRegisters(Operation& op)
{
    assert(Opcode::Lut == op._opcode);
    assert(1 == op._dst.size());
    assert(0 == op._signExtendSourceMask); // Sign extension should be baked into the lut

    // The usual case, decided without building the maps: no register appears twice
    // (for a number of operands small enough that comparing every pair is the cheaper way)
    if (op._src.size() <= 16)
    {
        bool anyDuplicate = false;

        for (size_t i = 0; i < op._src.size(); i++)
        {
            const size_t registerIndex = op._src[i].GetAccessedRegister()._registerIndex;

            for (size_t j = 0; j < i; j++)
            {
                if (op._src[j].GetAccessedRegister()._registerIndex == registerIndex)
                {
                    anyDuplicate = true;
                }
            }
        }

        if (!anyDuplicate)
        {
            return false;
        }
    }

    // Maps register index to new operand index
    std::map<size_t, size_t> regToOperandIndex;

    // Maps old operand index to new operand index
    std::map<size_t, size_t> operandIndexMap;

    std::vector<SourceOperand> newSrcOperands;

    size_t numUniqueOperands = 0;

    bool duplicateFound = false;

    for (size_t i = 0; i < op._src.size(); i++)
    {
        const SourceOperand& srcOp = op._src[i];

        const size_t registerIndex = srcOp.GetAccessedRegister()._registerIndex;

        const auto it = regToOperandIndex.find(registerIndex);

        if (it == regToOperandIndex.end())
        {
            SafeInsert(regToOperandIndex, registerIndex, numUniqueOperands);

            SafeInsert(operandIndexMap, i, numUniqueOperands);

            newSrcOperands.push_back(srcOp);

            numUniqueOperands++;
        }
        else
        {
            duplicateFound = true;

            SafeInsert(operandIndexMap, i, it->second);
        }
    }

    if (duplicateFound)
    {
        // Update LutEntry
        for (size_t dstIndex = 0; dstIndex < op._flags._lut._numDestinationBits; dstIndex++)
        {
            LutEntry& lutEntry = op._flags._lut._lutEntries[dstIndex];

            for (size_t srcIndex = 0; srcIndex < lutEntry._numSources; srcIndex++)
            {
                lutEntry._sourceIndices[srcIndex] = SafeLookup(operandIndexMap, lutEntry._sourceIndices[srcIndex]);
            }
        }

        // Update source operand array
        op._src = std::move(newSrcOperands);
    }

    return duplicateFound;
}

// Detects truth tables that have
// duplicate input columns: the same (SourceOperandIndex, bit) pair used in multiple columns
bool RemoveDuplicateLutColumns(Operation& op)
{
    assert(Opcode::Lut == op._opcode);
    assert(1 == op._dst.size());

    bool didChangeIR = false;

    // Iterate over all LUTs, forming the set of all source operands that are referenced
    for (size_t dstIndex = 0; dstIndex < op._flags._lut._numDestinationBits; dstIndex++)
    {
        LutEntry& lutEntry = op._flags._lut._lutEntries[dstIndex];

        // The usual case, decided without building the map: no column appears twice
        {
            bool anyDuplicate = false;

            for (size_t i = 0; !anyDuplicate && (i < lutEntry._numSources); i++)
            {
                for (size_t j = 0; j < i; j++)
                {
                    if ((lutEntry._sourceIndices[i] == lutEntry._sourceIndices[j]) &&
                        (lutEntry._sourceBit[i] == lutEntry._sourceBit[j]))
                    {
                        anyDuplicate = true;
                        break;
                    }
                }
            }

            if (!anyDuplicate)
            {
                continue;
            }
        }

        using OpIndexAndBit = std::pair<size_t, size_t>;

        using OldAndNewSourceIndex = std::pair<std::set<size_t>, size_t>;

        // Maps (operand index, bit index) to LUT source index (in original and de-duplicated LUTs)
        std::map<OpIndexAndBit, OldAndNewSourceIndex> opIndexAndBitToSourceIndex;

        for (size_t sourceIndex = 0; sourceIndex < lutEntry._numSources; sourceIndex++)
        {
            const OpIndexAndBit oiab(lutEntry._sourceIndices[sourceIndex], lutEntry._sourceBit[sourceIndex]);

            const auto it = opIndexAndBitToSourceIndex.find(oiab);

            if (it == opIndexAndBitToSourceIndex.end())
            {
                OldAndNewSourceIndex sourceIndices;

                SafeInsert(sourceIndices.first, sourceIndex);
                sourceIndices.second = opIndexAndBitToSourceIndex.size();

                SafeInsert(opIndexAndBitToSourceIndex, oiab, sourceIndices);
            }
            else
            {
                OldAndNewSourceIndex& sourceIndices = it->second;

                SafeInsert(sourceIndices.first, sourceIndex);
            }
        }

        assert(opIndexAndBitToSourceIndex.size() <= lutEntry._numSources);

        if (opIndexAndBitToSourceIndex.size() < lutEntry._numSources)
        {
            // de-duplicate
            LutEntry newLut = {};

            newLut._numSources = opIndexAndBitToSourceIndex.size();

            // For each row in the de-duplicated table
            const size_t newTableSize = newLut.TableSize();

            for (size_t newTableRow = 0; newTableRow < newTableSize; newTableRow++)
            {
                size_t originalTableIndex = 0;

                // For each column in the de-duplicated table
                for (const auto& p : opIndexAndBitToSourceIndex)
                {
                    const OpIndexAndBit& oiab = p.first;
                    const std::set<size_t>& originalColumnIndices = p.second.first;
                    const size_t newColumnIndex = p.second.second;

                    if ((newTableRow >> newColumnIndex) & 0x1)
                    {
                        // Map row in de-duplicated table to many rows in original table
                        for (const size_t originalColumnIndex : originalColumnIndices)
                        {
                            originalTableIndex |= (1ull << originalColumnIndex);
                        }
                    }
                }

                if (lutEntry.GetTableEntry(originalTableIndex))
                {
                    newLut._table |= (1ull << newTableRow);
                }
            }

            for (const auto& p : opIndexAndBitToSourceIndex)
            {
                const OpIndexAndBit& oiab = p.first;
                const size_t newColumnIndex = p.second.second;

                assert(newColumnIndex < newLut._numSources);

                newLut._sourceIndices[newColumnIndex] = oiab.first;
                newLut._sourceBit[newColumnIndex] = oiab.second;
            }

            lutEntry = newLut;

            didChangeIR = true;
        }
    }

    return didChangeIR;
}

bool FixupLutOps(BasicBlock& basicBlock)
{
    bool didChangeIR = false;

    for (Operation& op : basicBlock._operations)
    {
        if (Opcode::Lut == op._opcode)
        {
            // Run to convergence, because some optimizations that follow assume this
            do
            {
                bool makingProgress = false;

                if (FixupLutOp(op))
                {
                    makingProgress = true;
                }

                if (RemoveUnusedLutSourceRegisters(op))
                {
                    makingProgress = true;
                }

                if (RemoveUnusedLutSourceOperands(op))
                {
                    makingProgress = true;
                }

                if (RemoveDuplicateLutSourceRegisters(op))
                {
                    makingProgress = true;
                }

                if (RemoveDuplicateLutColumns(op))
                {
                    makingProgress = true;
                }

                if (DetectConstantLut(op))
                {
                    makingProgress = true;
                }

                if (makingProgress)
                {
                    didChangeIR = true;
                }

                // DetectConstantLut can transform a lut into an operation that moves a constant
                if (!makingProgress || (Opcode::Lut != op._opcode))
                {
                    break;
                }
            } while (true);
        }
    }

    return didChangeIR;
}

// Bit-level constant propagation for lut operations: upstream's implementation, unchanged but for
// its last three parameters. It is what BitConstantSolver (below) must agree with, it runs
// when a function has a shape the solver does not cover, and KG_BACKEND_BCP selects it or
// checks the solver against it.
// applyResults: false to stop once the analysis has converged, leaving the IR alone.
// afterAnalysis: called with the converged analysis.
template <typename AfterAnalysis>
bool BitConstantPropagationReference(Program& program, ControlFlowGraph& controlFlowGraph, Function& function,
                                     ConstantBitMap* const constantBitMap, ChangedBlocks* const changedBlocks,
                                     const bool applyResults, const AfterAnalysis& afterAnalysis)
{
    // Maps bit index to known value
    using BitToValue = std::map<size_t, bool>;

    using dfa_t = DataFlowAnalysis<BitToValue>;

    // Maps bit index to a mapping of source operand to known value
    using BitToSrcLiteralValueMap = std::map<size_t, LutLiteralValueTable>;

    const OperationEnumerationMode enumerationMode = controlFlowGraph.GetEnumerationMode();

    const auto lookupBit = [](const dfa_t::RegToT& regToBitToValue, const size_t registerIndex, const size_t bitIndex)
    {
        boost::optional<bool> result;

        const auto it = regToBitToValue.find(registerIndex);
        if (it != regToBitToValue.end())
        {
            const BitToValue& btv = it->second;

            const auto it2 = btv.find(bitIndex);
            if (it2 != btv.end())
            {
                result = boost::optional<bool>(it2->second);
            }
        }

        return result;
    };

    const auto intersectCb = [](const BitToValue& a, const BitToValue& b)
    {
        BitToValue result;

        for (const auto& p : a)
        {
            const auto it = b.find(p.first);
            if ((it != b.end()) && (it->second == p.second))
            {
                SafeInsert(result, p.first, p.second);
            }
        }

        return result;
    };

    const auto translateCb = [](const BitToValue& inputBits, ControlFlowGraph& cfg, const dfa_t::Direction direction,
                                BasicBlock* const from, BasicBlock* const to)
    {
        // BitToValue does not contain register indices, so no translation is necessary
        return inputBits;
    };

    const auto evalAdd = [&](const Operation& inputOp, BitToValue& constantBits, dfa_t::RegToT& regToBitToValue)
    {
        assert(Opcode::BinaryOp == inputOp._opcode);
        assert(ParseTreeBinaryOpTypeAdd == inputOp._flags._binaryOpType);

        assert(2 == inputOp._src.size());
        assert(1 == inputOp._dst.size());

        const size_t dstWidth = inputOp._dst[0].Width(program);

        // For each source operand
        // Determine the maximum index of a bit that could be non-zero
        std::array<size_t, 2> maxNonZeroSrcBit = {};

        for (size_t srcOpIndex = 0; srcOpIndex < 2; srcOpIndex++)
        {
            size_t& result = maxNonZeroSrcBit[srcOpIndex];

            const bool signExtend = inputOp.ShouldSignExtend(srcOpIndex);

            const SourceOperand& srcOp = inputOp._src[srcOpIndex];

            if (SourceOperandType::Literal == srcOp.Type())
            {
                const Literal& literal = srcOp.GetLiteral();

                const mp_int resizedLiteral = Resize(literal, signExtend, dstWidth);

                result = (resizedLiteral == 0) ? 0 : msb(resizedLiteral);
            }
            else
            {
                assert(SourceOperandType::Register == srcOp.Type());

                const size_t registerIndex = srcOp.GetAccessedRegister()._registerIndex;

                const size_t registerWidth = srcOp.Width(program);

                assert(dstWidth > 0);

                // Check to see if the MSB of the source is known
                const boost::optional<bool> srcMsbKnownValue =
                    lookupBit(regToBitToValue, registerIndex, registerWidth - 1);

                for (size_t bitIndexPlusOne = dstWidth; bitIndexPlusOne > 0; bitIndexPlusOne--)
                {
                    const size_t bitIndex = bitIndexPlusOne - 1;

                    if (bitIndex < registerWidth)
                    {
                        // Check if this bit has a known value
                        const boost::optional<bool> knownValue = lookupBit(regToBitToValue, registerIndex, bitIndex);

                        if (knownValue)
                        {
                            if (*knownValue)
                            {
                                // Found a known constant non-zero bit
                                result = bitIndex;
                                break;
                            }
                            else
                            {
                                // Found a known zero bit
                                // Continue searching
                            }
                        }
                        else
                        {
                            // Unknown non-constant bit
                            // It could be non-zero at runtime
                            result = bitIndex;
                            break;
                        }
                    }
                    else
                    {
                        if (signExtend)
                        {
                            if (srcMsbKnownValue)
                            {
                                if (*srcMsbKnownValue)
                                {
                                    // Sign-extending a non-zero MSB
                                    result = bitIndex;
                                    break;
                                }
                                else
                                {
                                    // Sign-extending a zero MSB
                                }
                            }
                            else
                            {
                                // MSB is unknown
                                result = bitIndex;
                                break;
                            }
                        }
                        else
                        {
                            // Zero-extend, this bit is known to be zero
                        }
                    }
                }
            }
        }

        // Record which destination bits are zero
        // +1 here because the carry can result in 1 more bit being set in the sum
        // +1 again because the first zero bit is one beyond that
        const size_t firstZeroDstBit = std::max(maxNonZeroSrcBit[0], maxNonZeroSrcBit[1]) + 2;

        for (size_t i = firstZeroDstBit; i < dstWidth; i++)
        {
            SafeInsert(constantBits, i, false);
        }
    };

    const auto evaluateLut = [&](const Operation& inputOp, BitToSrcLiteralValueMap& optimizations,
                                 BitToValue& constantBits, dfa_t::RegToT& regToBitToValue)
    {
        bool result = false;

        LutArenaAllocator allocator;

        Operation tempOp = inputOp;

        // DeepCopy is used to enable this function to modify the LUTs in tempOp._flags._lut
        // without modifying the original LUTs
        if (LowerToLut(program, tempOp, allocator.LutFn(), LowerToLutBehavior::DeepCopy))
        {
            assert(Opcode::Lut == tempOp._opcode);
            assert(1 == tempOp._dst.size());

            assert(tempOp._flags._lut._numDestinationBits == tempOp._dst[0].Width(program));

            // Determine if knowledge of constant input bits is helpful
            for (size_t dstBitIndex = 0; dstBitIndex < tempOp._flags._lut._numDestinationBits; dstBitIndex++)
            {
                LutLiteralValueTable lutLiteralValueTable;

                const LutEntry& lutEntry = tempOp._flags._lut._lutEntries[dstBitIndex];

                for (size_t sourceIndex = 0; sourceIndex < lutEntry._numSources; sourceIndex++)
                {
                    const size_t sourceOperandIndex = lutEntry._sourceIndices[sourceIndex];

                    const size_t sourceBitIndex = lutEntry._sourceBit[sourceIndex];

                    if (SourceOperandType::Register == tempOp._src[sourceOperandIndex].Type())
                    {
                        const size_t sourceRegisterIndex =
                            tempOp._src[sourceOperandIndex].GetAccessedRegister()._registerIndex;

                        const boost::optional<bool> knownValue =
                            lookupBit(regToBitToValue, sourceRegisterIndex, sourceBitIndex);

                        if (knownValue)
                        {
                            lutLiteralValueTable[sourceIndex] = *knownValue ? 1ull : 0ul;
                        }
                    }
                }

                // Check to see if any element in lutLiteralValueTable is set
                bool anyOptimizationPresent = false;

                for (const boost::optional<uint64_t>& v : lutLiteralValueTable)
                {
                    anyOptimizationPresent = anyOptimizationPresent || v.is_initialized();
                }

                if (anyOptimizationPresent)
                {
                    SafeInsert(optimizations, dstBitIndex, lutLiteralValueTable);
                }
            }

            // Modify tempOp based on constant inputs
            for (const auto& p : optimizations)
            {
                assert(p.first < tempOp._flags._lut._numDestinationBits);
                LutEntry& le = tempOp._flags._lut._lutEntries[p.first];

                SetConstantLutSources(tempOp, le, p.second);
            }

            // Determine which output bits are constant
            for (size_t i = 0; i < tempOp._flags._lut._numDestinationBits; i++)
            {
                const LutEntry& lutEntry = tempOp._flags._lut._lutEntries[i];

                if (lutEntry.IsConstantZero())
                {
                    SafeInsert(constantBits, i, false);
                }
                else if (lutEntry.IsConstantOne())
                {
                    SafeInsert(constantBits, i, true);
                }
            }

            result = true;
        }

        return result;
    };

    bool didChangeIR = false;

    const auto operationCb =
        [&](const Operation& inputOp, dfa_t::RegToT& regToBitToValue, const bool isFinalPass, const bool allowNewLuts)
    {
        // Record that nothing is known about all destination registers
        // Note that it is insufficient to clear entries in RegToT
        bool hasFifoDst = false;

        for (const DestinationOperand& dstOp : inputOp._dst)
        {
            if (DestinationOperandType::Register == dstOp.Type())
            {
                if (IsLocalRegisterType(program._registerTable[dstOp.GetAccessedRegister()._registerIndex]._type))
                {
                    regToBitToValue[dstOp.GetAccessedRegister()._registerIndex] = BitToValue();
                }
            }
            else
            {
                assert(DestinationOperandType::Fifo == dstOp.Type());
                hasFifoDst = true;
            }
        }

        // Only consider operations that act on local registers
        if (!OperationUsesOnlyLocalReg(program, inputOp))
        {
            return;
        }

        // Optimization assumes all destinations are registers
        if (hasFifoDst)
        {
            return;
        }

        // Only analyze/transform operations that can be converted to Opcode::Lut
        // and additions
        const bool isAdd =
            (Opcode::BinaryOp == inputOp._opcode) && (ParseTreeBinaryOpTypeAdd == inputOp._flags._binaryOpType);

        if (!CanOpcodeBeLoweredToLut(inputOp._opcode) && !isAdd)
        {
            return;
        }

        // Determine which destination bits are constant
        BitToSrcLiteralValueMap optimizations;
        BitToValue constantBits;

        if (evaluateLut(inputOp, optimizations, constantBits, regToBitToValue))
        {
        }
        else if (isAdd)
        {
            assert(constantBits.empty());
            assert(optimizations.empty());

            evalAdd(inputOp, constantBits, regToBitToValue);
        }

        // Update regToBitToValue
        assert(1 == inputOp._dst.size());

        const size_t dstRegisterIndex = inputOp._dst[0].GetAccessedRegister()._registerIndex;

        regToBitToValue[dstRegisterIndex] = constantBits;

        if (isFinalPass && constantBitMap)
        {
            // Store information about constant output values
            SafeInsert(*constantBitMap, dstRegisterIndex, constantBits);
        }

        // If some sources are known to be constant
        // then convert the operation to a lut and
        // bake that information in
        if (isFinalPass && allowNewLuts && !optimizations.empty())
        {
            // IR modifications only occur after data flow analysis has converged
            Operation& nonConstInputOp = const_cast<Operation&>(inputOp);

            // Convert to LUT (permanently)
            const bool lowerResult = LowerToLut(program, nonConstInputOp, AllocateLut);
            assert(lowerResult);

            for (const auto& p : optimizations)
            {
                assert(p.first < nonConstInputOp._flags._lut._numDestinationBits);
                LutEntry& le = nonConstInputOp._flags._lut._lutEntries[p.first];

                SetConstantLutSources(nonConstInputOp, le, p.second);
            }

            didChangeIR = true;
        }
    };

    dfa_t dfa(program, function, controlFlowGraph, dfa_t::Direction::Forward, enumerationMode, translateCb, intersectCb,
              [&](const Operation& op, dfa_t::RegToT& regToBitToValue)
              { operationCb(op, regToBitToValue, false, false); });

    afterAnalysis(dfa);

    if (!applyResults)
    {
        return false;
    }

    //  Now that the analysis has converged, modify the IR based on the results of the analysis
    for (BasicBlock& bb : function._basicBlocks)
    {
        // Only insert new lut operations when
        // when the optimization level is > 1
        // and the device supports LUTs
        // and when running during the optimization passes
        // This function is also called at the end of compilation
        // to determine which bits are constant.
        // Do not modify operations in that pass.
        const bool insertLuts = (GetCodeGenConfig()._optimize > 1) && GetCodeGenDeviceConfig()._supportsLuts &&
                                (OperationEnumerationMode::Unscheduled == enumerationMode);

        // This will be modified
        dfa_t::RegToT regToBitToValue = dfa.GetRegisterMap(&bb);

        const bool didChangePreviousBlocks = didChangeIR;
        didChangeIR = false;

        ForEachOperationForward(
            bb, [&](Operation& op) { operationCb(op, regToBitToValue, true, insertLuts); }, enumerationMode);

        if (didChangeIR && changedBlocks)
        {
            changedBlocks->Add(bb);
        }

        didChangeIR = didChangeIR || didChangePreviousBlocks;
    }

    return didChangeIR;
}

namespace
{
// ---------------------------------------------------------------------------------------------
// BitConstantPropagation's own solver.
//
// The analysis is the one DataFlowAnalysis<std::map<size_t, bool>> computes (kept above as
// BitConstantPropagationReference): the same per-block maps, the same joins over the processed
// predecessors only, the same test for "did this block's map change", and so the same sequence
// of visits for a given order of popping the work list. What differs is the representation and
// that order:
//
// - A block's map is the set of registers it has an entry for (a bit set over a numbering of the
//   function's registers that can ever have an entry) and, for the registers with at least one
//   known bit, two masks: which bits are known, and their values. "No entry" and "an entry
//   with no known bit" stay distinct, because the reference's change test and its treatment of
//   an empty map see the difference.
// - Renaming across an edge is taken from the control flow graph as data, once per edge.
// - The work list pops the block that comes first in a reverse post-order of the graph, where
//   the reference pops the block at the lowest heap address.
//
// doc/backend-perf/notes/bit-constant-propagation.md has the argument for why the maps are the same.
// ---------------------------------------------------------------------------------------------

using BitWord = uint64_t;

inline bool TestBit(const BitWord* const words, const size_t i) { return 0 != ((words[i >> 6] >> (i & 63)) & 1); }

inline void SetBit(BitWord* const words, const size_t i) { words[i >> 6] |= (BitWord(1) << (i & 63)); }

inline void ClearBit(BitWord* const words, const size_t i) { words[i >> 6] &= ~(BitWord(1) << (i & 63)); }

inline bool AnyBit(const BitWord* const words, const size_t numWords)
{
    for (size_t i = 0; i < numWords; i++)
    {
        if (words[i] != 0)
        {
            return true;
        }
    }

    return false;
}

// Numbers the registers of one function densely, in the order they are added
class LocalRegisterNumbering
{
  public:
    static const uint32_t c_none = std::numeric_limits<uint32_t>::max();

    explicit LocalRegisterNumbering(const Program& program) : _locals(GetLocals())
    {
        _locals.Begin(program._registerTable.size());
    }

    size_t Size() const { return _registers.size(); }

    size_t RegisterIndex(const size_t local) const { return _registers[local]; }

    uint32_t Find(const size_t registerIndex) const { return _locals.Get(registerIndex)._local; }

    uint32_t Add(const size_t registerIndex)
    {
        uint32_t& local = _locals.Get(registerIndex)._local;

        if (local == c_none)
        {
            local = static_cast<uint32_t>(_registers.size());

            _registers.push_back(registerIndex);
        }

        return local;
    }

  private:
    struct Local
    {
        uint32_t _local = c_none;
    };

    // It has the size of the whole program's register table, so the numberings of a thread, of which one exists at a
    // time, share it
    static RegisterMap<Local>& GetLocals()
    {
        static thread_local RegisterMap<Local> locals;

        return locals;
    }

    RegisterMap<Local>& _locals;
    std::vector<size_t> _registers;
};

class BitConstantSolver
{
  public:
    BitConstantSolver(Program& program, ControlFlowGraph& cfg, Function& function, ConstantBitMap* const constantBitMap)
        : _program(program), _cfg(cfg), _function(function), _constantBitMap(constantBitMap),
          _enumerationMode(cfg.GetEnumerationMode()), _supported(true), _didChangeIR(false), _numbering(program),
          _keyWords(0),
          _anyNonLocal(false), _stampCounter(0), _lutScratchUsed(0),
          _allocateScratchLut([this](const size_t numDstBits) { return AllocateScratchLut(numDstBits); })
    {
        Prepare();
    }

    // False if the function has a shape this representation does not cover;
    // the caller then runs the reference implementation.
    bool Supported() const { return _supported; }

    // The reference's DataFlowAnalysis constructor
    void Solve()
    {
        if (_blocks.empty())
        {
            return;
        }

        // Ranks of the blocks waiting to be traversed. Starts with the first basic block only.
        std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<uint32_t>> workList;

        std::vector<uint32_t> rankToBlock(_blocks.size(), 0);

        for (size_t i = 0; i < _blocks.size(); i++)
        {
            if (_blocks[i]._rank != c_noRank)
            {
                rankToBlock[_blocks[i]._rank] = static_cast<uint32_t>(i);
            }
        }

        workList.push(_blocks[0]._rank);
        _blocks[0]._queued = true;

        while (!workList.empty())
        {
            const uint32_t blockIndex = rankToBlock[workList.top()];
            workList.pop();

            Block& block = _blocks[blockIndex];
            block._queued = false;

            // Join of the maps of the predecessors that have been processed
            std::fill(_keysWork.begin(), _keysWork.end(), 0);

            bool isFirst = true;

            for (const uint32_t edgeIndex : block._predEdges)
            {
                const Edge& edge = _edges[edgeIndex];

                const Block& pred = _blocks[edge._pred];

                if (!pred._processed)
                {
                    // Not processed yet: nothing flows from it
                    continue;
                }

                if (isFirst)
                {
                    TranslateKeys(pred, edge, _keysWork);

                    LoadFacts(pred, &edge, true);

                    isFirst = false;
                }
                else
                {
                    TranslateKeys(pred, edge, _keysTmp);

                    for (size_t i = 0; i < _keyWords; i++)
                    {
                        _keysWork[i] &= _keysTmp[i];
                    }

                    LoadFacts(pred, &edge, false);
                }
            }

            BuildPlans(block);

            for (const OpPlan& plan : block._plans)
            {
                ProcessOperation(plan, false, false);
            }

            // Only local registers should be in the register maps
            if (_anyNonLocal)
            {
                for (size_t i = 0; i < _keyWords; i++)
                {
                    BitWord nonLocal = _keysWork[i] & _nonLocalMask[i];

                    while (nonLocal != 0)
                    {
                        const size_t local = (i * 64) + static_cast<size_t>(llvm::countr_zero(nonLocal));

                        DataFlowAssertLocalRegister(_program, _numbering.RegisterIndex(local));

                        nonLocal &= (nonLocal - 1);
                    }
                }
            }

            if (StoreAndCheckForChange(block))
            {
                for (const uint32_t succ : block._succs)
                {
                    Block& succBlock = _blocks[succ];

                    if (!succBlock._queued)
                    {
                        succBlock._queued = true;

                        workList.push(succBlock._rank);
                    }
                }
            }

            block._processed = true;

            ClearFacts();
        }
    }

    // The reference's sweep once the analysis has converged
    bool Apply(ChangedBlocks* const changedBlocks)
    {
        bool didChangeAnyBlock = false;

        for (Block& block : _blocks)
        {
            _didChangeIR = false;

            // Only insert new lut operations when
            // when the optimization level is > 1
            // and the device supports LUTs
            // and when running during the optimization passes
            // This function is also called at the end of compilation
            // to determine which bits are constant.
            // Do not modify operations in that pass.
            const bool insertLuts = (GetCodeGenConfig()._optimize > 1) && GetCodeGenDeviceConfig()._supportsLuts &&
                                    (OperationEnumerationMode::Unscheduled == _enumerationMode);

            // The sweep starts from the map the analysis stored for the block,
            // which is the map at the end of the block, as it does in the reference
            LoadFacts(block, nullptr, true);

            BuildPlans(block);

            for (const OpPlan& plan : block._plans)
            {
                ProcessOperation(plan, true, insertLuts);
            }

            ClearFacts();

            if (_didChangeIR)
            {
                didChangeAnyBlock = true;

                if (changedBlocks)
                {
                    changedBlocks->Add(*block._bb);
                }
            }
        }

        return didChangeAnyBlock;
    }

    // False if no known bits are stored for the register, because no other block needs them
    bool IsFollowed(const size_t registerIndex) const
    {
        const uint32_t local = _numbering.Find(registerIndex);

        return (local == c_none) || TestBit(_followed.data(), local);
    }

    // The map stored for a block, in the reference's form (for the check against it)
    std::map<size_t, std::map<size_t, bool>> GetRegisterMap(BasicBlock* const bb) const
    {
        std::map<size_t, std::map<size_t, bool>> result;

        const Block& block = _blocks[SafeLookup(_blockIndex, bb)];

        if (!block._keys.empty())
        {
            for (size_t local = 0; local < _numbering.Size(); local++)
            {
                if (TestBit(block._keys.data(), local))
                {
                    result[_numbering.RegisterIndex(local)];
                }
            }
        }

        size_t pos = 0;

        for (const uint32_t local : block._factRegs)
        {
            const size_t numWords = _regWords[local];

            const BitWord* const known = &block._factWords[pos];
            const BitWord* const value = known + numWords;
            pos += 2 * numWords;

            std::map<size_t, bool>& bits = result[_numbering.RegisterIndex(local)];

            for (size_t bit = 0; bit < _regWidth[local]; bit++)
            {
                if (TestBit(known, bit))
                {
                    bits[bit] = TestBit(value, bit);
                }
            }
        }

        return result;
    }

  private:
    static const uint32_t c_noRank = std::numeric_limits<uint32_t>::max();

    static const uint32_t c_none = LocalRegisterNumbering::c_none;

    // One destination bit of an operation as a lut: LutEntry, with each source resolved
    // to a numbered register (c_none: a register that never has an entry, or not a register)
    struct PlanEntry
    {
        uint64_t _table;
        uint32_t _srcLocal[c_maxLutSources];
        uint32_t _srcBit[c_maxLutSources];
        uint8_t _numSources;

        // Bit i: source i is not a register operand
        uint8_t _nonRegisterSources;
    };

    enum class PlanKind : uint8_t
    {
        // Nothing beyond forgetting its destinations
        Skip,

        // Lowers to a lut, held in _planEntries
        Lut,

        // Lowers to a lut, lowered again at each evaluation (the pool is full)
        LutUncached,

        // An addition that does not lower to a lut
        Add,

        // Does not lower to a lut: no constant bit
        None
    };

    // What does not change about an operation while the analysis runs:
    // found before the operation's first evaluation, used at all of them
    struct OpPlan
    {
        Operation* _operation = nullptr;

        PlanKind _kind = PlanKind::Skip;

        // The operation is a lut already: the final sweep reads its table again,
        // which an earlier operation of the sweep may have rewritten (operations can share one)
        bool _isLutOpcode = false;

        // For PlanKind::Lut: the destination has a constant bit even if nothing is known about the sources
        bool _hasConstantBits = false;

        // Unless PlanKind::Skip
        uint32_t _dstLocal = c_none;
        size_t _dstWidth = 0;

        // Local destination registers, in _planDstLocals
        uint32_t _numDst = 0;
        size_t _firstDst = 0;

        // For PlanKind::Lut, in _planEntries
        size_t _numEntries = 0;
        size_t _firstEntry = 0;

        // For PlanKind::Lut, the registers it reads, in _planSrcLocals
        size_t _numSrc = 0;
        size_t _firstSrc = 0;
    };

    struct Edge
    {
        uint32_t _pred;
        uint32_t _succ;

        // False: a register that is not renamed has no counterpart in the successor
        bool _othersPassThrough;

        // (number in the predecessor, number in the successor), ascending by the first.
        // Registers that the predecessor drops are not listed.
        std::vector<std::pair<uint32_t, uint32_t>> _renamed;
    };

    struct Block
    {
        BasicBlock* _bb = nullptr;

        // Indices into _edges, ascending by predecessor
        std::vector<uint32_t> _predEdges;

        // Block indices, ascending
        std::vector<uint32_t> _succs;

        // Registers that have no counterpart in any successor. Empty: none.
        std::vector<BitWord> _dropped;

        // Position in the reverse post-order; c_noRank if the first block does not reach this one
        uint32_t _rank = c_noRank;

        bool _queued = false;

        // Traversed at least once
        bool _processed = false;

        bool _hasPlans = false;

        // The map stored for the block: the registers with an entry (empty: none) ...
        std::vector<BitWord> _keys;

        // ... and those with at least one known bit, each with its known mask then its value mask in _factWords
        // (registers in _followed only)
        std::vector<uint32_t> _factRegs;
        std::vector<BitWord> _factWords;

        // One per operation, in the order ForEachOperationForward gives them
        std::vector<OpPlan> _plans;
    };

    void Prepare()
    {
        for (BasicBlock& bb : _function._basicBlocks)
        {
            _blockIndex[&bb] = _blocks.size();

            _blocks.emplace_back();
            _blocks.back()._bb = &bb;
        }

        if (_blocks.size() >= c_noRank)
        {
            _supported = false;
            return;
        }

        // For each numbered register, the last block that writes it
        std::vector<const Block*> writers;

        // Registers which a block reads before it writes them (or never does)
        std::vector<size_t> readFromOtherBlocks;

        // Every local register that is written can have an entry
        for (Block& block : _blocks)
        {
            ForEachOperationForward(
                *block._bb,
                [&](Operation& op)
                {
                    for (const SourceOperand& srcOp : op._src)
                    {
                        if (SourceOperandType::Register == srcOp.Type())
                        {
                            const size_t registerIndex = srcOp.GetAccessedRegister()._registerIndex;

                            const uint32_t local = _numbering.Find(registerIndex);

                            if ((local == c_none) || (writers[local] != &block))
                            {
                                readFromOtherBlocks.push_back(registerIndex);
                            }
                        }
                    }

                    for (const DestinationOperand& dstOp : op._dst)
                    {
                        if (DestinationOperandType::Register == dstOp.Type())
                        {
                            const size_t registerIndex = dstOp.GetAccessedRegister()._registerIndex;

                            if (IsLocalRegisterType(_program._registerTable[registerIndex]._type))
                            {
                                const uint32_t local = _numbering.Add(registerIndex);

                                writers.resize(_numbering.Size(), nullptr);

                                writers[local] = &block;
                            }
                        }
                    }
                },
                _enumerationMode);
        }

        // Edges, in a fixed order
        struct RawEdge
        {
            uint32_t _pred;
            uint32_t _succ;
            LocalRenamingToSuccessor _renaming;
        };

        std::vector<RawEdge> rawEdges;

        for (size_t i = 0; i < _blocks.size(); i++)
        {
            Block& block = _blocks[i];

            for (BasicBlock* const successor : _cfg.GetSuccessors(block._bb))
            {
                const auto it = _blockIndex.find(successor);

                if (it == _blockIndex.end())
                {
                    _supported = false;
                    return;
                }

                block._succs.push_back(static_cast<uint32_t>(it->second));
            }

            std::sort(block._succs.begin(), block._succs.end());

            for (const uint32_t succ : block._succs)
            {
                rawEdges.push_back(RawEdge{static_cast<uint32_t>(i), succ,
                                           _cfg.GetRenamingToSuccessor(block._bb, _blocks[succ]._bb)});
            }
        }

        // ... and so can every register that one with an entry is renamed to
        bool grew = false;

        do
        {
            grew = false;

            for (const RawEdge& rawEdge : rawEdges)
            {
                for (const std::pair<size_t, size_t>& p : rawEdge._renaming._renamed)
                {
                    if ((_numbering.Find(p.first) != c_none) && (_numbering.Find(p.second) == c_none))
                    {
                        _numbering.Add(p.second);

                        grew = true;
                    }
                }
            }
        } while (grew);

        const size_t numRegisters = _numbering.Size();

        if (numRegisters >= c_none)
        {
            _supported = false;
            return;
        }

        _keyWords = (numRegisters + 63) / 64;

        // What is known about a register at the end of a block matters if another block reads the register,
        // or one that it is renamed to
        _followed.assign(_keyWords, 0);

        for (const size_t registerIndex : readFromOtherBlocks)
        {
            const uint32_t local = _numbering.Find(registerIndex);

            if (local != c_none)
            {
                SetBit(_followed.data(), local);
            }
        }

        do
        {
            grew = false;

            for (auto rawEdge = rawEdges.rbegin(); rawEdge != rawEdges.rend(); ++rawEdge)
            {
                for (const std::pair<size_t, size_t>& p : rawEdge->_renaming._renamed)
                {
                    const uint32_t from = _numbering.Find(p.first);
                    const uint32_t to = _numbering.Find(p.second);

                    if ((from != c_none) && (to != c_none) && TestBit(_followed.data(), to) &&
                        !TestBit(_followed.data(), from))
                    {
                        SetBit(_followed.data(), from);

                        grew = true;
                    }
                }
            }
        } while (grew);

        _regWidth.resize(numRegisters);
        _regWords.resize(numRegisters);
        _regWordOffset.resize(numRegisters);

        _nonLocalMask.assign(_keyWords, 0);

        size_t totalWords = 0;

        for (size_t local = 0; local < numRegisters; local++)
        {
            const RegisterDescription& regDesc = _program._registerTable[_numbering.RegisterIndex(local)];

            _regWidth[local] = regDesc._width;
            _regWords[local] = (regDesc._width + 63) / 64;
            _regWordOffset[local] = totalWords;

            totalWords += _regWords[local];

            if (!IsLocalRegisterType(regDesc._type))
            {
                SetBit(_nonLocalMask.data(), local);

                _anyNonLocal = true;
            }
        }

        _edges.reserve(rawEdges.size());

        for (const RawEdge& rawEdge : rawEdges)
        {
            Block& pred = _blocks[rawEdge._pred];

            const LocalRenamingToSuccessor& renaming = rawEdge._renaming;

            if (renaming._dropped && pred._dropped.empty() && !renaming._dropped->empty())
            {
                pred._dropped.assign(_keyWords, 0);

                for (const size_t registerIndex : *renaming._dropped)
                {
                    const uint32_t local = _numbering.Find(registerIndex);

                    if (local != c_none)
                    {
                        SetBit(pred._dropped.data(), local);
                    }
                }
            }

            Edge edge = {};

            edge._pred = rawEdge._pred;
            edge._succ = rawEdge._succ;
            edge._othersPassThrough = renaming._othersPassThrough;

            for (const std::pair<size_t, size_t>& p : renaming._renamed)
            {
                const uint32_t from = _numbering.Find(p.first);

                if (from == c_none)
                {
                    // Never has an entry
                    continue;
                }

                if (!pred._dropped.empty() && TestBit(pred._dropped.data(), from))
                {
                    continue;
                }

                const uint32_t to = _numbering.Find(p.second);

                if ((to == c_none) || (_regWidth[from] != _regWidth[to]))
                {
                    // The masks of a register are as wide as the register;
                    // an entry cannot move to a register of another width
                    _supported = false;
                    return;
                }

                edge._renamed.push_back(std::pair<uint32_t, uint32_t>(from, to));
            }

            std::sort(edge._renamed.begin(), edge._renamed.end());

            _blocks[rawEdge._succ]._predEdges.push_back(static_cast<uint32_t>(_edges.size()));

            _edges.push_back(std::move(edge));
        }

        ComputeRanks();

        _keysWork.assign(_keyWords, 0);
        _keysTmp.assign(_keyWords, 0);

        _known.assign(totalWords, 0);
        _value.assign(totalWords, 0);

        _inActive.assign(numRegisters, 0);
        _stamp.assign(numRegisters, 0);
    }

    // Reverse post-order of the blocks the first block reaches, successors taken in block order
    void ComputeRanks()
    {
        if (_blocks.empty())
        {
            return;
        }

        std::vector<uint32_t> postOrder;
        postOrder.reserve(_blocks.size());

        std::vector<uint8_t> visited(_blocks.size(), 0);

        // (block, index of the next successor to look at)
        std::vector<std::pair<uint32_t, uint32_t>> stack;

        stack.push_back(std::pair<uint32_t, uint32_t>(0, 0));
        visited[0] = 1;

        while (!stack.empty())
        {
            const uint32_t blockIndex = stack.back().first;

            const std::vector<uint32_t>& succs = _blocks[blockIndex]._succs;

            if (stack.back().second < succs.size())
            {
                const uint32_t succ = succs[stack.back().second];

                stack.back().second++;

                if (!visited[succ])
                {
                    visited[succ] = 1;

                    stack.push_back(std::pair<uint32_t, uint32_t>(succ, 0));
                }
            }
            else
            {
                postOrder.push_back(blockIndex);

                stack.pop_back();
            }
        }

        for (size_t i = 0; i < postOrder.size(); i++)
        {
            _blocks[postOrder[i]]._rank = static_cast<uint32_t>(postOrder.size() - 1 - i);
        }
    }

    // The registers that have an entry in pred's map, renamed across the edge
    void TranslateKeys(const Block& pred, const Edge& edge, std::vector<BitWord>& result)
    {
        if (pred._keys.empty())
        {
            std::fill(result.begin(), result.end(), 0);
            return;
        }

        const BitWord* const keys = pred._keys.data();

        if (edge._othersPassThrough)
        {
            if (pred._dropped.empty())
            {
                std::copy(pred._keys.begin(), pred._keys.end(), result.begin());
            }
            else
            {
                for (size_t i = 0; i < _keyWords; i++)
                {
                    result[i] = keys[i] & ~pred._dropped[i];
                }
            }

            for (const std::pair<uint32_t, uint32_t>& p : edge._renamed)
            {
                ClearBit(result.data(), p.first);
            }
        }
        else
        {
            std::fill(result.begin(), result.end(), 0);
        }

        for (const std::pair<uint32_t, uint32_t>& p : edge._renamed)
        {
            if (TestBit(keys, p.first))
            {
                if (TestBit(result.data(), p.second))
                {
                    // Two registers of the predecessor become one register in the successor:
                    // the reference's SafeInsert into the translated map
                    throw RuntimeErrorWithTrace("Item already exists in a map");
                }

                SetBit(result.data(), p.second);
            }
        }
    }

    // The number in the successor of a register that has an entry in the predecessor's map
    uint32_t Translate(const Block& pred, const Edge& edge, const uint32_t local) const
    {
        if (!pred._dropped.empty() && TestBit(pred._dropped.data(), local))
        {
            return c_none;
        }

        const auto it =
            std::lower_bound(edge._renamed.begin(), edge._renamed.end(), std::pair<uint32_t, uint32_t>(local, 0));

        if ((it != edge._renamed.end()) && (it->first == local))
        {
            return it->second;
        }

        return edge._othersPassThrough ? local : c_none;
    }

    void Activate(const uint32_t local)
    {
        if (!_inActive[local])
        {
            _inActive[local] = 1;

            _active.push_back(local);
        }
    }

    // Brings the known bits stored for `src` into the working map.
    // edge: the edge they cross (null: none, the block's own map).
    // isFirst: the working map has no known bits yet, and takes them;
    // otherwise it keeps the bits that are known, with the same value, on both sides.
    void LoadFacts(const Block& src, const Edge* const edge, const bool isFirst)
    {
        if (!isFirst)
        {
            _stampCounter++;
        }

        size_t pos = 0;

        for (const uint32_t srcLocal : src._factRegs)
        {
            const size_t numWords = _regWords[srcLocal];

            const BitWord* const srcKnown = &src._factWords[pos];
            const BitWord* const srcValue = srcKnown + numWords;
            pos += 2 * numWords;

            const uint32_t local = edge ? Translate(src, *edge, srcLocal) : srcLocal;

            if (local == c_none)
            {
                continue;
            }

            BitWord* const known = &_known[_regWordOffset[local]];
            BitWord* const value = &_value[_regWordOffset[local]];

            if (isFirst)
            {
                for (size_t i = 0; i < numWords; i++)
                {
                    known[i] = srcKnown[i];
                    value[i] = srcValue[i];
                }

                Activate(local);
            }
            else if (_inActive[local])
            {
                for (size_t i = 0; i < numWords; i++)
                {
                    const BitWord k = known[i] & srcKnown[i] & ~(value[i] ^ srcValue[i]);

                    known[i] = k;
                    value[i] &= k;
                }

                _stamp[local] = _stampCounter;
            }
        }

        if (!isFirst)
        {
            // A register with no known bit on this side has none in the join
            for (const uint32_t local : _active)
            {
                if (_stamp[local] != _stampCounter)
                {
                    ZeroFact(local);
                }
            }
        }
    }

    void ZeroFact(const uint32_t local)
    {
        const size_t numWords = _regWords[local];

        BitWord* const known = &_known[_regWordOffset[local]];
        BitWord* const value = &_value[_regWordOffset[local]];

        for (size_t i = 0; i < numWords; i++)
        {
            known[i] = 0;
            value[i] = 0;
        }
    }

    // Empties the working map's known bits
    void ClearFacts()
    {
        for (const uint32_t local : _active)
        {
            ZeroFact(local);

            _inActive[local] = 0;
        }

        _active.clear();
    }

    // InsertAndCheckForChange on the block's map
    bool StoreAndCheckForChange(Block& block)
    {
        bool changed = false;

        if (block._keys.empty())
        {
            changed = AnyBit(_keysWork.data(), _keyWords);
        }
        else
        {
            changed = (block._keys != _keysWork);
        }

        size_t numFacts = 0;
        size_t numFactWords = 0;

        for (const uint32_t local : _active)
        {
            if (TestBit(_followed.data(), local) && AnyBit(&_known[_regWordOffset[local]], _regWords[local]))
            {
                numFacts++;
                numFactWords += 2 * _regWords[local];
            }
        }

        if (!changed)
        {
            changed = (numFacts != block._factRegs.size());
        }

        if (!changed)
        {
            // As many registers with a known bit as before: they are the same registers
            // with the same bits exactly when each stored one matches
            size_t pos = 0;

            for (const uint32_t local : block._factRegs)
            {
                const size_t numWords = _regWords[local];

                const BitWord* const known = &_known[_regWordOffset[local]];
                const BitWord* const value = &_value[_regWordOffset[local]];

                if (!std::equal(known, known + numWords, &block._factWords[pos]) ||
                    !std::equal(value, value + numWords, &block._factWords[pos + numWords]))
                {
                    changed = true;
                    break;
                }

                pos += 2 * numWords;
            }
        }

        if (changed)
        {
            block._keys = _keysWork;

            block._factRegs.clear();
            block._factWords.clear();

            block._factRegs.reserve(numFacts);
            block._factWords.reserve(numFactWords);

            for (const uint32_t local : _active)
            {
                const size_t numWords = _regWords[local];

                const BitWord* const known = &_known[_regWordOffset[local]];
                const BitWord* const value = &_value[_regWordOffset[local]];

                if (TestBit(_followed.data(), local) && AnyBit(known, numWords))
                {
                    block._factRegs.push_back(local);

                    block._factWords.insert(block._factWords.end(), known, known + numWords);
                    block._factWords.insert(block._factWords.end(), value, value + numWords);
                }
            }
        }

        return changed;
    }

    // 0: not known, 1: known to be 0, 2: known to be 1
    unsigned LookupBit(const uint32_t local, const size_t bitIndex) const
    {
        if ((local == c_none) || (bitIndex >= _regWidth[local]))
        {
            return 0;
        }

        const size_t offset = _regWordOffset[local];

        if (!TestBit(&_known[offset], bitIndex))
        {
            return 0;
        }

        return TestBit(&_value[offset], bitIndex) ? 2 : 1;
    }

    Lut AllocateScratchLut(const size_t numDstBits)
    {
        if (_lutScratchUsed == _lutScratch.size())
        {
            _lutScratch.emplace_back();
        }

        std::vector<LutEntry>& lutEntries = _lutScratch[_lutScratchUsed];

        _lutScratchUsed++;

        lutEntries.resize(numDstBits);

        return InitializeLut(lutEntries);
    }

    void SetConstantBit(const size_t bitIndex, const bool value)
    {
        SetBit(_constantKnown.data(), bitIndex);

        if (value)
        {
            SetBit(_constantValue.data(), bitIndex);
        }
    }

    // The reference's evalAdd
    void EvalAdd(const Operation& inputOp)
    {
        assert(Opcode::BinaryOp == inputOp._opcode);
        assert(ParseTreeBinaryOpTypeAdd == inputOp._flags._binaryOpType);

        assert(2 == inputOp._src.size());
        assert(1 == inputOp._dst.size());

        const size_t dstWidth = inputOp._dst[0].Width(_program);

        // For each source operand
        // Determine the maximum index of a bit that could be non-zero
        std::array<size_t, 2> maxNonZeroSrcBit = {};

        for (size_t srcOpIndex = 0; srcOpIndex < 2; srcOpIndex++)
        {
            size_t& result = maxNonZeroSrcBit[srcOpIndex];

            const bool signExtend = inputOp.ShouldSignExtend(srcOpIndex);

            const SourceOperand& srcOp = inputOp._src[srcOpIndex];

            if (SourceOperandType::Literal == srcOp.Type())
            {
                const Literal& literal = srcOp.GetLiteral();

                const mp_int resizedLiteral = Resize(literal, signExtend, dstWidth);

                result = (resizedLiteral == 0) ? 0 : msb(resizedLiteral);
            }
            else
            {
                assert(SourceOperandType::Register == srcOp.Type());

                const uint32_t local = _numbering.Find(srcOp.GetAccessedRegister()._registerIndex);

                const size_t registerWidth = srcOp.Width(_program);

                assert(dstWidth > 0);

                // Check to see if the MSB of the source is known
                const unsigned srcMsbKnownValue = LookupBit(local, registerWidth - 1);

                for (size_t bitIndexPlusOne = dstWidth; bitIndexPlusOne > 0; bitIndexPlusOne--)
                {
                    const size_t bitIndex = bitIndexPlusOne - 1;

                    if (bitIndex < registerWidth)
                    {
                        // Check if this bit has a known value
                        if (LookupBit(local, bitIndex) != 1)
                        {
                            // A known constant non-zero bit,
                            // or an unknown non-constant bit that could be non-zero at runtime
                            result = bitIndex;
                            break;
                        }

                        // Found a known zero bit
                        // Continue searching
                    }
                    else
                    {
                        if (signExtend)
                        {
                            if (srcMsbKnownValue != 1)
                            {
                                // Sign-extending a non-zero MSB, or an unknown one
                                result = bitIndex;
                                break;
                            }

                            // Sign-extending a zero MSB
                        }
                        else
                        {
                            // Zero-extend, this bit is known to be zero
                        }
                    }
                }
            }
        }

        // Record which destination bits are zero
        // +1 here because the carry can result in 1 more bit being set in the sum
        // +1 again because the first zero bit is one beyond that
        const size_t firstZeroDstBit = std::max(maxNonZeroSrcBit[0], maxNonZeroSrcBit[1]) + 2;

        for (size_t i = firstZeroDstBit; i < dstWidth; i++)
        {
            SetConstantBit(i, false);
        }
    }

    // PlanEntry for the luts of an operation that LowerToLut left as (or found as) a lut
    void AppendPlanEntries(const Operation& lutOp, std::vector<PlanEntry>& result)
    {
        // The numbers of the register sources
        _srcLocal.resize(lutOp._src.size());

        for (size_t i = 0; i < lutOp._src.size(); i++)
        {
            const SourceOperand& srcOp = lutOp._src[i];

            _srcLocal[i] = (SourceOperandType::Register == srcOp.Type())
                               ? _numbering.Find(srcOp.GetAccessedRegister()._registerIndex)
                               : c_none;
        }

        const Lut& lut = lutOp._flags._lut;

        for (size_t dstBitIndex = 0; dstBitIndex < lut._numDestinationBits; dstBitIndex++)
        {
            const LutEntry& lutEntry = lut._lutEntries[dstBitIndex];

            assert(lutEntry._numSources <= c_maxLutSources);

            PlanEntry planEntry = {};

            planEntry._table = lutEntry._table;
            planEntry._numSources = static_cast<uint8_t>(lutEntry._numSources);

            for (size_t sourceIndex = 0; sourceIndex < lutEntry._numSources; sourceIndex++)
            {
                const size_t sourceOperandIndex = lutEntry._sourceIndices[sourceIndex];

                if (SourceOperandType::Register == lutOp._src[sourceOperandIndex].Type())
                {
                    planEntry._srcLocal[sourceIndex] = _srcLocal[sourceOperandIndex];
                }
                else
                {
                    planEntry._srcLocal[sourceIndex] = c_none;
                    planEntry._nonRegisterSources |= static_cast<uint8_t>(1u << sourceIndex);
                }

                // No register is this wide: a bit index that does not fit is of no register's bit
                planEntry._srcBit[sourceIndex] = static_cast<uint32_t>(
                    std::min<size_t>(lutEntry._sourceBit[sourceIndex], std::numeric_limits<uint32_t>::max()));
            }

            result.push_back(planEntry);
        }
    }

    // The reference's evaluateLut, up to the lut: lowers a copy of the operation.
    // True if it lowers; _tempOp is then the lut.
    bool LowerCopy(const Operation& inputOp)
    {
        // LowerToLut reads the opcode, the flags, the sign extension mask and the operands,
        // and nothing else of the operation
        _tempOp._opcode = inputOp._opcode;
        _tempOp._flags = inputOp._flags;
        _tempOp._signExtendSourceMask = inputOp._signExtendSourceMask;
        _tempOp._src = inputOp._src;
        _tempOp._dst = inputOp._dst;

        _lutScratchUsed = 0;

        // DeepCopy keeps the original LUTs out of _tempOp
        if (LowerToLut(_program, _tempOp, _allocateScratchLut, LowerToLutBehavior::DeepCopy))
        {
            assert(Opcode::Lut == _tempOp._opcode);
            assert(1 == _tempOp._dst.size());

            assert(_tempOp._flags._lut._numDestinationBits == _tempOp._dst[0].Width(_program));

            return true;
        }

        return false;
    }

    void BuildPlans(Block& block)
    {
        if (!block._hasPlans)
        {
            block._hasPlans = true;

            ForEachOperationForward(
                *block._bb,
                [&](Operation& op)
                {
                    block._plans.emplace_back();

                    BuildPlan(op, block._plans.back());
                },
                _enumerationMode);
        }
    }

    void BuildPlan(Operation& inputOp, OpPlan& plan)
    {
        plan._operation = &inputOp;

        // The destinations to forget
        bool hasFifoDst = false;

        plan._firstDst = _planDstLocals.size();

        for (const DestinationOperand& dstOp : inputOp._dst)
        {
            if (DestinationOperandType::Register == dstOp.Type())
            {
                const size_t registerIndex = dstOp.GetAccessedRegister()._registerIndex;

                if (IsLocalRegisterType(_program._registerTable[registerIndex]._type))
                {
                    // Prepare numbered every local register that is written
                    _planDstLocals.push_back(_numbering.Find(registerIndex));

                    plan._numDst++;
                }
            }
            else
            {
                assert(DestinationOperandType::Fifo == dstOp.Type());
                hasFifoDst = true;
            }
        }

        // Only consider operations that act on local registers
        if (!OperationUsesOnlyLocalReg(_program, inputOp))
        {
            return;
        }

        // Optimization assumes all destinations are registers
        if (hasFifoDst)
        {
            return;
        }

        // Only analyze/transform operations that can be converted to Opcode::Lut
        // and additions
        const bool isAdd =
            (Opcode::BinaryOp == inputOp._opcode) && (ParseTreeBinaryOpTypeAdd == inputOp._flags._binaryOpType);

        if (!CanOpcodeBeLoweredToLut(inputOp._opcode) && !isAdd)
        {
            return;
        }

        plan._isLutOpcode = (Opcode::Lut == inputOp._opcode);

        if (LowerCopy(inputOp))
        {
            const size_t numEntries = _tempOp._flags._lut._numDestinationBits;

            if ((_planEntries.size() + numEntries) <= c_maxPlanEntries)
            {
                plan._kind = PlanKind::Lut;
                plan._firstEntry = _planEntries.size();
                plan._numEntries = numEntries;

                AppendPlanEntries(_tempOp, _planEntries);

                plan._hasConstantBits =
                    std::any_of(_planEntries.begin() + plan._firstEntry, _planEntries.end(), [](const PlanEntry& entry)
                                { return IsConstantZero(entry) || IsConstantOne(entry); });

                plan._firstSrc = _planSrcLocals.size();

                std::copy_if(_srcLocal.begin(), _srcLocal.end(), std::back_inserter(_planSrcLocals),
                             [](const uint32_t local) { return local != c_none; });

                plan._numSrc = _planSrcLocals.size() - plan._firstSrc;
            }
            else
            {
                plan._kind = PlanKind::LutUncached;
            }
        }
        else
        {
            plan._kind = isAdd ? PlanKind::Add : PlanKind::None;
        }

        // LowerToLut has checked it
        assert(1 == inputOp._dst.size());

        plan._dstLocal = _numbering.Find(inputOp._dst[0].GetAccessedRegister()._registerIndex);
        plan._dstWidth = inputOp._dst[0].Width(_program);
    }

    // LutEntry::IsConstantZero and LutEntry::IsConstantOne
    static bool IsConstantZero(const PlanEntry& entry) { return entry._table == 0; }

    static bool IsConstantOne(const PlanEntry& entry)
    {
        return ((0 == entry._numSources) && (entry._table == 1)) || ((1 == entry._numSources) && (entry._table == 3));
    }

    // The reference's evaluateLut, from the lut on: which destination bits are constant
    // given the known bits of the sources, and (if asked) which known bits say so
    void EvaluateEntries(const PlanEntry* const entries, const size_t numEntries, const bool recordOptimizations)
    {
        for (size_t dstBitIndex = 0; dstBitIndex < numEntries; dstBitIndex++)
        {
            const PlanEntry& entry = entries[dstBitIndex];

            const size_t numSources = entry._numSources;

            // Bit i of knownMask: source i is known, and is bit i of knownValues
            unsigned knownMask = 0;
            unsigned knownValues = 0;

            for (size_t sourceIndex = 0; sourceIndex < numSources; sourceIndex++)
            {
                const unsigned knownValue = LookupBit(entry._srcLocal[sourceIndex], entry._srcBit[sourceIndex]);

                if (knownValue != 0)
                {
                    knownMask |= (1u << sourceIndex);

                    if (knownValue == 2)
                    {
                        knownValues |= (1u << sourceIndex);
                    }
                }
            }

            if (knownMask != 0)
            {
                if (recordOptimizations)
                {
                    _optimizations.push_back(Optimization{dstBitIndex, knownMask, knownValues});
                }

                // What SetConstantLutSources would leave of the lut, and what IsConstantZero
                // and IsConstantOne would say of it.

                // SetConstantLutSources: a source that is not known is a register operand
                assert(0 == (entry._nonRegisterSources & ~knownMask));

                // The rows of the table that the known sources select
                uint64_t rows = (numSources == c_maxLutSources) ? std::numeric_limits<uint64_t>::max()
                                                                : ((1ull << (1ull << numSources)) - 1);

                for (size_t sourceIndex = 0; sourceIndex < numSources; sourceIndex++)
                {
                    if (0 != (knownMask & (1u << sourceIndex)))
                    {
                        rows &= (0 != (knownValues & (1u << sourceIndex))) ? c_sourceIsOne[sourceIndex]
                                                                          : ~c_sourceIsOne[sourceIndex];
                    }
                }

                const uint64_t selected = entry._table & rows;

                const size_t numRemainingSources = numSources - static_cast<size_t>(llvm::popcount(knownMask));

                if (selected == 0)
                {
                    // The new table is 0
                    SetConstantBit(dstBitIndex, false);
                }
                else if ((numRemainingSources == 0) || ((numRemainingSources == 1) && (selected == rows)))
                {
                    // No source left and a table of 1, or one source left and a table of 3
                    SetConstantBit(dstBitIndex, true);
                }
            }
            else
            {
                if (IsConstantZero(entry))
                {
                    SetConstantBit(dstBitIndex, false);
                }
                else if (IsConstantOne(entry))
                {
                    SetConstantBit(dstBitIndex, true);
                }
            }
        }
    }

    // The reference's operationCb
    void ProcessOperation(const OpPlan& plan, const bool isFinalPass, const bool allowNewLuts)
    {
        // Record that nothing is known about all destination registers
        for (size_t i = 0; i < plan._numDst; i++)
        {
            const uint32_t local = _planDstLocals[plan._firstDst + i];

            SetBit(_keysWork.data(), local);

            ZeroFact(local);
        }

        if (PlanKind::Skip == plan._kind)
        {
            return;
        }

        // Most operations read nothing that is known, and then have no constant bit: there is nothing more to do,
        // but to look at a table that may have been rewritten, or to store the result
        if ((PlanKind::Lut == plan._kind) && !plan._hasConstantBits &&
            !(isFinalPass && (plan._isLutOpcode || _constantBitMap)))
        {
            const auto firstSrc = _planSrcLocals.begin() + plan._firstSrc;

            if (std::none_of(firstSrc, firstSrc + plan._numSrc,
                             [&](const uint32_t local) { return _inActive[local] != 0; }))
            {
                return;
            }
        }

        // The operation is read in the final pass, and by the kinds of plans that do not hold all of it
        Operation& inputOp = *plan._operation;

        // Determine which destination bits are constant.
        // They are collected apart from the working map, because the destination can be a source.
        _optimizations.clear();

        const size_t dstWidth = plan._dstWidth;

        const size_t numDstWords = (dstWidth + 63) / 64;

        _constantKnown.assign(numDstWords, 0);
        _constantValue.assign(numDstWords, 0);

        const bool recordOptimizations = isFinalPass && allowNewLuts;

        switch (plan._kind)
        {
        case PlanKind::Lut:
            if (isFinalPass && plan._isLutOpcode)
            {
                // The table as it is now
                const bool lowered = LowerCopy(inputOp);
                assert(lowered);

                _scratchPlanEntries.clear();
                AppendPlanEntries(_tempOp, _scratchPlanEntries);

                EvaluateEntries(_scratchPlanEntries.data(), _scratchPlanEntries.size(), recordOptimizations);
            }
            else
            {
                EvaluateEntries(_planEntries.data() + plan._firstEntry, plan._numEntries, recordOptimizations);
            }
            break;

        case PlanKind::LutUncached:
        {
            const bool lowered = LowerCopy(inputOp);
            assert(lowered);

            _scratchPlanEntries.clear();
            AppendPlanEntries(_tempOp, _scratchPlanEntries);

            EvaluateEntries(_scratchPlanEntries.data(), _scratchPlanEntries.size(), recordOptimizations);
        }
        break;

        case PlanKind::Add:
            EvalAdd(inputOp);
            break;

        default:
            assert(PlanKind::None == plan._kind);
            break;
        }

        // Update the working map
        const uint32_t dstLocal = plan._dstLocal;

        if (AnyBit(_constantKnown.data(), numDstWords))
        {
            std::copy(_constantKnown.begin(), _constantKnown.end(), _known.begin() + _regWordOffset[dstLocal]);
            std::copy(_constantValue.begin(), _constantValue.end(), _value.begin() + _regWordOffset[dstLocal]);

            Activate(dstLocal);
        }

        if (isFinalPass && _constantBitMap)
        {
            // Store information about constant output values
            std::map<size_t, bool> constantBits;

            for (size_t i = 0; i < dstWidth; i++)
            {
                if (TestBit(_constantKnown.data(), i))
                {
                    constantBits.emplace_hint(constantBits.end(), i, TestBit(_constantValue.data(), i));
                }
            }

            SafeInsert(*_constantBitMap, _numbering.RegisterIndex(dstLocal), constantBits);
        }

        // If some sources are known to be constant
        // then convert the operation to a lut and
        // bake that information in
        if (isFinalPass && allowNewLuts && !_optimizations.empty())
        {
            // IR modifications only occur after data flow analysis has converged
            // Convert to LUT (permanently)
            const bool lowerResult = LowerToLut(_program, inputOp, AllocateLut);
            assert(lowerResult);

            for (const Optimization& optimization : _optimizations)
            {
                assert(optimization._dstBitIndex < inputOp._flags._lut._numDestinationBits);
                LutEntry& le = inputOp._flags._lut._lutEntries[optimization._dstBitIndex];

                LutLiteralValueTable lutLiteralValueTable;

                for (size_t sourceIndex = 0; sourceIndex < c_maxLutSources; sourceIndex++)
                {
                    if (0 != (optimization._knownMask & (1u << sourceIndex)))
                    {
                        lutLiteralValueTable[sourceIndex] =
                            (0 != (optimization._knownValues & (1u << sourceIndex))) ? 1ull : 0ul;
                    }
                }

                SetConstantLutSources(inputOp, le, lutLiteralValueTable);
            }

            _didChangeIR = true;
        }
    }

    Program& _program;
    ControlFlowGraph& _cfg;
    Function& _function;
    ConstantBitMap* const _constantBitMap;
    const OperationEnumerationMode _enumerationMode;

    bool _supported;
    bool _didChangeIR;

    std::vector<Block> _blocks;
    std::map<BasicBlock*, size_t> _blockIndex;
    std::vector<Edge> _edges;

    LocalRegisterNumbering _numbering;

    // Per numbered register: its width in bits and in words, and where its masks start in _known and _value
    std::vector<size_t> _regWidth;
    std::vector<size_t> _regWords;
    std::vector<size_t> _regWordOffset;

    // Words in a set of numbered registers
    size_t _keyWords;

    // Numbered registers that are not local (only renaming reaches them)
    std::vector<BitWord> _nonLocalMask;
    bool _anyNonLocal;

    // The working map: the registers with an entry ...
    std::vector<BitWord> _keysWork;
    std::vector<BitWord> _keysTmp;

    // ... the known bits of every numbered register and their values (a value bit is set only if known) ...
    std::vector<BitWord> _known;
    std::vector<BitWord> _value;

    // ... and the registers that may have a known bit
    std::vector<uint32_t> _active;
    std::vector<uint8_t> _inActive;

    // For joins: the last join that had a known bit of the register
    std::vector<uint32_t> _stamp;
    uint32_t _stampCounter;

    // The registers whose known bits are stored for a block. For the others only the blocks that write them need them
    std::vector<BitWord> _followed;

    // Kept small enough that a function of any size costs a bounded amount of memory here;
    // operations past it are lowered at each evaluation, as all were before
    static const size_t c_maxPlanEntries = 1ull << 20;

    std::vector<PlanEntry> _planEntries;
    std::vector<uint32_t> _planDstLocals;
    std::vector<uint32_t> _planSrcLocals;

    // Per operation
    Operation _tempOp;
    std::vector<std::vector<LutEntry>> _lutScratch;
    size_t _lutScratchUsed;
    const AllocateLutFn _allocateScratchLut;
    std::vector<uint32_t> _srcLocal;
    std::vector<PlanEntry> _scratchPlanEntries;

    // The known source bits that make a destination bit's lut smaller
    struct Optimization
    {
        size_t _dstBitIndex;

        // Bit i of _knownMask: source i of the lut is known, and is bit i of _knownValues
        unsigned _knownMask;
        unsigned _knownValues;
    };

    std::vector<Optimization> _optimizations;
    std::vector<BitWord> _constantKnown;
    std::vector<BitWord> _constantValue;
};

// KG_BACKEND_BCP, for comparing this file's two implementations of BitConstantPropagation:
// "reference" runs upstream's; "check" runs both analyses and fails if any block's map differs;
// "coverage" is check, and names on stderr each function the solver leaves to upstream's.
enum class BitConstantPropagationMode
{
    Default,
    Reference,
    Check,
    Coverage
};

BitConstantPropagationMode GetBitConstantPropagationMode()
{
    static const BitConstantPropagationMode mode = []()
    {
        const char* const value = std::getenv("KG_BACKEND_BCP");

        if (value && (0 == strcmp(value, "reference")))
        {
            return BitConstantPropagationMode::Reference;
        }

        if (value && (0 == strcmp(value, "check")))
        {
            return BitConstantPropagationMode::Check;
        }

        if (value && (0 == strcmp(value, "coverage")))
        {
            return BitConstantPropagationMode::Coverage;
        }

        return BitConstantPropagationMode::Default;
    }();

    return mode;
}
} // namespace

// Bit-level constant propagation for lut operations
bool BitConstantPropagation(Program& program, ControlFlowGraph& controlFlowGraph, Function& function,
                            ConstantBitMap* const constantBitMap, ChangedBlocks* const changedBlocks)
{
    const BitConstantPropagationMode mode = GetBitConstantPropagationMode();

    if (BitConstantPropagationMode::Reference != mode)
    {
        BitConstantSolver solver(program, controlFlowGraph, function, constantBitMap);

        if (solver.Supported())
        {
            solver.Solve();

            if (BitConstantPropagationMode::Default != mode)
            {
                BitConstantPropagationReference(
                    program, controlFlowGraph, function, nullptr, nullptr, false,
                    [&](DataFlowAnalysis<std::map<size_t, bool>>& dfa)
                    {
                        for (BasicBlock& bb : function._basicBlocks)
                        {
                            std::map<size_t, std::map<size_t, bool>> expected = dfa.GetRegisterMap(&bb);

                            for (auto& p : expected)
                            {
                                if (!solver.IsFollowed(p.first))
                                {
                                    p.second.clear();
                                }
                            }

                            if (expected != solver.GetRegisterMap(&bb))
                            {
                                throw std::runtime_error("KG_BACKEND_BCP=check: BitConstantPropagation's analysis "
                                                         "differs from the reference's in function " +
                                                         function._name);
                            }
                        }
                    });
            }

            return solver.Apply(changedBlocks);
        }

        if (BitConstantPropagationMode::Coverage == mode)
        {
            std::cerr << "KG_BACKEND_BCP=coverage: function " << function._name
                      << " is left to the reference implementation\n";
        }
    }

    return BitConstantPropagationReference(program, controlFlowGraph, function, constantBitMap, changedBlocks, true,
                                           [](DataFlowAnalysis<std::map<size_t, bool>>&) {});
}

// input:
// x = lut(y, z)
// w = lut(x)
//
// output:
// x = lut(y, z)
// w = lut(y, z)
bool PackLuts(Program& program, BasicBlock& basicBlock, const size_t phaseIndex)
{
    // During the initial optimization phase, no luts are added to the IR
    // this enables one set of optimizations to converge without luts
    // Once all optimization opportunities without luts are found, then
    // additional phases add luts to the IR
    if (phaseIndex < static_cast<size_t>(OptimizationPhase::PackLuts1))
    {
        return false;
    }

    // Non-FPGA devices do not support lookup tables
    // Do not attempt to decompose higher level operations into LUTs for later merging
    if (!GetCodeGenDeviceConfig()._supportsLuts)
    {
        return false;
    }

    // During the first lut phase, only pack up to 4 inputs into 1 lut
    // During the second lut phase, allow packing up to 6 inputs
    // This is targeted at FPGAS where 1 resource can implement 2 small luts, or 1 large lut
    // In the first phase, only small luts are generated (2 luts per FPGA resource)
    // In the second phase, small luts are merged into large luts.  The merging proccess
    // is break-even in the worst case, because 2 small luts (1 resource) are replaced with 1 large lut (1 resource)
    // In the best case, the merging finds allows additional optimization opportunities
    const size_t maxLutSources = (phaseIndex == static_cast<size_t>(OptimizationPhase::PackLuts1))
                                     ? GetCodeGenDeviceConfig()._smallLutSize
                                     : c_maxLutSources;

    bool didChangeIR = false;

    // This algorithm relies on the fact that the LUT opcode is marked that it can be lower to a LUT
    assert(CanOpcodeBeLoweredToLut(Opcode::Lut));

    // Maps register index to operation that wrote to that register (the operation must be one that can be lowered
    // to a LUT) and a token that identifies WAW hazards
    LocalDefUseTracker lutWriteMap(program);

    // Maps register index to the number of uses of that register, before this pass changes the basic block.
    // Kept between calls, because it has the size of the register table
    static thread_local RegisterMap<uint32_t> useCounts;

    useCounts.Begin(program._registerTable.size());

    for (const Operation& op : basicBlock._operations)
    {
        for (const SourceOperand& srcOp : op._src)
        {
            if (SourceOperandType::Register == srcOp.Type())
            {
                useCounts.Get(srcOp.GetAccessedRegister()._registerIndex)++;
            }
        }
    }

    for (Operation& op : basicBlock._operations)
    {
        // Update def-use tracker
        lutWriteMap.HandleOperation(op, CanOpcodeBeLoweredToLut(op._opcode));

        if (CanOpcodeBeLoweredToLut(op._opcode))
        {
            // The do/while loop runs multiple times
            // in case multiple sources can be merged in
            bool makingProgress = false;

            std::vector<const Operation*> prevOperations;

            do
            {
                makingProgress = false;

                // See if any sources were written by lut operations
                for (size_t srcOpIdx = 0; srcOpIdx < op._src.size(); ++srcOpIdx)
                {
                    const SourceOperand& srcOp = op._src[srcOpIdx];

                    if (SourceOperandType::Register == srcOp.Type())
                    {
                        const size_t srcReg = srcOp.GetAccessedRegister()._registerIndex;

                        const Operation* const prevOperation = lutWriteMap.GetDef(srcReg);

                        // Count the number of reads of the sources
                        // This affects merging (to avoid duplicating logic in multiple consumers)
                        const size_t numReads = useCounts.Get(srcReg);
                        assert(numReads > 0);

                        // There are multiple consumers of the output of the previous operation then don't merge
                        // Merging with multiple consumers would cause the producer logic to be duplicated at each
                        // consumer
                        if ((prevOperation != nullptr) && (numReads == 1))
                        {
                            // This optimization should only apply to locals, not globals
                            assert(IsLocalRegisterType(program._registerTable[srcReg]._type));

                            // Operations should only be placed in the def-use tracker
                            // if they can be lowered to a LUT operation
                            assert(CanOpcodeBeLoweredToLut(prevOperation->_opcode));

                            // Renaming ensures that none of the sources of prevOperation have been overwritten
                            assert(OperationUsesOnlyLocalSrcReg(program, *prevOperation));

                            // Only process each unique previous operation once - to avoid processing the same
                            // prev/curr pair over and over
                            if ((prevOperations.end() ==
                                 std::find(prevOperations.begin(), prevOperations.end(), prevOperation)) &&
                                CombineLuts(program, op, *prevOperation, srcOpIdx, maxLutSources))
                            {
                                // If CombineLuts succeeded, then op._src was changed
                                // so the for loop is now invalid
                                makingProgress = true;

                                didChangeIR = true;

                                prevOperations.push_back(prevOperation);

                                break;
                            }
                        }
                    }
                }
            } while (makingProgress);
        }
    }

    return didChangeIR;
}
