#pragma once

#include <ostream>
#include "mir/Mir.h"

namespace rx::mir {
    // 把 MIR 输出成 LLVM IR 文本
    // 只做打印；不做 lowering，也不修改 MIR
    class LlvmEmitter {
    public:
        explicit LlvmEmitter(std::ostream& out) : out_(out) {}
        // 输出整个模块，是唯一的公开入口
        void emitModule(const Module& module);

    private:
        // 输出所有 %struct.X = type { ... } 定义
        void emitStructTypes(const Module& module);
        // 输出全局常量/变量定义
        void emitGlobals(const Module& module);
        // 输出函数声明或定义
        void emitFunction(const Function& fn);
        // 输出一个基本块：label + 指令序列
        void emitBlock(const Function& fn, const BasicBlock& block);
        // 核心翻译函数，把每条 MIR 指令打印成对应 LLVM 指令
        void emitInstruction(const Function& fn, const Instruction& inst);
        // 把 MIR 的 Type 翻译成 LLVM 类型字符串
        std::string typeName(const TypePtr& ty) const;
        // 把 MIR 的 ValueId 翻译成 LLVM 中该值的“引用名”
        std::string valueName(const Function& fn, ValueId id) const;
        // 查询某个值的 MIR 类型，主要给 Call 打印实参类型、以及 cast 的 sourceType 兜底使用
        TypePtr valueType(const Function& fn, ValueId id) const;

        std::ostream& out_;
    };
} // namespace rx::mir
