#pragma once

#include <cstdint>

// =============================================================================
// JitOps.h -- the operations a template of the baseline translator (Jit.h) is made of, named
// independently of the machine. X64Emitter.h and A64Emitter.h each encode all of them.
//
// Both encoders offer the same registers, named by their ROLE in generated code:
//   State   the JitState*              Window  the register window
//   Frames  the return-stack cursor    Depth   the number of frames on it
//   Tag     the Int tag                A, B    scratch
// and the same floating-point registers: F0 and F1 are scratch, Undef holds Undefined in both
// halves, Zero holds 0.0.
//
// FLAGS. Only a comparison (Alu::Cmp, cmp_*, fcmp*, test_byte_mem) sets flags that jcc and
// setcc_a may read. A branch on whether a computed value is zero is jump_if_zero /
// jump_if_not_zero, directly behind the instruction that computed it.
// =============================================================================
namespace vm_jit {

enum class Alu   : uint8_t { Add, Or, And, Sub, Xor, Cmp };
enum class Shift : uint8_t { Ror, Shl, Shr, Sar };
enum class FpOp  : uint8_t { Sqrt, Add, Mul, Sub, Div };
// B, BE, A and AE order unsigned integers, and doubles once P (unordered) has been ruled out.
enum class Cond  : uint8_t { B, AE, E, NE, BE, A, P, L, GE, LE };

} // namespace vm_jit
