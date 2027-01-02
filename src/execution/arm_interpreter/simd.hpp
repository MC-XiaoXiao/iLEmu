/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "arm/instruction.hpp"
#include "execution/arm_state.hpp"

namespace ilemu::execution {
void integer_vector(CpuThreadState&, const arm::VectorIntegerOperands&);
void floating_vector(CpuThreadState&, const arm::VectorFloatingArithmeticOperands&);
void duplicate_vector(CpuThreadState&, const arm::VectorDuplicateOperands&);
void immediate_vector(CpuThreadState&, const arm::VectorImmediateOperands&);
void bitwise_vector(CpuThreadState&, const arm::VectorBitwiseOperands&);
void extract_vector(CpuThreadState&, const arm::VectorExtractOperands&);
void reverse_vector(CpuThreadState&, const arm::VectorReverseOperands&);
void shift_vector(CpuThreadState&, const arm::VectorShiftImmediateOperands&);
void convert_vector(CpuThreadState&, const arm::VectorFloatingConversionOperands&);
void move_core_vector(CpuThreadState&, const arm::VectorCoreMoveOperands&);
}
