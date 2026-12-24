#include "codegen/MirLowering.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include "codegen/AsmEmitter.h"
#include "codegen/Target.h"

namespace rx::codegen {

    namespace {
        // 判断是否是聚合类型（Array 或 Struct）
        bool isAggregateType(const mir::TypePtr& ty) {
            return ty && (ty->kind == mir::TypeKind::Array || ty->kind == mir::TypeKind::Struct);
        }
        // 判断是否是 1 字节类型（I1/I8）
        bool isByteType(const mir::TypePtr& ty) {
            return ty && (ty->kind == mir::TypeKind::I1 || ty->kind == mir::TypeKind::I8);
        }
        // 判断立即数/偏移是否在 12 位有符号范围 [-2048, 2047]
        bool fitsImm12(long long value) {
            return value >= -2048 && value <= 2047;
        }
    }

    MirLowering::MirLowering(AsmEmitter& emitter) : out_(emitter) {}
    // 把 Target::regName 的 const char* 转成 std::string
    std::string MirLowering::regName(int reg) {
        return Target::regName(reg);
    }
    // 降级一个函数的全过程
    void MirLowering::lowerFunction(const mir::Function& fn) {
        // declaration（如 printf/scanf/malloc）直接返回，不输出
        if (fn.declaration) {
            return;
        }
        // 设置 fn_ 为当前函数，localLabelId_ 清零，调用 prepareFunction() 完成所有帧布局/槽分配计算
        fn_ = &fn;
        localLabelId_ = 0;
        prepareFunction();
        // 输出 .globl <name> 和函数标签 <name>:
        out_.globl(fn.name);
        out_.label(fn.name);
        // 输出序言（sp 调整、保存 ra、保存 sret、参数落地）
        emitPrologue();
        // 按 fn.blocks 顺序逐块输出
        for (const auto& block : fn.blocks) {
            lowerBlock(*block);
        }
        // 清空 fn_，避免悬空
        fn_ = nullptr;
    }
    // 函数的"静态规划"，只算不输出
    void MirLowering::prepareFunction() {
        // 一、建立 ValueId → 定义指令 的映射
        // 缓存当前函数和值总数
        const mir::Function& fn = *fn_;
        const std::size_t valueCount = fn.values.size();
        // defining_ 分配 valueCount+1 个槽（下标 0 不用），值初始化为 nullptr
        defining_.assign(valueCount + 1, nullptr);
        // 遍历所有块、所有指令，若指令有结果且在范围内，记录 defining_[result] = &inst
        for (const auto& block : fn.blocks) {
            for (const auto& inst : block->instructions) {
                if (inst.result != 0 && inst.result <= valueCount) {
                    defining_[inst.result] = &inst;
                }
            }
        }
        // 二、计算 outArgSize_
        // 清零
        outArgSize_ = 0;
        // 遍历所有 Call
        for (const auto& block : fn.blocks) {
            for (const auto& inst : block->instructions) {
                if (inst.op != mir::Opcode::Call) {
                    continue;
                }
                // 若调用返回聚合，会多一个隐藏的 sret 参数，hidden = 1
                const std::size_t hidden = isAggregateType(inst.resultType) ? 1 : 0;
                // 总字数 words = 实参个数 + hidden
                const std::size_t words = inst.operands.size() + hidden;
                // 超过 8 个字时，多出的字要走栈，所需字节 (words - 8) * 4，对所有调用取最大值存入 outArgSize_
                if (words > static_cast<std::size_t>(Target::kArgRegs)) {
                    const std::size_t bytes =
                        (words - Target::kArgRegs) * static_cast<std::size_t>(Target::kWordSize);
                    if (bytes > outArgSize_) {
                        outArgSize_ = bytes;
                    }
                }
            }
        }
        // 三、槽分配器 alloc 与固定槽（分配的是当前函数栈帧的全部内容：outgoing 区、sret、ra、参数落地槽、局部变量（alloca）内存、每条指令的结果槽）
        // used 是当前已用帧大小，从 outArgSize_ 开始（保证栈参数区在最底部）
        std::size_t used = outArgSize_;
        // 对齐 used 到 align， 返回旧 used 作为槽偏移， 把 used 加上 size‘
        auto alloc = [&used](std::size_t size, std::size_t align) -> long {
            if (align == 0) {
                align = 1;
            }
            used = Target::alignUp(used, align);
            const long offset = static_cast<long>(used);
            used += size;
            return offset;
        };
        // 若函数返回聚合，分配 4 字节 sretOffset_ 槽保存隐藏返回指针；否则保持 -1
        sretOffset_ = -1;
        if (isAggregateType(fn.returnType)) {
            sretOffset_ = alloc(Target::kWordSize, Target::kWordSize);
        }
        // 分配 4 字节 raOffset_ 槽保存返回地址
        raOffset_ = alloc(Target::kWordSize, Target::kWordSize);
        // 四、给每个值分配槽
        slots_.assign(valueCount + 1, SlotInfo{});
        for (const auto& value : fn.values) {
            if (value.id == 0 || value.id > valueCount) {
                continue;
            }
            // Parameter：标量参数：固定 4 字节槽（即使是 i1/i8，也以 32 位规范形式存）/聚合参数：max(1, sizeOf(ty)) 字节
            if (value.kind == mir::Value::Kind::Parameter) {
                const std::size_t size = Target::isScalar(value.ty) ? static_cast<std::size_t>(Target::kWordSize) : std::max<std::size_t>(1, Target::sizeOf(value.ty));
                slots_[value.id].offset = alloc(size, Target::kWordSize);
                slots_[value.id].isAddress = false;
            } else if (value.kind == mir::Value::Kind::Instruction) { // Instruction：先查 defining_[value.id]，找不到就跳过
                const mir::Instruction* inst = defining_[value.id];
                if (!inst) {
                    continue;
                }
                // Alloca：槽大小是被分配对象的类型 inst->type，isAddress = true，表示"这个值的含义是对象地址"
                if (inst->op == mir::Opcode::Alloca) {
                    const std::size_t size = std::max<std::size_t>(1, Target::sizeOf(inst->type));
                    slots_[value.id].offset = alloc(size, Target::kWordSize);
                    slots_[value.id].isAddress = true;
                } else if (inst->resultType && !mir::isVoid(inst->resultType)) { // 其它有结果且非 void 的指令：标量 4 字节、聚合 sizeOf，isAddress = false（槽里存的是值本身）
                    const std::size_t size = Target::isScalar(inst->resultType) ? static_cast<std::size_t>(Target::kWordSize) : std::max<std::size_t>(1, Target::sizeOf(inst->resultType));
                    slots_[value.id].offset = alloc(size, Target::kWordSize);
                    slots_[value.id].isAddress = false;
                }
            }
        }
        // 五、计算总帧大小（把 used 向上对齐到 Target::kStackAlign（16），存进 frameSize_）
        frameSize_ = static_cast<long>(Target::alignUp(used, static_cast<std::size_t>(Target::kStackAlign)));
    }
    // 断言 id 在合法范围，返回 slots_[id].offset
    long MirLowering::slotOffset(mir::ValueId id) const {
        assert(id > 0 && id < slots_.size());
        return slots_[static_cast<std::size_t>(id)].offset;
    }
    // 返回 函数名 + "." + 块标签（空标签用 "bb"）
    std::string MirLowering::blockLabel(const mir::BasicBlock& block) const {
        return fn_->name + "." + (block.label.empty() ? "bb" : block.label);
    }
    // 返回 .L<函数名>.<自增计数>，用于拷贝循环、select、condBr 的临时标签
    std::string MirLowering::freshLabel() {
        return ".L" + fn_->name + "." + std::to_string(localLabelId_++);
    }
    // 越界/0 返回 nullopt，IntConstant/BoolConstant 返回 intValue，NullConstant 返回 0，其它（参数、指令结果）返回 nullopt
    std::optional<long long> MirLowering::constantInt(mir::ValueId id) const {
        if (id == 0 || id > fn_->values.size()) {
            return std::nullopt;
        }
        const mir::Value& value = fn_->values[id - 1];
        if (value.kind == mir::Value::Kind::IntConstant || value.kind == mir::Value::Kind::BoolConstant) {
            return value.intValue;
        }
        if (value.kind == mir::Value::Kind::NullConstant) {
            return 0;
        }
        return std::nullopt;
    }
    // 立即数与访存辅助
    // load immediate：把一个立即数加载进寄存器， 输出 li rd, <十进制>
    void MirLowering::emitLi(int rd, long long imm) {
        const std::int32_t truncated = static_cast<std::int32_t>(static_cast<std::uint32_t>(imm));
        out_.op("li", regName(rd) + ", " + std::to_string(static_cast<long long>(truncated)));
    }
    // 实现 rd = rs + imm
    void MirLowering::emitAddImm(int rd, int rs, long long imm) {
        if (imm == 0) {
            if (rd != rs) {
                out_.op("mv", regName(rd) + ", " + regName(rs));
            }
            return;
        }
        if (fitsImm12(imm)) {
            out_.op("addi", regName(rd) + ", " + regName(rs) + ", " + std::to_string(imm));
            return;
        }
        emitLi(Target::t6, imm);
        out_.op("add", regName(rd) + ", " + regName(rs) + ", " + regName(Target::t6));
    }
    // mnemonic 为助记符：汇编指令的文本名字，比如 add、lw、sw、beqz
    void MirLowering::emitLoad(int rd, int base, long long offset, const char* mnemonic) {
        if (fitsImm12(offset)) {
            out_.op(mnemonic, regName(rd) + ", " + std::to_string(offset) + "(" + regName(base) + ")");
            return;
        }
        emitLi(Target::t6, offset);
        out_.op("add", regName(Target::t6) + ", " + regName(base) + ", " + regName(Target::t6));
        out_.op(mnemonic, regName(rd) + ", 0(" + regName(Target::t6) + ")");
    }

