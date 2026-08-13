#include "aarch64_emitter_internal.h"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <stdexcept>

#include "finals_vector_syntax.h"

namespace mc::aarch64_detail {

std::string escapedAssemblyString(const std::string& bytes) {
    std::ostringstream out;
    std::size_t end = !bytes.empty() && bytes.back() == '\0' ? bytes.size() - 1 : bytes.size();
    for (std::size_t i = 0; i < end; ++i) {
        unsigned char ch = static_cast<unsigned char>(bytes[i]);
        if (ch >= 32 && ch <= 126 && ch != '"' && ch != '\\') {
            out << static_cast<char>(ch);
        } else if (ch == '"' || ch == '\\') {
            out << '\\' << static_cast<char>(ch);
        } else {
            out << '\\' << std::oct << std::setw(3) << std::setfill('0') << static_cast<int>(ch)
                << std::dec;
        }
    }
    return out.str();
}

std::string moduleDataSymbol(const MachineModule& module, const std::string& name) {
    std::string raw = !name.empty() && name.front() == '@' ? name.substr(1) : name;
    if (raw.rfind(".str.", 0) == 0) {
        return module.target == AArch64Target::AppleSilicon
                   ? "L_str_" + sanitize(raw.substr(5))
                   : ".L.str." + sanitize(raw.substr(5));
    }
    return module.target == AArch64Target::AppleSilicon ? "_" + raw : raw;
}

void emitModuleAddress(std::ostream& out, const MachineModule& module,
                       const std::string& destination, const std::string& name) {
    std::string symbol = moduleDataSymbol(module, name);
    if (module.target == AArch64Target::AppleSilicon) {
        out << "  adrp " << destination << ", " << symbol << "@PAGE\n";
        out << "  add " << destination << ", " << destination << ", " << symbol
            << "@PAGEOFF\n";
    } else {
        out << "  adrp " << destination << ", " << symbol << '\n';
        out << "  add " << destination << ", " << destination << ", :lo12:" << symbol
            << '\n';
    }
}

void writeParallelRuntime(std::ostream& out, const MachineModule& module) {
    if (module.parallelRegions.empty()) return;
    bool apple = module.target == AArch64Target::AppleSilicon;
    std::string dispatch = moduleDataSymbol(module, "__macrohard_parallel_dispatch");
    std::string worker = moduleDataSymbol(module, "__macrohard_parallel_pool_worker");
    std::string pool = "__macrohard_parallel_pool";
    std::string wait = (apple ? "L" : ".L") + std::string("mc_parallel_pool_wait");
    std::string run = (apple ? "L" : ".L") + std::string("mc_parallel_pool_run");
    std::string retry = (apple ? "L" : ".L") + std::string("mc_parallel_pool_retry");
    std::string initialized =
        (apple ? "L" : ".L") + std::string("mc_parallel_pool_initialized");
    std::string dispatchTask =
        (apple ? "L" : ".L") + std::string("mc_parallel_pool_dispatch");
    std::string startTask =
        (apple ? "L" : ".L") + std::string("mc_parallel_pool_start_task");
    std::string waitDone =
        (apple ? "L" : ".L") + std::string("mc_parallel_pool_wait_done");

    out << (apple ? ".globl " : ".global ") << worker << '\n';
    if (!apple) out << ".type " << worker << ", %function\n";
    out << ".p2align 2\n"
        << worker << ":\n";
    out << "  stp x19, x20, [sp, #-64]!\n";
    out << "  stp x21, x22, [sp, #16]\n";
    out << "  stp x23, x24, [sp, #32]\n";
    out << "  str x30, [sp, #48]\n";
    out << "  mov x19, x0\n";
    emitModuleAddress(out, module, "x21", pool);
    out << "  add x22, x21, #4\n";
    out << "  add x23, x21, #8\n";
    out << "  mov w20, wzr\n";
    out << "  mov w24, wzr\n";
    out << wait << ":\n";
    out << "  ldar w9, [x22]\n";
    out << "  cmp w9, w20\n";
    out << "  b.ne " << run << '\n';
    out << "  add w24, w24, #1\n";
    out << "  cmp w24, #64\n";
    out << "  b.lt " << wait << '\n';
    out << "  mov w24, wzr\n";
    out << "  bl " << moduleDataSymbol(module, "sched_yield") << '\n';
    out << "  b " << wait << '\n';
    out << run << ":\n";
    out << "  mov w20, w9\n";
    out << "  add x9, x21, #24\n";
    out << "  ldar x9, [x9]\n";
    out << "  mov x0, x19\n";
    out << "  blr x9\n";
    out << retry << ":\n";
    out << "  ldaxr w9, [x23]\n";
    out << "  add w9, w9, #1\n";
    out << "  stlxr w10, w9, [x23]\n";
    out << "  cbnz w10, " << retry << '\n';
    out << "  b " << wait << '\n';
    if (!apple) out << ".size " << worker << ", .-" << worker << '\n';
    out << '\n';

    out << (apple ? ".globl " : ".global ") << dispatch << '\n';
    if (!apple) out << ".type " << dispatch << ", %function\n";
    out << ".p2align 2\n"
        << dispatch << ":\n";
    out << "  stp x19, x20, [sp, #-64]!\n";
    out << "  stp x21, x22, [sp, #16]\n";
    out << "  stp x23, x24, [sp, #32]\n";
    out << "  stp x25, x30, [sp, #48]\n";
    out << "  mov x19, x0\n";
    out << "  mov w25, w1\n";
    out << "  mov w24, w2\n";
    emitModuleAddress(out, module, "x20", pool);
    out << "  ldar w9, [x20]\n";
    out << "  cbnz w9, " << initialized << '\n';
    out << "  mov w21, wzr\n";
    out << "  mov w22, wzr\n";
    for (int tid = 1; tid < kParallelThreadCount; ++tid) {
        std::string failed = (apple ? "L" : ".L") + std::string("mc_parallel_create_failed_") +
                             std::to_string(tid);
        out << "  add x0, x20, #" << 32 + (tid - 1) * 8 << '\n';
        out << "  mov x1, #0\n";
        emitModuleAddress(out, module, "x2", "__macrohard_parallel_pool_worker");
        out << "  mov x3, #" << tid << '\n';
        out << "  bl " << moduleDataSymbol(module, "pthread_create") << '\n';
        out << "  cbnz w0, " << failed << '\n';
        out << "  add w21, w21, #1\n";
        out << "  orr w22, w22, #" << (1 << tid) << '\n';
        out << "  ldr x0, [x20, #" << 32 + (tid - 1) * 8 << "]\n";
        out << "  bl " << moduleDataSymbol(module, "pthread_detach") << '\n';
        out << failed << ":\n";
    }
    out << "  str w21, [x20, #12]\n";
    out << "  str w22, [x20, #16]\n";
    out << "  mov w9, #1\n";
    out << "  stlr w9, [x20]\n";
    out << initialized << ":\n";
    out << "  cbz w25, " << startTask << '\n';
    out << "  ldr w9, [x20, #12]\n";
    out << "  cmp w9, #" << kParallelThreadCount - 1 << '\n';
    out << "  b.eq " << startTask << '\n';
    out << "  mov x0, #" << kParallelThreadCount << '\n';
    out << "  blr x19\n";
    out << "  b " << dispatchTask << '\n';
    out << startTask << ":\n";
    out << "  str wzr, [x20, #56]\n";
    out << "  str wzr, [x20, #60]\n";
    out << "  str w24, [x20, #64]\n";
    out << "  add x9, x20, #24\n";
    out << "  stlr x19, [x9]\n";
    out << "  str wzr, [x20, #8]\n";
    out << "  dmb ish\n";
    out << "  ldr w9, [x20, #4]\n";
    out << "  add w9, w9, #1\n";
    out << "  add x10, x20, #4\n";
    out << "  stlr w9, [x10]\n";
    out << "  mov x0, #0\n";
    out << "  blr x19\n";
    out << "  ldr w22, [x20, #16]\n";
    for (int tid = 1; tid < kParallelThreadCount; ++tid) {
        std::string present = (apple ? "L" : ".L") + std::string("mc_parallel_present_") +
                              std::to_string(tid);
        out << "  tbnz w22, #" << tid << ", " << present << '\n';
        out << "  mov x0, #" << tid << '\n';
        out << "  blr x19\n";
        out << present << ":\n";
    }
    out << waitDone << ":\n";
    out << "  add x9, x20, #8\n";
    out << "  ldar w10, [x9]\n";
    out << "  ldr w11, [x20, #12]\n";
    out << "  cmp w10, w11\n";
    out << "  b.ge " << dispatchTask << '\n';
    out << "  bl " << moduleDataSymbol(module, "sched_yield") << '\n';
    out << "  b " << waitDone << '\n';
    out << dispatchTask << ":\n";
    out << "  ldp x25, x30, [sp, #48]\n";
    out << "  ldp x23, x24, [sp, #32]\n";
    out << "  ldp x21, x22, [sp, #16]\n";
    out << "  ldp x19, x20, [sp], #64\n";
    out << "  ret\n";
    if (!apple) out << ".size " << dispatch << ", .-" << dispatch << '\n';
    out << '\n';

    const bool needsBarrier = std::any_of(
        module.parallelRegions.begin(), module.parallelRegions.end(),
        [](const MachineParallelRegion& region) { return region.persistent; });
    if (needsBarrier) {
        std::string barrier = moduleDataSymbol(
            module, "__macrohard_parallel_cooperative_barrier");
        std::string barrierRetry =
            (apple ? "L" : ".L") + std::string("mc_parallel_barrier_retry");
        std::string barrierWait =
            (apple ? "L" : ".L") + std::string("mc_parallel_barrier_wait");
        std::string barrierPoll =
            (apple ? "L" : ".L") + std::string("mc_parallel_barrier_poll");
        std::string barrierRelease =
            (apple ? "L" : ".L") + std::string("mc_parallel_barrier_release");
        out << (apple ? ".globl " : ".global ") << barrier << '\n';
        if (!apple) out << ".type " << barrier << ", %function\n";
        out << ".p2align 2\n"
            << barrier << ":\n";
        out << "  sub sp, sp, #16\n";
        out << "  str x30, [sp]\n";
        emitModuleAddress(out, module, "x9", pool);
        out << "  add x10, x9, #60\n";
        out << "  ldar w11, [x10]\n";
        out << "  str w11, [sp, #8]\n";
        out << "  add x12, x9, #56\n";
        out << "  ldr w15, [x9, #64]\n";
        out << "  mov w16, #64\n";
        out << barrierRetry << ":\n";
        out << "  ldaxr w13, [x12]\n";
        out << "  add w13, w13, #1\n";
        out << "  stlxr w14, w13, [x12]\n";
        out << "  cbnz w14, " << barrierRetry << '\n';
        out << "  cmp w13, w15\n";
        out << "  b.eq " << barrierRelease << '\n';
        out << barrierWait << ":\n";
        out << "  yield\n";
        out << "  subs w16, w16, #1\n";
        out << "  b.ne " << barrierPoll << '\n';
        out << "  bl " << moduleDataSymbol(module, "sched_yield") << '\n';
        emitModuleAddress(out, module, "x9", pool);
        out << "  add x10, x9, #60\n";
        out << "  mov w16, #64\n";
        out << barrierPoll << ":\n";
        out << "  ldar w14, [x10]\n";
        out << "  ldr w11, [sp, #8]\n";
        out << "  cmp w14, w11\n";
        out << "  b.eq " << barrierWait << '\n';
        out << "  mov w0, wzr\n";
        out << "  ldr x30, [sp]\n";
        out << "  add sp, sp, #16\n";
        out << "  ret\n";
        out << barrierRelease << ":\n";
        out << "  str wzr, [x12]\n";
        out << "  add w11, w11, #1\n";
        out << "  stlr w11, [x10]\n";
        out << "  mov w0, wzr\n";
        out << "  ldr x30, [sp]\n";
        out << "  add sp, sp, #16\n";
        out << "  ret\n";
        if (!apple) out << ".size " << barrier << ", .-" << barrier << '\n';
        out << '\n';

        std::string spinBarrier =
            moduleDataSymbol(module, "__macrohard_parallel_barrier");
        std::string spinRetry =
            (apple ? "L" : ".L") + std::string("mc_parallel_spin_retry");
        std::string spinWait =
            (apple ? "L" : ".L") + std::string("mc_parallel_spin_wait");
        std::string spinRelease =
            (apple ? "L" : ".L") + std::string("mc_parallel_spin_release");
        out << (apple ? ".globl " : ".global ") << spinBarrier << '\n';
        if (!apple) out << ".type " << spinBarrier << ", %function\n";
        out << ".p2align 2\n"
            << spinBarrier << ":\n";
        emitModuleAddress(out, module, "x9", pool);
        out << "  add x10, x9, #60\n";
        out << "  ldar w11, [x10]\n";
        out << "  add x12, x9, #56\n";
        out << "  ldr w15, [x9, #64]\n";
        out << spinRetry << ":\n";
        out << "  ldaxr w13, [x12]\n";
        out << "  add w13, w13, #1\n";
        out << "  stlxr w14, w13, [x12]\n";
        out << "  cbnz w14, " << spinRetry << '\n';
        out << "  cmp w13, w15\n";
        out << "  b.eq " << spinRelease << '\n';
        out << spinWait << ":\n";
        out << "  yield\n";
        out << "  ldar w14, [x10]\n";
        out << "  cmp w14, w11\n";
        out << "  b.eq " << spinWait << '\n';
        out << "  mov w0, wzr\n";
        out << "  ret\n";
        out << spinRelease << ":\n";
        out << "  str wzr, [x12]\n";
        out << "  add w11, w11, #1\n";
        out << "  stlr w11, [x10]\n";
        out << "  mov w0, wzr\n";
        out << "  ret\n";
        if (!apple) {
            out << ".size " << spinBarrier << ", .-" << spinBarrier << '\n';
        }
        out << '\n';
    }
}

void writeParallelThunks(std::ostream& out, const MachineModule& module) {
    bool apple = module.target == AArch64Target::AppleSilicon;
    for (const MachineParallelRegion& region : module.parallelRegions) {
        if (region.threadCount <= 0 ||
            region.threadCount > kParallelThreadCount ||
            (region.threadCount & (region.threadCount - 1)) != 0) {
            throw std::runtime_error("invalid parallel region thread count");
        }
        const ParallelLayout layout = parallelLayout(region);
        std::string thunk = moduleDataSymbol(module, parallelThunkName(region));
        std::string worker = moduleDataSymbol(module, region.worker);
        std::string full = (apple ? "L" : ".L") + sanitize(region.name) + "_parallel_full";
        std::string args = (apple ? "L" : ".L") + sanitize(region.name) + "_parallel_args";
        std::string inactive =
            (apple ? "L" : ".L") + sanitize(region.name) + "_parallel_inactive";
        std::string result =
            (apple ? "L" : ".L") + sanitize(region.name) + "_parallel_result";
        out << (apple ? ".globl " : ".global ") << thunk << '\n';
        if (!apple) out << ".type " << thunk << ", %function\n";
        out << ".p2align 2\n"
            << thunk << ":\n";
        out << "  stp x19, x30, [sp, #-16]!\n";
        out << "  mov x19, x0\n";
        emitModuleAddress(out, module, "x9", parallelContextName(region));
        out << "  ldr w10, [x9]\n";
        out << "  ldr w11, [x9, #8]\n";
        out << "  cmp x19, #" << kParallelThreadCount << '\n';
        out << "  b.eq " << full << '\n';
        if (region.threadCount < kParallelThreadCount) {
            out << "  cmp x19, #" << region.threadCount << '\n';
            out << "  b.ge " << inactive << '\n';
        }
        if (region.cyclicStrideCapture >= 0) {
            out << "  add w0, w10, w19\n";
            out << "  mov w1, w11\n";
        } else if (region.strideCapture >= 0) {
            std::size_t strideOffset =
                layout.captureBase + static_cast<std::size_t>(region.strideCapture) * 8;
            out << "  ldr w15, [x9, #" << strideOffset << "]\n";
            out << "  sxtw x15, w15\n";
            out << "  sxtw x10, w10\n";
            out << "  sxtw x11, w11\n";
            out << "  sub x12, x11, x10\n";
            out << "  add x12, x12, x15\n";
            out << "  sub x12, x12, #1\n";
            out << "  sdiv x12, x12, x15\n";
            out << "  mul x13, x12, x19\n";
            out << "  asr x13, x13, #" << exactLog2(region.threadCount) << '\n';
            out << "  madd x0, x13, x15, x10\n";
            out << "  add x14, x19, #1\n";
            out << "  mul x13, x12, x14\n";
            out << "  asr x13, x13, #" << exactLog2(region.threadCount) << '\n';
            out << "  madd x1, x13, x15, x10\n";
        } else {
            out << "  sub w12, w11, w10\n";
            out << "  sxtw x12, w12\n";
            out << "  mul x13, x12, x19\n";
            out << "  asr x13, x13, #" << exactLog2(region.threadCount) << '\n';
            out << "  add w0, w10, w13\n";
            out << "  add x14, x19, #1\n";
            out << "  mul x13, x12, x14\n";
            out << "  asr x13, x13, #" << exactLog2(region.threadCount) << '\n';
            out << "  add w1, w10, w13\n";
        }
        out << "  b " << args << '\n';
        out << full << ":\n";
        out << "  mov w0, w10\n";
        out << "  mov w1, w11\n";
        out << args << ":\n";
        int nextGpr = 2;
        int nextFpr = 0;
        int cyclicStrideRegister = -1;
        for (std::size_t index = 0; index < region.captureClasses.size(); ++index) {
            MachineValueClass cls = region.captureClasses[index];
            std::size_t offset = layout.captureBase + index * 8;
            if (isGpr(cls)) {
                if (static_cast<int>(index) == region.cyclicStrideCapture) {
                    cyclicStrideRegister = nextGpr;
                }
                out << "  ldr " << (is64Bit(cls) ? "x" : "w") << nextGpr << ", [x9, #" << offset
                    << "]\n";
                ++nextGpr;
            } else {
                out << "  ldr " << (is64Bit(cls) ? "d" : "s") << nextFpr << ", [x9, #" << offset
                    << "]\n";
                ++nextFpr;
            }
        }
        if (region.cyclicStrideCapture >= 0) {
            if (cyclicStrideRegister < 0) {
                throw std::runtime_error("cyclic parallel stride is not a GPR capture");
            }
            out << "  mov w15, #1\n";
            out << "  cmp x19, #" << kParallelThreadCount << '\n';
            out << "  csel w" << cyclicStrideRegister << ", w15, w"
                << cyclicStrideRegister << ", eq\n";
        }
        out << "  bl " << worker << '\n';
        if (region.threadCount < kParallelThreadCount) {
            out << "  b " << result << '\n';
            out << inactive << ":\n";
            out << "  mov w0, #" << (region.reductionOp == "&" ? -1 : 0) << '\n';
        }
        out << result << ":\n";
        emitModuleAddress(out, module, "x9", parallelContextName(region));
        out << "  add x9, x9, #" << layout.resultBase << '\n';
        out << "  add x9, x9, x19, lsl #3\n";
        out << "  str w0, [x9]\n";
        out << "  ldp x19, x30, [sp], #16\n";
        out << "  ret\n";
        if (!apple) out << ".size " << thunk << ", .-" << thunk << '\n';
        out << '\n';
    }
}

void writeParallelGlobals(std::ostream& out, const MachineModule& module) {
    bool apple = module.target == AArch64Target::AppleSilicon;
    if (!module.parallelRegions.empty()) {
        std::string pool = moduleDataSymbol(module, "__macrohard_parallel_pool");
        if (apple) {
            out << ".zerofill __DATA,__bss," << pool << ",72,3\n";
        } else {
            out << ".bss\n.p2align 3\n"
                << pool << ":\n  .zero 72\n";
            out << ".size " << pool << ", 72\n";
        }
    }
    for (const MachineParallelRegion& region : module.parallelRegions) {
        std::string symbol = moduleDataSymbol(module, parallelContextName(region));
        std::size_t size = parallelLayout(region).size;
        if (apple) {
            out << ".zerofill __DATA,__bss," << symbol << ',' << size << ",3\n";
        } else {
            out << ".bss\n.p2align 3\n"
                << symbol << ":\n";
            out << "  .zero " << size << '\n';
            out << ".size " << symbol << ", " << size << '\n';
        }
    }
}

void writeGlobals(std::ostream& out, const MachineModule& module) {
    bool apple = module.target == AArch64Target::AppleSilicon;
    for (const MachineGlobal& global : module.globals) {
#if !MC_FINAL_VEC_BRACE_INITIALIZER
        if (global.type.vectorLanes > 1 && !global.zeroInitialized) {
            throw std::runtime_error(
                "nonzero fixed-vector globals require the published VecType initializer rules");
        }
#endif
        std::string symbol = moduleDataSymbol(module, global.name);
        const std::size_t elementBytes =
            (global.type.scalar == ScalarKind::Int64 ? 8 : 4) *
            global.type.vectorLanes;
        std::size_t byteSize =
            global.elementCount * elementBytes;
        int alignmentPower =
            byteSize >= 64 ? 6 : (elementBytes >= 16 ? 4 : (elementBytes >= 8 ? 3 : 2));
        if (global.zeroInitialized && apple) {
            out << ".globl " << symbol << '\n';
            out << ".zerofill __DATA,__bss," << symbol << ',' << byteSize << ',' << alignmentPower
                << '\n';
            continue;
        }
        out << (global.zeroInitialized ? ".bss\n" : (apple ? ".section __DATA,__data\n" : ".data\n"));
        out << ".globl " << symbol << '\n';
        out << ".p2align " << alignmentPower << '\n'
            << symbol << ":\n";
        if (global.zeroInitialized) {
            out << "  .zero " << byteSize << '\n';
        }
        std::size_t index = 0;
        while (!global.zeroInitialized && index < global.initializer.size()) {
            if (global.initializer[index] == 0) {
                std::size_t end = index;
                while (end < global.initializer.size() && global.initializer[end] == 0) ++end;
                if (end - index >= 4) {
                    out << "  .zero " << (end - index) * 4 << '\n';
                    index = end;
                    continue;
                }
            }
            out << "  .long " << global.initializer[index++] << '\n';
        }
        if (!apple) {
            out << ".size " << symbol << ", " << byteSize << '\n';
        }
    }
    if (!module.strings.empty()) {
        out << (apple ? ".section __TEXT,__cstring,cstring_literals\n"
                      : ".section .rodata.str1.1,\"aMS\",@progbits,1\n");
    }
    for (const MachineString& string : module.strings) {
        out << moduleDataSymbol(module, string.name) << ":\n";
        out << "  .asciz \"" << escapedAssemblyString(string.bytes) << "\"\n";
    }
}

}  // namespace mc::aarch64_detail
