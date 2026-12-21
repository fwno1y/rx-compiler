#pragma once

#include <ostream>
#include "mir/Mir.h"

namespace rx::codegen {
    class CodeGen {
    public:
        explicit CodeGen(std::ostream& out) : out_(out) {}
        void emitModule(const mir::Module& module);
    private:
        std::ostream& out_;
    };
}