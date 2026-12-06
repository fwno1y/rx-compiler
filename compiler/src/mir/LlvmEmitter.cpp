#include "mir/LlvmEmitter.h"
#include <string>

namespace rx::mir {
    std::string LlvmEmitter::typeName(const TypePtr& ty) const {
        if (!ty) {
            return "void";
        }
        switch (ty->kind) {
            case TypeKind::Void:
                return "void";
            case TypeKind::I1:
                return "i1";
            case TypeKind::I8:
                return "i8";
            case TypeKind::I32:
                return "i32";
            case TypeKind::Ptr:
                return "ptr";
            case TypeKind::Array:
                return "[" + std::to_string(ty->count) + " x " + typeName(ty->element) + "]";
            case TypeKind::Struct:
                return "%struct." + ty->name;
        }
        return "void";
    }

    std::string LlvmEmitter::valueName(const Function& fn, ValueId id) const {
        if (id == 0) {
            return "0";
        }
        const Value& value = fn.values.at(id - 1);
        switch (value.kind) {
            case Value::Kind::Instruction:
                return "%t" + std::to_string(id);
            case Value::Kind::Parameter:
                return "%a" + std::to_string(value.intValue);
            case Value::Kind::IntConstant:
                return std::to_string(value.intValue);
            case Value::Kind::BoolConstant:
                return value.intValue ? "true" : "false";
            case Value::Kind::NullConstant:
                return "null";
            case Value::Kind::Global:
            case Value::Kind::Function:
                return "@" + value.symbol;
        }
        return "0";
    }

    TypePtr LlvmEmitter::valueType(const Function& fn, ValueId id) const {
        if (id == 0 || id > fn.values.size()) {
            return nullptr;
        }
        return fn.values.at(id - 1).ty;
    }

    void LlvmEmitter::emitStructTypes(const Module& module) {
        for (const auto& name : module.structOrder) {
            auto it = module.structTypes.find(name);
            if (it == module.structTypes.end()) {
                continue;
            }
            const TypePtr& ty = it->second;

            out_ << "%struct." << name << " = type { ";
            for (std::size_t i = 0; i < ty->fields.size(); ++i) {
                if (i) {
                    out_ << ", ";
                }
                out_ << typeName(ty->fields[i].second);
            }
            out_ << " }\n";
        }
        if (!module.structOrder.empty()) {
            out_ << "\n";
        }
    }

    void LlvmEmitter::emitGlobals(const Module& module) {
        for (const auto& global : module.globals) {
            out_ << "@" << global->name << " = ";
            if (global->constant) {
                out_ << "private unnamed_addr constant ";
            } else {
                out_ << "global ";
            }
            out_ << typeName(global->type) << " " << global->initializer << "\n";
        }
        if (!module.globals.empty()) {
            out_ << "\n";
        }
    }

    void LlvmEmitter::emitModule(const Module& module) {
        out_ << "; ModuleID = 'mir'\n";
        out_ << "source_filename = \"rx-mir\"\n\n";

        emitStructTypes(module);
        emitGlobals(module);

        for (const auto& fn : module.functions) {
            emitFunction(*fn);
        }
    }

    void LlvmEmitter::emitFunction(const Function& fn) {
        std::string params;
        for (std::size_t i = 0; i < fn.params.size(); ++i) {
            if (i) {
                params += ", ";
            }
            params += typeName(fn.params[i].ty) + " %a" + std::to_string(i);
        }
        if (fn.varargs) {
            if (!params.empty()) {
                params += ", ";
            }
            params += "...";
        }
        if (fn.declaration) {
            out_ << "declare " << typeName(fn.returnType) << " @" << fn.name << "(" << params << ")\n\n";
            return;
        }
        out_ << "define " << typeName(fn.returnType) << " @" << fn.name << "(" << params << ") {\n";
        for (const auto& block : fn.blocks) {
            emitBlock(fn, *block);
        }
        out_ << "}\n\n"; // 两个空行分隔下一个declare/define
    }

    void LlvmEmitter::emitBlock(const Function& fn, const BasicBlock& block) {
        out_ << (block.label.empty() ? "bb" : block.label) << ":\n";
        for (const auto& inst : block.instructions) {
            emitInstruction(fn, inst);
        }
    }