    void MirLowering::emitStore(int rs, int base, long long offset, const char* mnemonic) {
        if (fitsImm12(offset)) {
            out_.op(mnemonic, regName(rs) + ", " + std::to_string(offset) + "(" + regName(base) + ")");
            return;
        }
        emitLi(Target::t6, offset);
        out_.op("add", regName(Target::t6) + ", " + regName(base) + ", " + regName(Target::t6));
        out_.op(mnemonic, regName(rs) + ", 0(" + regName(Target::t6) + ")");
    }
    // 按字节拷贝 bytes 个字节，从 srcReg 指向地址到 dstReg 指向地址
    void MirLowering::emitCopyImm(int dstReg, int srcReg, std::size_t bytes) {
        if (bytes == 0) {
            return;
        }
        const std::string loop = freshLabel();
        emitLi(Target::t3, static_cast<long long>(bytes));
        emitLi(Target::t0, 0);
        out_.label(loop);
        out_.op("add", regName(Target::t1) + ", " + regName(srcReg) + ", " + regName(Target::t0));
        out_.op("lbu", regName(Target::t1) + ", 0(" + regName(Target::t1) + ")");
        out_.op("add", regName(Target::t2) + ", " + regName(dstReg) + ", " + regName(Target::t0));
        out_.op("sb", regName(Target::t1) + ", 0(" + regName(Target::t2) + ")");
        out_.op("addi", regName(Target::t0) + ", " + regName(Target::t0) + ", 1");
        out_.op("blt", regName(Target::t0) + ", " + regName(Target::t3) + ", " + loop);
    }
    // 把标量值 id 放进物理寄存器 reg
    void MirLowering::materialize(mir::ValueId id, int reg) {
        assert(id > 0 && id <= fn_->values.size());
        const mir::Value& value = fn_->values[id - 1];
        switch (value.kind) {
            case mir::Value::Kind::IntConstant:
            case mir::Value::Kind::BoolConstant:
                emitLi(reg, value.intValue);
                return;
            case mir::Value::Kind::NullConstant:
                emitLi(reg, 0);
                return;
            case mir::Value::Kind::Global:
            case mir::Value::Kind::Function:
                out_.op("la", regName(reg) + ", " + value.symbol);
                return;
            case mir::Value::Kind::Parameter:
                emitLoad(reg, Target::sp, slotOffset(id), "lw");
                return;
            case mir::Value::Kind::Instruction:
                if (slots_[id].isAddress) {
                    emitAddImm(reg, Target::sp, slotOffset(id));
                } else {
                    emitLoad(reg, Target::sp, slotOffset(id), "lw");
                }
                return;
        }
    }
    // 生成函数入口的准备代码，目标是把“调用约定约定的入参位置”转换成“本函数栈槽里的值”，并保存会被破坏的 ra
    void MirLowering::emitPrologue() {
        // 判断函数是否返回聚合（aggRet）；是的话参数整体后移一个字（shift = 1，因为 a0 被隐藏的 sret 指针占用）
        const bool aggRet = isAggregateType(fn_->returnType);
        const int shift = aggRet ? 1 : 0;

        emitAddImm(Target::sp, Target::sp, -frameSize_);
        emitStore(Target::ra, Target::sp, raOffset_, "sw");
        if (aggRet) {
            emitStore(Target::a0, Target::sp, sretOffset_, "sw");
        }
        // 遍历所有 Parameter 值
        for (const auto& value : fn_->values) {
            if (value.kind != mir::Value::Kind::Parameter) {
                continue;
            }
            const int word = static_cast<int>(value.intValue) + shift;
            const long slot = slotOffset(value.id);
            if (Target::isScalar(value.ty)) {
                if (word < Target::kArgRegs) {
                    emitStore(Target::argReg(word), Target::sp, slot, "sw");
                } else {
                    const long incoming = frameSize_ + 4L * static_cast<long>(word - Target::kArgRegs);
                    emitLoad(Target::t0, Target::sp, incoming, "lw");
                    emitStore(Target::t0, Target::sp, slot, "sw");
                }
            } else {
                int srcReg = 0;
                if (word < Target::kArgRegs) {
                    srcReg = Target::argReg(word);
                } else {
                    const long incoming = frameSize_ + 4L * static_cast<long>(word - Target::kArgRegs);
                    emitLoad(Target::t5, Target::sp, incoming, "lw");
                    srcReg = Target::t5;
                }
                emitAddImm(Target::t4, Target::sp, slot);
                emitCopyImm(Target::t4, srcReg, Target::sizeOf(value.ty));
            }
        }
    }
    // 恢复返回地址，恢复栈指针
    void MirLowering::emitEpilogue() {
        emitLoad(Target::ra, Target::sp, raOffset_, "lw");
        emitAddImm(Target::sp, Target::sp, frameSize_);
        out_.op("ret", "");
    }
    // 输出块标签，然后顺序降级块内每条指令
    void MirLowering::lowerBlock(const mir::BasicBlock& block) {
        out_.label(blockLabel(block));
        for (const auto& inst : block.instructions) {
            lowerInstruction(inst);
        }
    }

