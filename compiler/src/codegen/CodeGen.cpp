#include "codegen/CodeGen.h"

namespace rx::codegen {
    void CodeGen::emitModule(const mir::Module& module) {
        (void)module;
        out_ << "    .text\n";
        out_ << "    .global main\n";
        out_ << "main:\n";
        out_ << "    li a0, 0\n";
        out_ << "    ret\n";
    }
}
