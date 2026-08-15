#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "diagnostic.h"
#include "cfg_ir.h"
#include "cfg_optimizations.h"
#include "ir.h"
#include "lexer.h"
#include "machine_ir.h"
#include "mir_passes.h"
#include "parser.h"
#include "semantic.h"
#include "source.h"
#include "xml_writer.h"

namespace {

struct Options {
    bool parse = false;
    bool check = false;
    bool emitMir = false;
    bool emitCfg = false;
    bool emitLlvm = false;
    bool assemble = false;
    bool listMirPasses = false;
    bool listMirPipeline = false;
    bool traceMirPasses = false;
    int optLevel = 0;
    bool help = false;
    mc::AArch64Target target = mc::AArch64Target::CortexA53Linux;
    bool targetSpecified = false;
    std::vector<std::string> mirOpt;
    std::vector<std::string> mirDisable;
    std::vector<std::string> mirPipeline;
    bool mirPipelineSpecified = false;
    std::string input;
    std::string output;
};

void printUsage(std::ostream& out) {
    out << "Usage:\n"
        << "  compiler --parse input.sy [-o output.ast.xml]\n"
        << "  compiler --check input.sy\n"
        << "  compiler --emit-mir input.sy [-O0|-O1] [--mir-opt=a,b] [--mir-disable=c] [-o output.mir.xml]\n"
        << "  compiler --emit-mir input.sy --mir-pipeline=a,b,a [-o output.mir.xml]\n"
        << "  compiler --emit-cfg input.sy [-O0|-O1] [--mir-pipeline=a,b,a] [-o output.cfg.xml]\n"
        << "  compiler --emit-llvm input.sy [-O0|-O1] [--mir-pipeline=a,b,a] [-o output.ll]\n"
        << "  compiler -S input.sy [-O0|-O1] [--mir-pipeline=a,b,a] -o output.s\n"
        << "  compiler -S input.sy [-O0|-O1] --target=apple-silicon -o output.s\n"
        << "  compiler --list-mir-passes [-O0|-O1]\n"
        << "  compiler --list-mir-pipeline [-O0|-O1]\n"
        << "  --trace-mir-passes reports whether each MIR pass invocation changed the module\n"
        << "  compiler input.sy --parse [-o output.ast.xml]\n"
        << "\n"
        << "Default assembly target: Cortex-A53 / AArch64 Linux\n";
}

std::vector<std::string> splitCommaList(const std::string& text) {
    std::vector<std::string> result;
    std::size_t begin = 0;
    while (begin <= text.size()) {
        std::size_t end = text.find(',', begin);
        std::string item = text.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        if (!item.empty()) {
            result.push_back(item);
        }
        if (end == std::string::npos) {
            break;
        }
        begin = end + 1;
    }
    return result;
}

Options parseArgs(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            options.help = true;
        } else if (arg == "--parse") {
            options.parse = true;
        } else if (arg == "--check") {
            options.check = true;
        } else if (arg == "--emit-mir") {
            options.emitMir = true;
        } else if (arg == "--emit-cfg") {
            options.emitCfg = true;
        } else if (arg == "--emit-llvm") {
            options.emitLlvm = true;
        } else if (arg == "-S") {
            options.assemble = true;
        } else if (arg == "--list-mir-passes") {
            options.listMirPasses = true;
        } else if (arg == "--list-mir-pipeline") {
            options.listMirPipeline = true;
        } else if (arg == "--trace-mir-passes") {
            options.traceMirPasses = true;
        } else if (arg == "--target=apple-silicon") {
            options.target = mc::AArch64Target::AppleSilicon;
            options.targetSpecified = true;
        } else if (arg == "--target=cortex-a53" || arg == "--target=aarch64-linux") {
            options.target = mc::AArch64Target::CortexA53Linux;
            options.targetSpecified = true;
        } else if (arg == "-O0") {
            options.optLevel = 0;
        } else if (arg == "-O1") {
            options.optLevel = 1;
        } else if (arg.rfind("--mir-opt=", 0) == 0) {
            std::vector<std::string> items = splitCommaList(arg.substr(std::string("--mir-opt=").size()));
            options.mirOpt.insert(options.mirOpt.end(), items.begin(), items.end());
        } else if (arg.rfind("--mir-disable=", 0) == 0) {
            std::vector<std::string> items =
                splitCommaList(arg.substr(std::string("--mir-disable=").size()));
            options.mirDisable.insert(options.mirDisable.end(), items.begin(), items.end());
        } else if (arg.rfind("--mir-pipeline=", 0) == 0) {
            options.mirPipelineSpecified = true;
            options.mirPipeline =
                splitCommaList(arg.substr(std::string("--mir-pipeline=").size()));
        } else if (arg == "-o") {
            if (i + 1 >= argc) {
                throw std::runtime_error("missing argument after -o");
            }
            options.output = argv[++i];
        } else if (!arg.empty() && arg[0] == '-') {
            throw std::runtime_error("unknown option: " + arg);
        } else if (options.input.empty()) {
            options.input = arg;
        } else {
            throw std::runtime_error("multiple input files are not supported");
        }
    }
    return options;
}

std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot open input file: " + path);
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void writeOutput(const std::string& path, const mc::AstNode& ast) {
    if (path.empty()) {
        mc::writeAstXml(std::cout, ast);
        return;
    }
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        throw std::runtime_error("cannot open output file: " + path);
    }
    mc::writeAstXml(out, ast);
}