    void MirLowering::lowerInstruction(const mir::Instruction& inst) {
        using Op = mir::Opcode;
        switch (inst.op) {
            // 不输出任何指令。对象槽在 prepareFunction 已分配好，后续通过 isAddress 取地址
            case Op::Alloca:
                return;
            case Op::Load: {
                const mir::TypePtr& ty = inst.type;
                const long dst = slotOffset(inst.result); //目标槽
                if (isAggregateType(ty)) { // 聚合：把指针操作数物化到 t5，把结果槽地址算到 t4
                    materialize(inst.operands[0], Target::t5);
                    emitAddImm(Target::t4, Target::sp, dst);
                    emitCopyImm(Target::t4, Target::t5, Target::sizeOf(ty));
                } else { // 标量：指针物化到 t0；按类型选 lbu（i1/i8）或 lw；结果读入 t1，再 sw 到结果槽
                    materialize(inst.operands[0], Target::t0);
                    out_.op(isByteType(ty) ? "lbu" : "lw", regName(Target::t1) + ", 0(" + regName(Target::t0) + ")");
                    emitStore(Target::t1, Target::sp, dst, "sw");
                }
                return;
            }
            case Op::Store: {
                const mir::TypePtr& ty = inst.type;
                if (isAggregateType(ty)) { // 聚合：指针物化到 t5（目的），要存的值所在槽地址算到 t4（源）
                    materialize(inst.operands[1], Target::t5);
                    emitAddImm(Target::t4, Target::sp, slotOffset(inst.operands[0]));
                    emitCopyImm(Target::t5, Target::t4, Target::sizeOf(ty));
                } else { // 标量：值物化到 t1，指针物化到 t0，按类型选 sb（i1/i8）或 sw
                    materialize(inst.operands[0], Target::t1);
                    materialize(inst.operands[1], Target::t0);
                    out_.op(isByteType(ty) ? "sb" : "sw", regName(Target::t1) + ", 0(" + regName(Target::t0) + ")");
                }
                return;
            }
            case Op::GetElementPtr:
                lowerGep(inst);
                return;
            // 二元运算组
            // 把各 opcode 映射成助记符
            case Op::Add:
            case Op::Sub:
            case Op::Mul:
            case Op::SDiv:
            case Op::UDiv:
            case Op::SRem:
            case Op::URem:
            case Op::And:
            case Op::Or:
            case Op::Xor:
            case Op::Shl:
            case Op::LShr:
            case Op::AShr: {
                const char* mnemonic = "add";
                switch (inst.op) {
                    case Op::Add: mnemonic = "add"; break;
                    case Op::Sub: mnemonic = "sub"; break;
                    case Op::Mul: mnemonic = "mul"; break;
                    case Op::SDiv: mnemonic = "div"; break;
                    case Op::UDiv: mnemonic = "divu"; break;
                    case Op::SRem: mnemonic = "rem"; break;
                    case Op::URem: mnemonic = "remu"; break;
                    case Op::And: mnemonic = "and"; break;
                    case Op::Or: mnemonic = "or"; break;
                    case Op::Xor: mnemonic = "xor"; break;
                    case Op::Shl: mnemonic = "sll"; break;
                    case Op::LShr: mnemonic = "srl"; break;
                    case Op::AShr: mnemonic = "sra"; break;
                    default: break;
                }
                // 两个操作数物化到 t0/t1，结果写到 t2
                materialize(inst.operands[0], Target::t0);
                materialize(inst.operands[1], Target::t1);
                out_.op(mnemonic, regName(Target::t2) + ", " + regName(Target::t0) + ", " + regName(Target::t1));
                // 把 t2 存回结果槽
                emitStore(Target::t2, Target::sp, slotOffset(inst.result), "sw");
                return;
            }
            case Op::ICmpEq:
            case Op::ICmpNe:
            case Op::ICmpSLt:
            case Op::ICmpULt:
            case Op::ICmpSLe:
            case Op::ICmpULe:
            case Op::ICmpSGt:
            case Op::ICmpUGt:
            case Op::ICmpSGe:
            case Op::ICmpUGe: {
                // 先物化 lhs→t0、rhs→t1，结果放 t2
                materialize(inst.operands[0], Target::t0);
                materialize(inst.operands[1], Target::t1);
                const std::string r = regName(Target::t2);
                const std::string lhs = regName(Target::t0);
                const std::string rhs = regName(Target::t1);
                switch (inst.op) {
                    case Op::ICmpEq:
                        out_.op("xor", r + ", " + lhs + ", " + rhs);
                        out_.op("seqz", r + ", " + r);
                        break;
                    case Op::ICmpNe:
                        out_.op("xor", r + ", " + lhs + ", " + rhs);
                        out_.op("snez", r + ", " + r);
                        break;
                    case Op::ICmpSLt:
                        out_.op("slt", r + ", " + lhs + ", " + rhs);
                        break;
                    case Op::ICmpULt:
                        out_.op("sltu", r + ", " + lhs + ", " + rhs);
                        break;
                    case Op::ICmpSLe:
                        out_.op("slt", r + ", " + rhs + ", " + lhs);
                        out_.op("xori", r + ", " + r + ", 1");
                        break;
                    case Op::ICmpULe:
                        out_.op("sltu", r + ", " + rhs + ", " + lhs);
                        out_.op("xori", r + ", " + r + ", 1");
                        break;
                    case Op::ICmpSGt:
                        out_.op("slt", r + ", " + rhs + ", " + lhs);
                        break;
                    case Op::ICmpUGt:
                        out_.op("sltu", r + ", " + rhs + ", " + lhs);
                        break;
                    case Op::ICmpSGe:
                        out_.op("slt", r + ", " + lhs + ", " + rhs);
                        out_.op("xori", r + ", " + r + ", 1");
                        break;
                    case Op::ICmpUGe:
                        out_.op("sltu", r + ", " + lhs + ", " + rhs);
                        out_.op("xori", r + ", " + r + ", 1");
                        break;
                    default:
                        break;
                }
                // 把 0/1 结果 sw 回槽
                emitStore(Target::t2, Target::sp, slotOffset(inst.result), "sw");
                return;
            }
            case Op::ZExt:
            case Op::Trunc:
            case Op::PtrToInt: {
                // 物化源到 t0
                materialize(inst.operands[0], Target::t0);
                // Trunc 且目标 i1：andi t0,t0,1；目标 i8：andi t0,t0,255
                if (inst.op == Op::Trunc && inst.type) {
                    if (inst.type->kind == mir::TypeKind::I1) {
                        out_.op("andi", regName(Target::t0) + ", " + regName(Target::t0) + ", 1");
                    } else if (inst.type->kind == mir::TypeKind::I8) {
                        out_.op("andi", regName(Target::t0) + ", " + regName(Target::t0) + ", 255");
                    }
                }
                // ZExt 和 PtrToInt 无需处理（我们的规范值本来就零扩展 / 指针就是 32 位位模式）
                // 存回结果槽
                emitStore(Target::t0, Target::sp, slotOffset(inst.result), "sw");
                return;
            }
            case Op::Select: {
                // 物化 cond→t0、true→t1、false→t2
                materialize(inst.operands[0], Target::t0);
                materialize(inst.operands[1], Target::t1);
                materialize(inst.operands[2], Target::t2);
                // 生成两个唯一标签；beqz t0, falseLabel；then 支路 mv t3,t1; j end；false 支路 mv t3,t2；end 后 sw t3 到结果槽
                const std::string falseLabel = freshLabel();
                const std::string endLabel = freshLabel();
                out_.op("beqz", regName(Target::t0) + ", " + falseLabel);
                out_.op("mv", regName(Target::t3) + ", " + regName(Target::t1));
                out_.op("j", endLabel);
                out_.label(falseLabel);
                out_.op("mv", regName(Target::t3) + ", " + regName(Target::t2));
                out_.label(endLabel);
                emitStore(Target::t3, Target::sp, slotOffset(inst.result), "sw");
                return;
            }
            case Op::Call:
                lowerCall(inst);
                return;
            // 无条件 j <目标块标签>
            case Op::Br:
                out_.op("j", blockLabel(*inst.target));
                return;
            case Op::CondBr: {
                // 物化条件到 t0
                materialize(inst.operands[0], Target::t0);
                const std::string falseLabel = freshLabel();
                // beqz t0, falseLabel; j trueTarget; falseLabel: j falseTarget
                out_.op("beqz", regName(Target::t0) + ", " + falseLabel);
                out_.op("j", blockLabel(*inst.trueTarget));
                out_.label(falseLabel);
                out_.op("j", blockLabel(*inst.falseTarget));
                return;
            }
            case Op::Ret: {
                // 返回聚合
                if (isAggregateType(fn_->returnType)) {
                    if (!inst.operands.empty()) {
                        const mir::ValueId value = inst.operands[0];
                        emitLoad(Target::t5, Target::sp, sretOffset_, "lw"); // lw t5, sretOffset(sp) 取返回缓冲区指针
                        emitAddImm(Target::t4, Target::sp, slotOffset(value)); // t4 = sp + 返回值的槽偏移（聚合值所在槽）
                        emitCopyImm(Target::t5, Target::t4, Target::sizeOf(fn_->returnType));
                    }
                } else if (fn_->returnType && !mir::isVoid(fn_->returnType) && !inst.operands.empty()) {
                    materialize(inst.operands[0], Target::a0); // 返回标量且非 void 且有操作数
                }
                emitEpilogue();
                return;
            }
        }
    }
    // 按 LLVM GEP 语义计算地址到 t0
    void MirLowering::lowerGep(const mir::Instruction& inst) {
        // 把 base 指针物化到 t0
        materialize(inst.operands[0], Target::t0);
        mir::TypePtr curTy = inst.type; // 指针指向的当前类型
        for (std::size_t i = 0; i < inst.indices.size(); ++i) {
            const mir::ValueId index = inst.indices[i];
            // 第一个索引：按当前类型大小步进 index * sizeOf(curTy)
            if (i == 0) {
                addScaledOffset(Target::t0, index, Target::sizeOf(curTy));
                continue;
            }
            // 数组索引：偏移 index * sizeOf(element)，然后 curTy = element
            if (curTy && curTy->kind == mir::TypeKind::Array) {
                addScaledOffset(Target::t0, index, Target::sizeOf(curTy->element));
                curTy = curTy->element;
            } else if (curTy && curTy->kind == mir::TypeKind::Struct) { // 结构体字段索引：字段索引必须是常量（constantInt），取不到就返回
                const auto constant = constantInt(index);
                if (!constant.has_value()) {
                    return;
                }
                const auto field = static_cast<std::size_t>(*constant);
                if (field >= curTy->fields.size()) {
                    return;
                }
                emitAddImm(Target::t0, Target::t0,
                           static_cast<long long>(Target::fieldOffset(curTy, field)));
                curTy = curTy->fields[field].second;
            }
        }
        // 把最终地址 t0 存入 GEP 结果槽
        emitStore(Target::t0, Target::sp, slotOffset(inst.result), "sw");
    }
    // 实现 reg += index * elementSize
    void MirLowering::addScaledOffset(int reg, mir::ValueId index, std::size_t elementSize) {
        const auto constant = constantInt(index);
        // 若 index 是编译期常量
        if (constant.has_value()) {
            emitAddImm(reg, reg, (*constant) * static_cast<long long>(elementSize));
            return;
        }
        // 否则把 index 物化到 t1
        materialize(index, Target::t1);
        emitLi(Target::t2, static_cast<long long>(elementSize));
        out_.op("mul", regName(Target::t1) + ", " + regName(Target::t1) + ", " + regName(Target::t2));
        out_.op("add", regName(reg) + ", " + regName(reg) + ", " + regName(Target::t1));
    }

