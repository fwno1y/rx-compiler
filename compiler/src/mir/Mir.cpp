#include "mir/Mir.h"
#include <algorithm>
#include <cassert>
#include <utility>

namespace rx::mir {
    TypePtr voidTy() {
        auto t = std::make_shared<Type>();
        t->kind = TypeKind::Void;
        return t;
    }

    TypePtr i1Ty() {
        auto t = std::make_shared<Type>();
        t->kind = TypeKind::I1;
        return t;
    }

    TypePtr i8Ty() {
        auto t = std::make_shared<Type>();
        t->kind = TypeKind::I8;
        return t;
    }

    TypePtr i32Ty() {
        auto t = std::make_shared<Type>();
        t->kind = TypeKind::I32;
        return t;
    }

    TypePtr ptrTy() {
        auto t = std::make_shared<Type>();
        t->kind = TypeKind::Ptr;
        return t;
    }

    TypePtr arrayTy(TypePtr element, std::size_t count) {
        auto t = std::make_shared<Type>();
        t->kind = TypeKind::Array;
        t->element = std::move(element);
        t->count = count;
        return t;
    }

    TypePtr structTy(const std::string& name) {
        auto t = std::make_shared<Type>();
        t->kind = TypeKind::Struct;
        t->name = name;
        return t;
    }

    bool isVoid(const TypePtr& ty) {
        return ty && ty->kind == TypeKind::Void;
    }

    bool isI1(const TypePtr& ty) {
        return ty && ty->kind == TypeKind::I1;
    }

    bool isI8(const TypePtr& ty) {
        return ty && ty->kind == TypeKind::I8;
    }

    bool isI32(const TypePtr& ty) {
        return ty && ty->kind == TypeKind::I32;
    }

    bool isPtr(const TypePtr& ty) {
        return ty && ty->kind == TypeKind::Ptr;
    }

    bool isArray(const TypePtr& ty) {
        return ty && ty->kind == TypeKind::Array;
    }