void writeMirOutput(const std::string& path, const mc::MirModule& module) {
    if (path.empty()) {
        mc::writeMacroIrXml(std::cout, module);
        return;
    }
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        throw std::runtime_error("cannot open output file: " + path);
    }
    mc::writeMacroIrXml(out, module);
}

template <typename Writer>
void writeBackendOutput(const std::string& path, Writer writer) {
    if (path.empty()) {
        writer(std::cout);
        return;
    }
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        throw std::runtime_error("cannot open output file: " + path);
    }
    writer(out);
}

}  // namespace

int main(int argc, char** argv) {
    try {
        Options options = parseArgs(argc, argv);
        if (options.help) {
            printUsage(std::cout);
            return 0;
        }

        if (options.listMirPasses || options.listMirPipeline) {
            if (options.listMirPasses && options.listMirPipeline) {
                throw std::runtime_error("select only one MIR listing action");
            }
            if (!options.input.empty()) {
                throw std::runtime_error("MIR listing actions do not accept an input file");
            }
            if (!options.mirOpt.empty() || !options.mirDisable.empty() ||
                options.mirPipelineSpecified || options.traceMirPasses) {
                throw std::runtime_error("MIR listing actions do not accept pass selection options");
            }
            if (options.listMirPipeline) {
                for (const std::string& pass : mc::defaultMirPassPipeline(options.optLevel)) {
                    std::cout << pass << '\n';
                }
                return 0;
            }
            for (const std::string& pass : mc::availableMirPasses()) {
                std::cout << pass << ','
                          << (mc::mirPassEnabledAtLevel(pass, options.optLevel) ? "enabled"
                                                                                : "disabled")
                          << '\n';
            }
            return 0;
        }

        if (options.input.empty()) {
            printUsage(std::cerr);
            return 2;
        }

        int actionCount = static_cast<int>(options.parse) + static_cast<int>(options.check) +
                          static_cast<int>(options.emitMir) + static_cast<int>(options.emitCfg) +
                          static_cast<int>(options.emitLlvm) + static_cast<int>(options.assemble);
        if (actionCount == 0) {
            std::cerr << "error: no action selected; use --parse, --check, --emit-mir, --emit-cfg, "
                         "--emit-llvm, or -S\n";
            return 2;
        }
        if (actionCount > 1) {
            throw std::runtime_error("select exactly one compiler action");
        }
        if ((options.parse || options.check) &&
            (!options.mirOpt.empty() || !options.mirDisable.empty() ||
             options.mirPipelineSpecified || options.traceMirPasses)) {
            throw std::runtime_error("MIR pass options require an MIR/backend action");
        }
        if (options.mirPipelineSpecified && options.mirPipeline.empty()) {
            throw std::runtime_error("--mir-pipeline requires at least one pass");
        }
        if (options.mirPipelineSpecified && !options.mirOpt.empty()) {
            throw std::runtime_error("--mir-pipeline cannot be combined with --mir-opt");
        }
        if (options.targetSpecified && !options.assemble) {
            throw std::runtime_error("--target requires -S");
        }

        mc::SourceFile source{options.input, readFile(options.input)};
        mc::Lexer lexer(source);
        std::vector<mc::Token> tokens = lexer.tokenize();
        mc::Parser parser(source, std::move(tokens));
        mc::AstPtr ast = parser.parseCompUnit();

        if (options.parse) {
            writeOutput(options.output, *ast);
            return 0;
        }

        mc::SemanticAnalyzer analyzer(source);
        mc::SemanticResult semantic = analyzer.analyze(*ast);
        if (options.emitMir) {
            mc::MirModule module = mc::buildMacroIr(*ast, semantic, source.path);
            mc::MirPassConfig config;
            config.optLevel = options.optLevel;
            config.trace = options.traceMirPasses;
            config.enable = options.mirOpt;
            config.disable = options.mirDisable;
            config.pipeline = options.mirPipeline;
            mc::MirPassPipeline pipeline(config);
            pipeline.run(module);
            writeMirOutput(options.output, module);
        } else if (options.emitCfg || options.emitLlvm || options.assemble) {
            mc::MirModule module = mc::buildMacroIr(*ast, semantic, source.path);
            mc::MirPassConfig mirConfig;
            mirConfig.optLevel = options.optLevel;
            mirConfig.trace = options.traceMirPasses;
            mirConfig.enable = options.mirOpt;
            mirConfig.disable = options.mirDisable;
            mirConfig.pipeline = options.mirPipeline;
            mc::MirPassPipeline mirPipeline(mirConfig);
            mirPipeline.run(module);
            mc::CfgModule cfg = mc::lowerStructuredMirToCfg(module);
            mc::CfgOptimizationPipeline cfgPipeline(options.optLevel);
            cfgPipeline.run(cfg);
            mc::verifyCfg(cfg);
            if (options.emitCfg) {
                writeBackendOutput(options.output,
                                   [&](std::ostream& out) { mc::writeCfgXml(out, cfg); });
            } else if (options.emitLlvm) {
                writeBackendOutput(options.output,
                                   [&](std::ostream& out) { mc::writeLlvmIr(out, cfg); });
            } else {
                mc::MachineModule machine = mc::selectAArch64Instructions(cfg, options.target);
                if (options.optLevel > 0) mc::optimizeAArch64Machine(machine);
                mc::allocateAArch64Registers(machine);
                if (options.optLevel > 0) mc::scheduleAArch64Machine(machine);
                writeBackendOutput(options.output,
                                   [&](std::ostream& out) { mc::writeAArch64Assembly(out, machine); });
            }
        }
        return 0;
    } catch (const mc::CompileError& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
}