    void LlvmEmitter::emitInstruction(const Function& fn, const Instruction& inst) {
        const std::string result = inst.result ? "%t" + std::to_string(inst.result) : "";

        switch (inst.op) {
            case Opcode::Alloca:
                out_ << "  " << result << " = alloca " << typeName(inst.type) << "\n";
                return;
            case Opcode::Load:
                out_ << "  " << result << " = load " << typeName(inst.type) << ", ptr " << valueName(fn, inst.operands[0]) << "\n";
                return;
            case Opcode::Store:
                out_ << "  store " << typeName(inst.type) << " " << valueName(fn, inst.operands[0]) << ", ptr " << valueName(fn, inst.operands[1]) << "\n";
                return;
            case Opcode::GetElementPtr: {
                out_ << "  " << result << " = getelementptr inbounds " << typeName(inst.type) << ", ptr " << valueName(fn, inst.operands[0]);
                for (ValueId index : inst.indices) {
                    out_ << ", i32 " << valueName(fn, index);
                }
                out_ << "\n";
                return;
            }
            case Opcode::Add:
            case Opcode::Sub:
            case Opcode::Mul:
            case Opcode::SDiv:
            case Opcode::UDiv:
            case Opcode::SRem:
            case Opcode::URem:
            case Opcode::And:
            case Opcode::Or:
            case Opcode::Xor:
            case Opcode::Shl:
            case Opcode::LShr:
            case Opcode::AShr: {
                const char* op = "";
                switch (inst.op) {
                    case Opcode::Add: op = "add"; break;
                    case Opcode::Sub: op = "sub"; break;
                    case Opcode::Mul: op = "mul"; break;
                    case Opcode::SDiv: op = "sdiv"; break;
                    case Opcode::UDiv: op = "udiv"; break;
                    case Opcode::SRem: op = "srem"; break;
                    case Opcode::URem: op = "urem"; break;
                    case Opcode::And: op = "and"; break;
                    case Opcode::Or: op = "or"; break;
                    case Opcode::Xor: op = "xor"; break;
                    case Opcode::Shl: op = "shl"; break;
                    case Opcode::LShr: op = "lshr"; break;
                    case Opcode::AShr: op = "ashr"; break;
                    default: break;
                }
                out_ << "  " << result << " = " << op << " " << typeName(inst.type) << " " << valueName(fn, inst.operands[0]) << ", " << valueName(fn, inst.operands[1]) << "\n";
                return;
            }
            case Opcode::ICmpEq:
            case Opcode::ICmpNe:
            case Opcode::ICmpSLt:
            case Opcode::ICmpULt:
            case Opcode::ICmpSLe:
            case Opcode::ICmpULe:
            case Opcode::ICmpSGt:
            case Opcode::ICmpUGt:
            case Opcode::ICmpSGe:
            case Opcode::ICmpUGe: {
                const char* pred = "";
                switch (inst.op) {
                    case Opcode::ICmpEq: pred = "eq"; break;
                    case Opcode::ICmpNe: pred = "ne"; break;
                    case Opcode::ICmpSLt: pred = "slt"; break;
                    case Opcode::ICmpULt: pred = "ult"; break;
                    case Opcode::ICmpSLe: pred = "sle"; break;
                    case Opcode::ICmpULe: pred = "ule"; break;
                    case Opcode::ICmpSGt: pred = "sgt"; break;
                    case Opcode::ICmpUGt: pred = "ugt"; break;
                    case Opcode::ICmpSGe: pred = "sge"; break;
                    case Opcode::ICmpUGe: pred = "uge"; break;
                    default: break;
                }
                out_ << "  " << result << " = icmp " << pred << " " << typeName(inst.type) << " " << valueName(fn, inst.operands[0]) << ", " << valueName(fn, inst.operands[1]) << "\n";
                return;
            }
            case Opcode::ZExt:
            case Opcode::Trunc:
            case Opcode::PtrToInt: {
                const char* op = inst.op == Opcode::ZExt ? "zext" : inst.op == Opcode::Trunc ? "trunc" : "ptrtoint";
                TypePtr sourceTy = inst.sourceType;
                if (!sourceTy && !inst.operands.empty()) {
                    sourceTy = valueType(fn, inst.operands[0]);
                }
                out_ << "  " << result << " = " << op << " " << typeName(sourceTy) << " " << valueName(fn, inst.operands[0]) << " to " << typeName(inst.type) << "\n";
                return;
            }
            case Opcode::Select: {
                out_ << "  " << result << " = select i1 " << valueName(fn, inst.operands[0]) << ", " << typeName(inst.type) << " " << valueName(fn, inst.operands[1]) << ", " << typeName(inst.type) << " " << valueName(fn, inst.operands[2]) << "\n";
                return;
            }
            case Opcode::Call: {
                out_ << "  ";
                if (inst.resultType && !isVoid(inst.resultType)) {
                    out_ << result << " = ";
                }
                out_ << "call " << typeName(inst.type) << " @" << inst.callee << "(";
                for (std::size_t i = 0; i < inst.operands.size(); ++i) {
                    if (i) {
                        out_ << ", ";
                    }
                    out_ << typeName(valueType(fn, inst.operands[i])) << " " << valueName(fn, inst.operands[i]);
                }
                out_ << ")\n";
                return;
            }
            case Opcode::Br:
                out_ << "  br label %" << inst.target->label << "\n";
                return;
            case Opcode::CondBr:
                out_ << "  br i1 " << valueName(fn, inst.operands[0]) << ", label %" << inst.trueTarget->label << ", label %" << inst.falseTarget->label << "\n";
                return;
            case Opcode::Ret:
                if (!inst.type || isVoid(inst.type) || inst.operands.empty()) {
                    out_ << "  ret void\n";
                } else {
                    out_ << "  ret " << typeName(inst.type) << " " << valueName(fn, inst.operands[0]) << "\n";
                }
                return;
        }
    }
} // namespace rx::mir
