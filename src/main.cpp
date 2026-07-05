#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "diagnostic.h"
#include "lexer.h"
#include "parser.h"
#include "source.h"
#include "xml_writer.h"

namespace {

struct Options {
  bool parse = false;
  bool assemble = false;
  bool optimize = false;
  bool help = false;
  std::string input;
  std::string output;
};

void printUsage(std::ostream& out) {
  out << "Usage:\n"
      << "  compiler --parse input.sy [-o output.ast.xml]\n"
      << "  compiler input.sy --parse [-o output.ast.xml]\n"
      << "\n"
      << "Future contest form, not implemented yet:\n"
      << "  compiler input.sy -S -o output.s [-O1]\n";
}

Options parseArgs(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      options.help = true;
    } else if (arg == "--parse") {
      options.parse = true;
    } else if (arg == "-S") {
      options.assemble = true;
    } else if (arg == "-O1") {
      options.optimize = true;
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

}  // namespace

int main(int argc, char** argv) {
  try {
    Options options = parseArgs(argc, argv);
    if (options.help) {
      printUsage(std::cout);
      return 0;
    }

    if (options.input.empty()) {
      printUsage(std::cerr);
      return 2;
    }

    if (!options.parse) {
      if (options.assemble) {
        std::cerr << "error: ARM assembly generation is not implemented yet; use --parse for the "
                     "current frontend milestone\n";
        return 2;
      }
      std::cerr << "error: no action selected; use --parse\n";
      return 2;
    }

    mc::SourceFile source{options.input, readFile(options.input)};
    mc::Lexer lexer(source);
    std::vector<mc::Token> tokens = lexer.tokenize();
    mc::Parser parser(source, std::move(tokens));
    mc::AstPtr ast = parser.parseCompUnit();
    writeOutput(options.output, *ast);
    (void)options.optimize;
    return 0;
  } catch (const mc::CompileError& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
  }
}

