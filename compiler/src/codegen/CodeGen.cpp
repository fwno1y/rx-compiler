#include "codegen/CodeGen.h"

#include "codegen/AsmEmitter.h"
#include "codegen/MirLowering.h"
#include "codegen/Target.h"

namespace rx::codegen {
    void CodeGen::emitModule(const mir::Module& module) {
        AsmEmitter emitter(out_);

        for (const auto& global : module.globals) {
            if (global->constant) {
                emitter.rodata();
            } else {
                emitter.data();
            }
            const std::size_t align = Target::alignOf(global->type);
            if (align > 1) {
                emitter.align(align);
            }
            emitter.emitStringConstant(global->name, global->initializer);
        }

        emitter.text();
        MirLowering lowering(emitter);
        for (const auto& fn : module.functions) {
            if (fn->declaration) {
                continue;
            }
            lowering.lowerFunction(*fn);
        }
    }
}