#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rx::mir {
    // 类型
    enum class TypeKind {
        Void,
        I1,
        I8,
        I32,
        Ptr,
        Array,
        Struct,
    };

    struct Type;
    using TypePtr = std::shared_ptr<Type>;
    struct Type {
        TypeKind kind = TypeKind::Void;
        // Array
        TypePtr element;
        std::size_t count = 0;
        // Struct
        std::string name;
        std::vector<std::pair<std::string, TypePtr>> fields;
    };

    TypePtr voidTy();
    TypePtr i1Ty();
    TypePtr i8Ty();
    TypePtr i32Ty();
    TypePtr ptrTy();
    TypePtr arrayTy(TypePtr element, std::size_t count);
    TypePtr structTy(const std::string& name);

    bool isVoid(const TypePtr& ty);
    bool isI1(const TypePtr& ty);
    bool isI8(const TypePtr& ty);
    bool isI32(const TypePtr& ty);
    bool isPtr(const TypePtr& ty);
    bool isArray(const TypePtr& ty);
    bool isStruct(const TypePtr& ty);

    // 值和指令
    using ValueId = std::uint32_t;
    struct BasicBlock;

    struct Value {
        enum class Kind {
            Instruction,
            Parameter,
            IntConstant,
            BoolConstant,
            NullConstant,
            Global,
            Function,
        };
        ValueId id = 0; // 编号
        TypePtr ty;
        Kind kind = Kind::Instruction;
        long long intValue = 0; // 常量值 / 参数序号
        std::string symbol; // 全局名 / 函数名 / 格式串
    };

    enum class Opcode {
        Alloca,
        Load,
        Store,
        GetElementPtr,

        Add,
        Sub,
        Mul,
        SDiv,
        UDiv,
        SRem,
        URem,
        And,
        Or,
        Xor,
        Shl,
        LShr,
        AShr,

        ICmpEq,
        ICmpNe,
        ICmpSLt,
        ICmpULt,
        ICmpSLe,
        ICmpULe,
        ICmpSGt,
        ICmpUGt,
        ICmpSGe,
        ICmpUGe,

        ZExt,
        Trunc,
        PtrToInt,
        Select,

        Call,
        Br,
        CondBr,
        Ret,
    };

    struct Instruction {
        Opcode op = Opcode::Alloca;
        // 运算/操作类型；Alloca 时是被分配的类型；Store 时是被存储的类型；
        // ICmp 时是操作数类型。
        TypePtr type;
        // 指令结果类型；不产生值的指令为 nullptr
        TypePtr resultType;
        // Cast 的源类型
        TypePtr sourceType;
        // 指令定义的值，结果 ValueId
        ValueId result = 0;
        // 引用其他值（操作数）
        std::vector<ValueId> operands;
        // GEP 的索引值
        std::vector<ValueId> indices;
        // Call 被调用的函数
        std::string callee;
        // 分支目标
        BasicBlock* target = nullptr; // Br
        BasicBlock* trueTarget = nullptr; // CondBr
        BasicBlock* falseTarget = nullptr;
    };

    // BasicBlock / Function
    struct BasicBlock {
        std::string label;
        std::vector<Instruction> instructions;
        bool terminated = false; // 是否终结
        // CFG 的前驱/后继
        std::vector<BasicBlock*> predecessors;
        std::vector<BasicBlock*> successors;
    };

    struct Parameter {
        TypePtr ty;
        std::string name;
    };

    struct Function {
        std::string name;
        TypePtr returnType;
        std::vector<Parameter> params;

        std::vector<std::unique_ptr<BasicBlock>> blocks; // 该函数所有基本块
        BasicBlock* entry = nullptr; // 入口块指针，指向第一个创建的块

        bool declaration = false; // 是否是声明
        bool varargs = false; // printf/scanf等可变参数函数

        std::vector<Value> values; // 该函数内所有“值定义”，ValueId 从 1 开始；values[id - 1]
        ValueId nextValueId = 1; // 下一个可分配的编号，单调递增，保证 ValueId 唯一
    };

    // Global / Module
    struct Global {
        std::string name;
        TypePtr type;
        bool constant = true;
        std::string initializer; // LLVM 常量初始化文本，例如 c"%d\00"
    };

    struct Module {
        std::unordered_map<std::string, TypePtr> structTypes; // 结构体名 → TypePtr
        std::vector<std::string> structOrder; // 结构体的输出顺序（保证依赖先定义）

        std::vector<std::unique_ptr<Global>> globals; // 全局变量/常量
        std::vector<std::unique_ptr<Function>> functions; // 函数定义 + 外部声明

        // 若不存在则建一个 %struct.X 类型并登记到 structOrder，返回它
        TypePtr declareStruct(const std::string& name);
        // 先 declareStruct，再填 fields，并把该名字移到 structOrder 末尾，保证“内联依赖先输出”
        void defineStruct(const std::string& name, std::vector<std::pair<std::string, TypePtr>> fields);
        Global* createGlobal(const std::string& name, TypePtr type, bool constant, std::string initializer);
        Function* createFunction(const std::string& name, TypePtr returnType, std::vector<Parameter> params);
        Function* createDeclaration(const std::string& name, TypePtr returnType, std::vector<Parameter> params);
    };

    // Builder
    // 把对应的 Instruction 追加到当前基本块，并把产生的值登记进当前函数的值表
    class Builder {
    public:
        explicit Builder(Module& module) : module_(module) {}
        Module& module() {
            return module_;
        }
        Function* createFunction(const std::string& name, TypePtr returnType, std::vector<Parameter> params);
        BasicBlock* createBlock(Function& fn, const std::string& label);
        // 切换“当前函数”，同时把插入点 block_ 清空
        void setFunction(Function* fn);
        // 设置后续指令要插入的块
        void setInsertPoint(BasicBlock* block);
        // 查询当前函数 / 当前插入点
        Function* function() const {
            return fn_;
        }
        BasicBlock* currentBlock() const {
            return block_;
        }
        // 判断当前是否“不可再发指令”
        bool terminated() const {
            return !block_ || block_->terminated;
        }
        // 值构造
        ValueId parameter(TypePtr ty, int index);
        ValueId intConstant(TypePtr ty, long long value);
        ValueId boolConstant(bool value);
        ValueId nullConstant(TypePtr ty);
        ValueId globalAddress(const Global* global);
        // 指令构造
        ValueId alloca(TypePtr ty);
        ValueId load(TypePtr ty, ValueId ptr);
        void store(ValueId value, ValueId ptr, TypePtr valueTy);

        ValueId gep(TypePtr elementTy, ValueId base, const std::vector<ValueId>& indices);

        ValueId binary(Opcode op, TypePtr ty, ValueId lhs, ValueId rhs);
        ValueId icmp(Opcode op, TypePtr operandTy, ValueId lhs, ValueId rhs);
        ValueId cast(Opcode op, TypePtr sourceTy, TypePtr targetTy, ValueId value);
        ValueId select(ValueId condition, ValueId trueValue, ValueId falseValue,
                       TypePtr ty);
        ValueId call(TypePtr returnTy, const std::string& callee,
                     const std::vector<ValueId>& args);

        void br(BasicBlock* target);
        void condBr(ValueId condition, BasicBlock* trueBB, BasicBlock* falseBB);
        void ret(ValueId value);
        void retVoid();

    private:
        ValueId addValue(TypePtr ty, Value::Kind kind); // 分配值编号
        ValueId emit(Instruction inst); // 追加指令

        Module& module_;
        Function* fn_ = nullptr; // 当前函数
        BasicBlock* block_ = nullptr; // 当前插入点（基本块）
    };
} // namespace rx::mir