    void MirLowering::lowerCall(const mir::Instruction& inst) {
        // aggRet 判断返回是否聚合；shift = 1 表示有隐藏 sret 占 a0
        const bool aggRet = isAggregateType(inst.resultType);
        const int shift = aggRet ? 1 : 0;
        // 若返回聚合，把结果槽地址算进 a0
        if (aggRet) {
            emitAddImm(Target::a0, Target::sp, slotOffset(inst.result));
        }
        // 逐个实参
        const int argCount = static_cast<int>(inst.operands.size());
        for (int i = 0; i < argCount; ++i) {
            const mir::ValueId arg = inst.operands[static_cast<std::size_t>(i)]; // 取实参 ValueId
            const int word = i + shift; // 它的参数位置 word = i + shift
            const mir::TypePtr& argTy = fn_->values[arg - 1].ty; // 从 fn.values 取该实参的 MIR 类型
            if (word < Target::kArgRegs) {
                const int r = Target::argReg(word); // 目标物理寄存器 r = a0..a7
                if (Target::isScalar(argTy)) {
                    materialize(arg, r);
                } else {
                    emitAddImm(r, Target::sp, slotOffset(arg));
                }
            } else {
                const long storeOff = 4L * static_cast<long>(word - Target::kArgRegs); // 栈上偏移 storeOff = 4*(word-8)
                if (Target::isScalar(argTy)) {
                    materialize(arg, Target::t0);
                } else {
                    emitAddImm(Target::t0, Target::sp, slotOffset(arg));
                }
                emitStore(Target::t0, Target::sp, storeOff, "sw");
            }
        }
        // 输出 call <callee>
        out_.op("call", inst.callee);
        // 若有返回值且是标量，a0 里是返回值，sw 回调用结果槽；聚合返回值已由被调方通过 sret 直接写进结果槽，无需再存
        if (inst.result != 0 && Target::isScalar(inst.resultType)) {
            emitStore(Target::a0, Target::sp, slotOffset(inst.result), "sw");
        }
    }

}