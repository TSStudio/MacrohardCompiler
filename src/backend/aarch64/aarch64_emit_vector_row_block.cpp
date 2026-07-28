#include "aarch64_emitter_internal.h"

#include <array>

namespace mc::aarch64_detail {

void FunctionEmitter::emitVectorPartitionedRowBlock(
    const MachineInstruction& instruction) {
  moveRegister("x9", readOperand(instruction.operands.at(0), 0),
               MachineValueClass::Gpr64);
  moveRegister("x10", readOperand(instruction.operands.at(1), 1),
               MachineValueClass::Gpr64);
  moveRegister("w11", readOperand(instruction.operands.at(2), 2),
               MachineValueClass::Gpr32);
  moveRegister("w12", readOperand(instruction.operands.at(3), 3),
               MachineValueClass::Gpr32);
  // Stage the remaining operands before assigning w8/w13 because both are
  // allocatable and may still hold a later source operand.
  moveRegister("w15", readOperand(instruction.operands.at(4), 4),
               MachineValueClass::Gpr32);
  moveRegister("w14", readOperand(instruction.operands.at(5), 5),
               MachineValueClass::Gpr32);
  moveRegister("w8", readOperand(instruction.operands.at(6), 8),
               MachineValueClass::Gpr32);
  moveRegister("w13", "w15", MachineValueClass::Gpr32);

  const std::string done = localLabel("partition_row_block_done");
  const std::string outer = localLabel("partition_row_block_outer");
  const std::string tile16Check =
      localLabel("partition_row_block_tile16_check");
  const std::string tile4Check =
      localLabel("partition_row_block_tile4_check");
  const std::string tile4 = localLabel("partition_row_block_tile4");
  const std::string outerNext =
      localLabel("partition_row_block_outer_next");

  // Four output rows use caller-saved vectors only. v8-v15 are deliberately
  // avoided because AAPCS64 requires preserving their low halves.
  constexpr std::array<std::array<int, 4>, 4> accumulators = {{
      {{0, 1, 2, 3}},
      {{4, 5, 6, 7}},
      {{16, 17, 18, 19}},
      {{20, 21, 22, 23}},
  }};
  constexpr std::array<int, 4> sources = {{24, 25, 26, 27}};
  constexpr std::array<int, 4> coefficients = {{28, 29, 30, 31}};

  // Emit one column tile. Base dot products remain entirely in vector
  // registers across the complete k reduction. The same registers are then
  // converted in-place to row deltas as each row is published.
  auto emitTile = [&](int vectors, const std::string& kLoop) {
    const int tileBytes = vectors * 16;
    for (const auto& row : accumulators) {
      for (int lane = 0; lane < vectors; ++lane) {
        out_ << "  movi v" << row[lane] << ".4s, #0\n";
      }
    }

    out_ << "  add x0, x9, x3\n";
    out_ << "  mov x4, x10\n";
    out_ << "  add x5, x4, x15\n";
    out_ << "  add x6, x5, x15\n";
    out_ << "  add x7, x6, x15\n";
    out_ << "  mov w16, wzr\n";
    out_ << kLoop << ":\n";
    for (int row = 0; row < 4; ++row) {
      out_ << "  ld1 {v" << coefficients[row] << ".s}[0], [x"
           << 4 + row << "], #4\n";
      if (row < vectors) {
        out_ << "  ldr q" << sources[row] << ", [x0";
        if (row != 0) out_ << ", #" << row * 16;
        out_ << "]\n";
      }
    }
    out_ << "  add x0, x0, x14\n";
    for (int row = 0; row < 4; ++row) {
      for (int lane = 0; lane < vectors; ++lane) {
        out_ << "  mla v" << accumulators[row][lane] << ".4s, v"
             << sources[lane] << ".4s, v" << coefficients[row]
             << ".s[0]\n";
      }
    }
    out_ << "  add w16, w16, #1\n";
    out_ << "  cmp w16, w12\n";
    out_ << "  b.lt " << kLoop << '\n';

    // x8 keeps the next tile offset while x0-x3 become output-row pointers.
    out_ << "  add x8, x3, #" << tileBytes << '\n';
    out_ << "  smaddl x0, w17, w14, x9\n";
    out_ << "  add x0, x0, x3\n";
    out_ << "  add x1, x0, x14\n";
    out_ << "  add x2, x1, x14\n";
    out_ << "  add x3, x2, x14\n";
    out_ << "  add x4, x10, w17, sxtw #2\n";
    out_ << "  add x5, x4, x15\n";
    out_ << "  add x6, x5, x15\n";
    out_ << "  add x7, x6, x15\n";

    auto publishDelta = [&](int row) {
      for (int lane = 0; lane < vectors; ++lane) {
        const int offset = lane * 16;
        out_ << "  ldr q24, [x" << row;
        if (offset != 0) out_ << ", #" << offset;
        out_ << "]\n";
        out_ << "  str q" << accumulators[row][lane] << ", [x" << row;
        if (offset != 0) out_ << ", #" << offset;
        out_ << "]\n";
        out_ << "  sub v" << accumulators[row][lane] << ".4s, v"
             << accumulators[row][lane] << ".4s, v24.4s\n";
      }
    };

    auto applyCorrection = [&](int row, int previous) {
      out_ << "  ldr w4, [x" << 4 + row;
      if (previous != 0) out_ << ", #" << previous * 4;
      out_ << "]\n";
      out_ << "  dup v28.4s, w4\n";
      for (int lane = 0; lane < vectors; ++lane) {
        out_ << "  mla v" << accumulators[row][lane] << ".4s, v"
             << accumulators[previous][lane] << ".4s, v28.4s\n";
      }
    };

    publishDelta(0);
    applyCorrection(1, 0);
    publishDelta(1);
    applyCorrection(2, 0);
    applyCorrection(2, 1);
    publishDelta(2);
    applyCorrection(3, 0);
    applyCorrection(3, 1);
    applyCorrection(3, 2);
    for (int lane = 0; lane < vectors; ++lane) {
      const int offset = lane * 16;
      out_ << "  str q" << accumulators[3][lane] << ", [x3";
      if (offset != 0) out_ << ", #" << offset;
      out_ << "]\n";
    }
    out_ << "  mov x3, x8\n";
  };

  out_ << "  mov w17, wzr\n";
  out_ << "  cmp w11, #4\n";
  out_ << "  b.lt " << done << '\n';
  out_ << "  cmp w12, #0\n";
  out_ << "  b.le " << done << '\n';
  out_ << "  cmp w13, #0\n";
  out_ << "  b.le " << done << '\n';
  // Every thread chunk must contain whole 128-bit vectors. If the static
  // partition is uneven, returning zero selects the preserved scalar loop.
  out_ << "  tst w13, #3\n";
  out_ << "  b.ne " << done << '\n';
  out_ << "  sxtw x14, w14\n";
  out_ << "  lsl x14, x14, #2\n";
  out_ << "  sxtw x15, w8\n";
  out_ << "  lsl x15, x15, #2\n";
  out_ << "  sxtw x13, w13\n";
  out_ << "  lsl x13, x13, #2\n";

  out_ << outer << ":\n";
  out_ << "  mov x3, xzr\n";
  out_ << tile16Check << ":\n";
  out_ << "  add x8, x3, #64\n";
  out_ << "  cmp x8, x13\n";
  out_ << "  b.gt " << tile4Check << '\n';
  emitTile(4, localLabel("partition_row_block_k_tile16"));
  out_ << "  b " << tile16Check << '\n';

  out_ << tile4Check << ":\n";
  out_ << "  cmp x3, x13\n";
  out_ << "  b.ge " << outerNext << '\n';
  out_ << tile4 << ":\n";
  emitTile(1, localLabel("partition_row_block_k_tile4"));
  out_ << "  cmp x3, x13\n";
  out_ << "  b.lt " << tile4 << '\n';

  out_ << outerNext << ":\n";
  out_ << "  add w17, w17, #4\n";
  out_ << "  add x10, x10, x15, lsl #2\n";
  out_ << "  cmp w17, w11\n";
  out_ << "  b.lt " << outer << '\n';
  out_ << done << ":\n";

  const std::string destination = definitionRegister(instruction.definition);
  moveRegister(destination, "w17", MachineValueClass::Gpr32);
  commitDefinition(instruction.definition, destination);
}

}  // namespace mc::aarch64_detail
