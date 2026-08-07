#include "aarch64_emitter_internal.h"

#include <cctype>
#include <limits>

namespace mc::aarch64_detail {

bool isGpr(MachineValueClass valueClass) {
  return valueClass == MachineValueClass::Gpr32 || valueClass == MachineValueClass::Gpr64;
}

bool is64Bit(MachineValueClass valueClass) {
    return valueClass == MachineValueClass::Gpr64 || valueClass == MachineValueClass::Fpr64 ||
           valueClass == MachineValueClass::Vec64;
}

bool isVector(MachineValueClass valueClass) {
    return valueClass == MachineValueClass::Vec64 ||
           valueClass == MachineValueClass::Vec128;
}

int exactLog2(std::uint64_t value) {
  int shift = 0;
  while (value > 1) {
    value >>= 1U;
    ++shift;
  }
  return shift;
}

bool isLogicalImmediate32(std::uint32_t value) {
  if (value == 0 || value == std::numeric_limits<std::uint32_t>::max()) return false;
  for (int width : {2, 4, 8, 16, 32}) {
    const std::uint32_t mask =
        width == 32 ? std::numeric_limits<std::uint32_t>::max()
                    : (std::uint32_t{1} << width) - 1U;
    const std::uint32_t pattern = value & mask;
    std::uint32_t repeated = 0;
    for (int bit = 0; bit < 32; bit += width) repeated |= pattern << bit;
    if (repeated != value || pattern == 0 || pattern == mask) continue;

    for (int ones = 1; ones < width; ++ones) {
      const std::uint32_t run = (std::uint32_t{1} << ones) - 1U;
      for (int rotate = 0; rotate < width; ++rotate) {
        const std::uint32_t rotated =
            rotate == 0
                ? run
                : ((run >> rotate) | (run << (width - rotate))) & mask;
        if (pattern == rotated) return true;
      }
    }
  }
  return false;
}

std::uint64_t absoluteMagnitude(std::int64_t value) {
  return value < 0 ? static_cast<std::uint64_t>(-(value + 1)) + 1U
                   : static_cast<std::uint64_t>(value);
}

bool encodeAddSubImmediate(std::uint64_t magnitude, std::uint16_t& immediate,
                           bool& shifted) {
  if (magnitude <= 4095) {
    immediate = static_cast<std::uint16_t>(magnitude);
    shifted = false;
    return true;
  }
  if ((magnitude & 0xfffU) == 0 && (magnitude >> 12U) <= 4095) {
    immediate = static_cast<std::uint16_t>(magnitude >> 12U);
    shifted = true;
    return true;
  }
  return false;
}

SignedDivisionMagic signedDivisionMagic(std::int32_t divisor) {
  std::uint32_t absolute = divisor < 0
                               ? static_cast<std::uint32_t>(-static_cast<std::int64_t>(divisor))
                               : static_cast<std::uint32_t>(divisor);
  std::uint32_t two31 = 0x80000000U;
  std::uint32_t threshold = two31 + (static_cast<std::uint32_t>(divisor) >> 31U);
  std::uint32_t anc = threshold - 1U - threshold % absolute;
  std::uint32_t quotient1 = two31 / anc;
  std::uint32_t remainder1 = two31 - quotient1 * anc;
  std::uint32_t quotient2 = two31 / absolute;
  std::uint32_t remainder2 = two31 - quotient2 * absolute;
  int power = 31;
  std::uint32_t delta = 0;
  do {
    ++power;
    quotient1 <<= 1U;
    remainder1 <<= 1U;
    if (remainder1 >= anc) {
      ++quotient1;
      remainder1 -= anc;
    }
    quotient2 <<= 1U;
    remainder2 <<= 1U;
    if (remainder2 >= absolute) {
      ++quotient2;
      remainder2 -= absolute;
    }
    delta = absolute - remainder2;
  } while (quotient1 < delta || (quotient1 == delta && remainder1 == 0));

  std::uint32_t bits = quotient2 + 1U;
  std::int32_t multiplier = static_cast<std::int32_t>(bits);
  if (divisor < 0) multiplier = static_cast<std::int32_t>(-multiplier);
  return {multiplier, power - 32};
}

SignedDivisionMagic64 signedDivisionMagic64(std::int64_t divisor) {
  const std::uint64_t absolute =
      divisor < 0 ? static_cast<std::uint64_t>(-(divisor + 1)) + 1U
                  : static_cast<std::uint64_t>(divisor);
  constexpr std::uint64_t two63 = 0x8000000000000000ULL;
  const std::uint64_t threshold =
      two63 + (static_cast<std::uint64_t>(divisor) >> 63U);
  const std::uint64_t anc = threshold - 1U - threshold % absolute;
  std::uint64_t quotient1 = two63 / anc;
  std::uint64_t remainder1 = two63 - quotient1 * anc;
  std::uint64_t quotient2 = two63 / absolute;
  std::uint64_t remainder2 = two63 - quotient2 * absolute;
  int power = 63;
  std::uint64_t delta = 0;
  do {
    ++power;
    quotient1 <<= 1U;
    remainder1 <<= 1U;
    if (remainder1 >= anc) {
      ++quotient1;
      remainder1 -= anc;
    }
    quotient2 <<= 1U;
    remainder2 <<= 1U;
    if (remainder2 >= absolute) {
      ++quotient2;
      remainder2 -= absolute;
    }
    delta = absolute - remainder2;
  } while (quotient1 < delta || (quotient1 == delta && remainder1 == 0));

  std::uint64_t bits = quotient2 + 1U;
  if (divisor < 0) bits = ~bits + 1U;
  const std::int64_t multiplier =
      bits <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
          ? static_cast<std::int64_t>(bits)
          : -1 - static_cast<std::int64_t>(~bits);
  return {multiplier, power - 64};
}

std::size_t valueSize(MachineValueClass valueClass) {
    if (valueClass == MachineValueClass::Vec128) return 16;
    return is64Bit(valueClass) ? 8 : 4;
}

std::string sanitize(std::string name) {
  for (char& ch : name) {
    if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_') ch = '_';
  }
  return name;
}
ParallelLayout parallelLayout(const MachineParallelRegion& region) {
  ParallelLayout layout;
  layout.resultBase = layout.captureBase + region.captureClasses.size() * 8;
  // Keep one result slot per participating thread and one extra slot for the
  // sequential-fallback sentinel passed to the common thunk.
  layout.threadBase =
      layout.resultBase + static_cast<std::size_t>(kParallelThreadCount + 1) * 8;
  layout.flagBase =
      layout.threadBase + static_cast<std::size_t>(kParallelWorkerCount) * 8;
  layout.size = layout.flagBase + static_cast<std::size_t>(kParallelWorkerCount) * 8;
  return layout;
}

std::string parallelContextName(const MachineParallelRegion& region) {
  return "__macrohard_parallel_context_" + sanitize(region.name);
}

std::string parallelThunkName(const MachineParallelRegion& region) {
  return "__macrohard_parallel_thunk_" + sanitize(region.name);
}

}  // namespace mc::aarch64_detail
