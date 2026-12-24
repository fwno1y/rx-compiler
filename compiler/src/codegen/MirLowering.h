#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>
#include "mir/Mir.h"

namespace rx::codegen {
    class AsmEmitter;
    class MirLowering {
    public:
        explicit MirLowering(AsmEmitter& emitter);
        // 类对外的唯一主入口：降级一个 MIR 函数
        void lowerFunction(const mir::Function& fn);
    private:
        // 每个 MIR 值的"栈槽信息"
        struct SlotInfo {
            long offset = -1; // 槽相对函数序言执行完后 sp 的字节偏移， 默认 -1 表示"没有分配槽"
            bool isAddress = false; // false：这个槽里存的是一个 32 位值； true：这个槽代表一个对象本身，它的"值"是这个槽的地址（用于 Alloca 的结果）
        };

        AsmEmitter& out_; // 输出层引用（构造时绑定，不能为空、不可重新绑定）；所有汇编文本都通过它输出
        const mir::Function* fn_ = nullptr; // 当前正在降级的函数指针

        std::vector<SlotInfo> slots_; // 以 ValueId 为下标的槽表
        std::vector<const mir::Instruction*> defining_; // 同样以 ValueId 为下标，记录"产生这个值的 Instruction*"

        long frameSize_ = 0; // 整个栈帧大小（字节，向上对齐到 16）
        long raOffset_ = -1; // 保存 ra 的槽相对 sp 的偏移
        long sretOffset_ = -1; // 函数返回聚合类型时保存"隐藏返回缓冲区指针"的槽偏移；不返回聚合时保持 -1，不分配。
        std::size_t outArgSize_ = 0; // 栈帧最底部预留给"调用别人时写第 9 个及以后参数"的区域大小（字节）
        int localLabelId_ = 0; // 生成"局部唯一标签"的计数器

        // 准备阶段：建立 defining_、扫描 Call 算 outArgSize_、给所有值分配槽、算出 frameSize_、raOffset_、sretOffset_
        void prepareFunction();
        // 输出序言：调整 sp、保存 ra、保存 sret 指针、把参数（标量存槽，聚合拷贝到自己的槽）
        void emitPrologue();
        // 输出尾声：恢复 ra、恢复 sp、ret；每个 Ret 指令都会内联调用它
        void emitEpilogue();
        // 输出该块的标签（带函数前缀），再顺序降级块内每条指令
        void lowerBlock(const mir::BasicBlock& block);
        // 按 Opcode 分派到各指令的降级逻辑
        void lowerInstruction(const mir::Instruction& inst);
        // 单独拆出来的 GetElementPtr 降级
        void lowerGep(const mir::Instruction& inst);
        // 单独拆出来的 Call 降级
        void lowerCall(const mir::Instruction& inst);
        // 辅助函数
        // 取某值的栈槽偏移
        long slotOffset(mir::ValueId id) const;
        // 生成块标签名，形如 <函数名>.<块标签>，解决不同函数都叫 entry 的冲突
        std::string blockLabel(const mir::BasicBlock& block) const;
        // 生成内部唯一标签（形如 .L<函数名>.<计数>），给拷贝循环、分支临时标签用
        std::string freshLabel();
        // 若值是整数/布尔/空指针常量，返回其值；否则 std::nullopt；
        std::optional<long long> constantInt(mir::ValueId id) const;
        // 把一个标量值放入指定的物理寄存器
        void materialize(mir::ValueId id, int reg);
        // 输出 li rd, imm（把 imm 截成 32 位有符号打印，兼容负数/大立即数）
        void emitLi(int rd, long long imm);
        // 输出 rd = rs + imm
        void emitAddImm(int rd, int rs, long long imm);
        // 输出 mnemonic rd, offset(base)；偏移超 12 位时用 t6 算地址再访存
        void emitLoad(int rd, int base, long long offset, const char* mnemonic = "lw");
        // 输出 mnemonic rs, offset(base)；默认 "sw"，也可传 "sb"；同样处理大偏移
        void emitStore(int rs, int base, long long offset, const char* mnemonic = "sw");
        // reg += index * elementSize
        void addScaledOffset(int reg, mir::ValueId index, std::size_t elementSize);
        // 按字节循环把 srcReg 指向的 bytes 个字节复制到 dstReg 指向处
        void emitCopyImm(int dstReg, int srcReg, std::size_t bytes);
        // 对 Target::regName 的薄封装，返回 std::string 方便拼接
        static std::string regName(int reg);
    };
}