    bool isStruct(const TypePtr& ty) {
        return ty && ty->kind == TypeKind::Struct;
    }
    // 声明/获取一个结构体类型，保证同名只对应一个 Type 对象
    TypePtr Module::declareStruct(const std::string& name) {
        auto it = structTypes.find(name);
        if (it != structTypes.end()) {
            return it->second;
        }
        auto ty = structTy(name);
        structTypes[name] = ty;
        structOrder.push_back(name);
        return ty;
    }
    // 定义结构体的字段列表，并调整打印顺序
    void Module::defineStruct(const std::string& name, std::vector<std::pair<std::string, TypePtr>> fields) {
        auto ty = declareStruct(name);
        ty->fields = std::move(fields);
        // 把当前 struct 移到定义顺序末尾，保证内联依赖先输出。
        auto it = std::find(structOrder.begin(), structOrder.end(), name);
        if (it != structOrder.end()) {
            structOrder.erase(it);
            structOrder.push_back(name);
        }
    }
    // 创建一个全局变量/常量并加入模块
    Global* Module::createGlobal(const std::string& name, TypePtr type, bool constant, std::string initializer) {
        auto global = std::make_unique<Global>();
        global->name = name;
        global->type = std::move(type);
        global->constant = constant;
        global->initializer = std::move(initializer);
        auto* raw = global.get();
        globals.push_back(std::move(global));
        return raw;
    }
    // 创建一个函数定义并加入模块
    Function* Module::createFunction(const std::string& name, TypePtr returnType, std::vector<Parameter> params) {
        auto fn = std::make_unique<Function>();
        fn->name = name;
        fn->returnType = std::move(returnType);
        fn->params = std::move(params);
        auto* raw = fn.get();
        functions.push_back(std::move(fn));
        return raw;
    }
    // 创建外部函数声明
    Function* Module::createDeclaration(const std::string& name, TypePtr returnType, std::vector<Parameter> params) {
        auto* fn = createFunction(name, std::move(returnType), std::move(params));
        fn->declaration = true;
        return fn;
    }
    // 便捷转发到 module_.createFunction
    Function* Builder::createFunction(const std::string& name, TypePtr returnType, std::vector<Parameter> params) {
        return module_.createFunction(name, std::move(returnType), std::move(params));
    }
    // 给函数新建基本块
    BasicBlock* Builder::createBlock(Function& fn, const std::string& label) {
        auto block = std::make_unique<BasicBlock>();
        block->label = label;
        auto* raw = block.get();
        fn.blocks.push_back(std::move(block));
        if (!fn.entry) {
            fn.entry = raw;
        }
        return raw;
    }
    // 切换当前函数
    void Builder::setFunction(Function* fn) {
        fn_ = fn;
        block_ = nullptr;
    }
    // 设置后续指令插入的基本块
    void Builder::setInsertPoint(BasicBlock* block) {
        block_ = block;
        if (block_ && fn_ && !fn_->entry) {
            fn_->entry = block_;
        }
    }
    // 在当前函数值表里新建一个值定义，分配唯一编号
    ValueId Builder::addValue(TypePtr ty, Value::Kind kind) {
        assert(fn_);
        Value value;
        value.id = fn_->nextValueId++;
        value.ty = std::move(ty);
        value.kind = kind;
        fn_->values.push_back(std::move(value));
        return fn_->values.back().id;
    }
    // 把一条指令追加到当前块，必要时分配结果值
    ValueId Builder::emit(Instruction inst) {
        assert(fn_);
        assert(block_);
        assert(!block_->terminated);
        ValueId result = 0;
        if (inst.resultType && !isVoid(inst.resultType)) {
            result = addValue(inst.resultType, Value::Kind::Instruction);
        }
        inst.result = result;
        block_->instructions.push_back(std::move(inst));
        return result;
    }
    // 为函数第 index 个参数建 SSA 值
    ValueId Builder::parameter(TypePtr ty, int index) {
        ValueId id = addValue(std::move(ty), Value::Kind::Parameter);
        fn_->values.back().intValue = index;
        return id;
    }
    // 建整型常量值
    ValueId Builder::intConstant(TypePtr ty, long long value) {
        ValueId id = addValue(std::move(ty), Value::Kind::IntConstant);
        fn_->values.back().intValue = value;
        return id;
    }
    // 建 i1 布尔常量
    ValueId Builder::boolConstant(bool value) {
        ValueId id = addValue(i1Ty(), Value::Kind::BoolConstant);
        fn_->values.back().intValue = value ? 1 : 0;
        return id;
    }
    // 建空指针常量
    ValueId Builder::nullConstant(TypePtr ty) {
        return addValue(std::move(ty), Value::Kind::NullConstant);
    }
    // 建“全局符号地址”值
    ValueId Builder::globalAddress(const Global* global) {
        ValueId id = addValue(ptrTy(), Value::Kind::Global);
        fn_->values.back().symbol = global->name;
        return id;
    }
    // 栈分配
    ValueId Builder::alloca(TypePtr ty) {
        Instruction inst;
        inst.op = Opcode::Alloca;
        inst.type = ty;
        inst.resultType = ptrTy();
        return emit(std::move(inst));
    }
    // 从内存读值
    ValueId Builder::load(TypePtr ty, ValueId ptr) {
        Instruction inst;
        inst.op = Opcode::Load;
        inst.type = ty;
        inst.resultType = ty;
        inst.operands = { ptr };
        return emit(std::move(inst));
    }
    // 写内存
    void Builder::store(ValueId value, ValueId ptr, TypePtr valueTy) {
        Instruction inst;
        inst.op = Opcode::Store;
        inst.type = std::move(valueTy);
        inst.operands = { value, ptr };
        emit(std::move(inst));
    }
    // 算元素/字段地址
    ValueId Builder::gep(TypePtr elementTy, ValueId base, const std::vector<ValueId>& indices) {
        Instruction inst;
        inst.op = Opcode::GetElementPtr;
        inst.type = std::move(elementTy);
        inst.resultType = ptrTy();
        inst.operands = { base };
        inst.indices = indices;
        return emit(std::move(inst));
    }
    // 通用二元运算（算术/位/移位）
    ValueId Builder::binary(Opcode op, TypePtr ty, ValueId lhs, ValueId rhs) {
        Instruction inst;
        inst.op = op;
        inst.type = ty;
        inst.resultType = ty;
        inst.operands = { lhs, rhs };
        return emit(std::move(inst));
    }
    // 整数比较
    ValueId Builder::icmp(Opcode op, TypePtr operandTy, ValueId lhs, ValueId rhs) {
        Instruction inst;
        inst.op = op;
        inst.type = std::move(operandTy);
        inst.resultType = i1Ty();
        inst.operands = { lhs, rhs };
        return emit(std::move(inst));
    }
    // 类型转换
    ValueId Builder::cast(Opcode op, TypePtr sourceTy, TypePtr targetTy, ValueId value) {
        Instruction inst;
        inst.op = op;
        inst.type = targetTy;
        inst.resultType = targetTy;
        inst.sourceType = std::move(sourceTy);
        inst.operands = { value };
        return emit(std::move(inst));
    }
    // 三目选择 cond ? t : f（无分支）
    ValueId Builder::select(ValueId condition, ValueId trueValue, ValueId falseValue, TypePtr ty) {
        Instruction inst;
        inst.op = Opcode::Select;
        inst.type = ty;
        inst.resultType = ty;
        inst.operands = {condition, trueValue, falseValue};
        return emit(std::move(inst));
    }
    // 发函数调用
    ValueId Builder::call(TypePtr returnTy, const std::string& callee, const std::vector<ValueId>& args) {
        Instruction inst;
        inst.op = Opcode::Call;
        inst.type = returnTy;
        inst.resultType = isVoid(returnTy) ? nullptr : returnTy;
        inst.callee = callee;
        inst.operands = args;
        return emit(std::move(inst));
    }
    // 无条件跳转
    void Builder::br(BasicBlock* target) {
        Instruction inst;
        inst.op = Opcode::Br;
        inst.target = target;
        emit(std::move(inst));
        block_->terminated = true;
        if (target) {
            block_->successors.push_back(target);
            target->predecessors.push_back(block_);
        }
    }
    // 条件分支
    void Builder::condBr(ValueId condition, BasicBlock* trueBB, BasicBlock* falseBB) {
        Instruction inst;
        inst.op = Opcode::CondBr;
        inst.type = i1Ty();
        inst.operands = { condition };
        inst.trueTarget = trueBB;
        inst.falseTarget = falseBB;
        emit(std::move(inst));
        block_->terminated = true;
        if (trueBB) {
            block_->successors.push_back(trueBB);
            trueBB->predecessors.push_back(block_);
        }
        if (falseBB) {
            block_->successors.push_back(falseBB);
            falseBB->predecessors.push_back(block_);
        }
    }
    // 返回值并结束块
    void Builder::ret(ValueId value) {
        Instruction inst;
        inst.op = Opcode::Ret;
        inst.operands = { value };
        if (fn_ && value > 0 && value <= fn_->values.size()) {
            inst.type = fn_->values[value - 1].ty;
        }
        emit(std::move(inst));
        block_->terminated = true;
    }
    // ret void
    void Builder::retVoid() {
        Instruction inst;
        inst.op = Opcode::Ret;
        inst.type = voidTy();
        emit(std::move(inst));
        block_->terminated = true;
    }
} // namespace rx::mir
