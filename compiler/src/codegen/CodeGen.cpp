#include "codegen/CodeGen.h"

#include "codegen/AsmEmitter.h"
#include "codegen/MirLowering.h"
#include "codegen/Target.h"

namespace rx::codegen {
    void CodeGen::emitModule(const mir::Module& module) {
        // 在栈上创建一个 AsmEmitter，绑定到同一个输出流 out_
        AsmEmitter emitter(out_);

        for (const auto& global : module.globals) {
            if (global->constant) {
                emitter.rodata();
            } else {
                emitter.data();
            }
            const std::size_t align = Target::alignOf(global->type); // 全局变量的自然对齐
            if (align > 1) { // 对齐大于 1 时才输出 .p2align
                emitter.align(align);
            }
            emitter.emitStringConstant(global->name, global->initializer);
        }
        // 切到 .text 代码段。之前输出 global 已经切到 .rodata/.data，这里切回代码段
        emitter.text();
        // 创建一个 MirLowering 实例，绑定到同一个 emitter
        MirLowering lowering(emitter);
        for (const auto& fn : module.functions) {
            if (fn->declaration) {
                continue;
            }
            lowering.lowerFunction(*fn);
        }
    }
}