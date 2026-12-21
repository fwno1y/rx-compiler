#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>

#include "antlr4-runtime.h"
#include "RxLexer.h"
#include "RxParser.h"
#include "AstBuilder.h"
#include "ast/AstDump.h"
#include "semantic/Sema.h"
#include "mir/MirGen.h"
#include "mir/LlvmEmitter.h"
#include "codegen/CodeGen.h"

namespace {
    // 保存命令行配置：stage 编译阶段（默认 ast）、input 输入文件、output 输出文件、dumpAst 是否打印 AST
    struct Options {
        std::string stage = "ast";
        std::string input;
        std::string output;
        bool dumpAst = false;
    };
    // 打印用法
    void printUsage() {
        std::cerr << "usage: rxcc [--stage ast|semantic|ir|codegen] [--dump-ast] [-o <file>] <source.rx>\n";
    }
    // 解析 --stage <阶段>、--dump-ast、-o <文件>、-h/--help，并把位置参数作为输入源文件；同时校验未知选项和多余参数
    bool parseArguments(int argc, char** argv, Options& opt) {
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--stage") {
                if (++i >= argc) return false;
                opt.stage = argv[i];
            } else if (arg == "--dump-ast") {
                opt.dumpAst = true;
            } else if (arg == "-o") {
                if (++i >= argc) return false;
                opt.output = argv[i];
            } else if (arg == "-h" || arg == "--help") {
                printUsage();
                std::exit(0);
            } else if (!arg.empty() && arg[0] == '-') {
                std::cerr << "unknown option: " << arg << "\n";
                return false;
            } else if (opt.input.empty()) {
                opt.input = arg;
            } else {
                std::cerr << "unexpected extra argument: " << arg << "\n";
                return false;
            }
        }
        return !opt.input.empty();
    }

} // namespace

int main(int argc, char** argv) {
    // 参数与阶段校验: 解析参数并检查 stage 合法性
    Options opt;
    if (!parseArguments(argc, argv, opt)) {
        printUsage();
        return 1;
    }
    if (opt.stage != "ast" && opt.stage != "semantic" && opt.stage != "ir" && opt.stage != "codegen") {
        std::cerr << "unknown stage: " << opt.stage << "\n";
        return 1;
    }

    const bool semanticStage = (opt.stage == "semantic");
    // 读取源文件
    std::ifstream in(opt.input);
    if (!in) {
        std::cerr << "cannot open " << opt.input << "\n";
        return 1;
    }
    // 词法/语法分析
    antlr4::ANTLRInputStream input(in);
    RxLexer lexer(&input);
    antlr4::CommonTokenStream tokens(&lexer);
    RxParser parser(&tokens);

    auto* tree = parser.crate();

    // 词法错误（非法 token）和语法错误都要检查。
    if (lexer.getNumberOfSyntaxErrors() != 0 || parser.getNumberOfSyntaxErrors() != 0) {
        std::cerr << "syntax error in " << opt.input << "\n";
        return (semanticStage || opt.stage == "ir" || opt.stage == "codegen") ? 1 : 2;
    }
    // 构建 AST
    rx::AstBuilder builder(parser);
    auto crate = builder.buildCrate(tree);
    // semantic 阶段
    if (semanticStage) {
        rx::sema::Sema sema(crate);
        if (!sema.run()) {
            sema.diagnostics().report(std::cerr);
            return 1;
        }
        return 0;
    }
    // ir/codegen 阶段
    if (opt.stage == "ir" || opt.stage == "codegen") {
        // IR 阶段：AST -> Sema -> MIR -> LLVM 文本。
        rx::sema::Sema sema(crate);
        if (!sema.run()) {
            sema.diagnostics().report(std::cerr);
            return 1;
        }

        rx::mirgen::MirGen gen(sema);
        auto module = gen.emit(crate);

        auto emit = [&](std::ostream& out) {
            if (opt.stage == "codegen") {
                rx::codegen::CodeGen codegen(out);
                codegen.emitModule(module);
            } else {
                rx::mir::LlvmEmitter emitter(out);
                emitter.emitModule(module);
            }
        };
        // ast 阶段 / --dump-ast
        if (!opt.output.empty()) {
            std::ofstream out(opt.output);
            if (!out) {
                std::cerr << "cannot write " << opt.output << "\n";
                return 1;
            }
            emit(out);
        } else {
            emit(std::cout);
        }
        return 0;
    }

    if (opt.stage == "ast" || opt.dumpAst) {
        if (!opt.output.empty()) {
            std::ofstream out(opt.output);
            if (!out) {
                std::cerr << "cannot write " << opt.output << "\n";
                return 1;
            }
            rx::ast::dumpCrate(out, crate);
        } else {
            rx::ast::dumpCrate(std::cout, crate);
        }
    }

    return 0;
}
