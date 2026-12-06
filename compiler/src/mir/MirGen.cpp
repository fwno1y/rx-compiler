#include "mir/MirGen.h"
#include <algorithm>
#include <cctype>
#include <string>
#include <utility>

namespace rx::mirgen {
    namespace {
        // 把 Rx 整数字面量文本转成 long long
        long long parseInt(const std::string& text) {
            std::string s = text;
            s.erase(std::remove(s.begin(), s.end(), '_'), s.end());
            int base = 10;
            std::size_t i = 0;
            if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
                base = 16;
                i = 2;
            } else if (s.size() >= 2 && s[0] == '0' && (s[1] == 'o' || s[1] == 'O')) {
                base = 8;
                i = 2;
            } else if (s.size() >= 2 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
                base = 2;
                i = 2;
            }
            auto valid = [base](char c) {
                if (base == 16) return std::isxdigit(static_cast<unsigned char>(c)) != 0;
                if (base == 8) return c >= '0' && c <= '7';
                if (base == 2) return c == '0' || c == '1';
                return c >= '0' && c <= '9';
            };

            std::size_t end = i;
            while (end < s.size() && valid(s[end])) {
                ++end;
            }
            if (end == i) {
                return 0;
            }
            std::string digits = s.substr(i, end - i);
            try {
                return std::stoll(digits, nullptr, base);
            } catch (...) {
                return 0;
            }
        }
    } // namespace
    // 基础工具函数
    // 生成唯一基本块标签
    std::string MirGen::freshLabel(const std::string& base) {
        return base + std::to_string(label_++);
    }
    // 把 Sema 类型翻译成 MIR 类型
    mir::TypePtr MirGen::mirType(const sema::TyPtr& ty) {
        if (!ty) {
            return mir::voidTy();
        }
        switch (ty->kind) {
            case sema::Ty::Kind::Unit:
            case sema::Ty::Kind::Never:
                return mir::voidTy();
            case sema::Ty::Kind::Bool:
                return mir::i1Ty();
            case sema::Ty::Kind::Int:
                return mir::i32Ty();
            case sema::Ty::Kind::Ref:
            case sema::Ty::Kind::Box:
            case sema::Ty::Kind::Vec:
            case sema::Ty::Kind::Fn:
                return mir::ptrTy();
            case sema::Ty::Kind::Array:
                return mir::arrayTy(mirType(ty->element), ty->len);
            case sema::Ty::Kind::Struct: {
                ensureStructType(ty->name);
                auto it = module_.structTypes.find(ty->name);
                if (it != module_.structTypes.end()) {
                    return it->second;
                }
                return module_.declareStruct(ty->name);
            }
            case sema::Ty::Kind::Error:
                return mir::i32Ty();
        }
        return mir::i32Ty();
    }
    // 按需定义 %struct.Name
    void MirGen::ensureStructType(const std::string& name) {
        if (definedStructs_.count(name)) {
            return;
        }
        const sema::StructInfo* info = sema_.symbols().findStruct(name);
        if (!info || !info->def) {
            return;
        }
        // 先标记，避免非法内联递归；合法程序里 Sema 已拒绝内联环。
        definedStructs_.insert(name);
        std::vector<std::pair<std::string, mir::TypePtr>> fields;
        for (const auto& fname : info->fieldOrder) {
            auto it = info->fieldTypes.find(fname);
            if (it == info->fieldTypes.end() || !it->second) {
                continue;
            }
            fields.push_back({fname, mirType(it->second)});
        }
        module_.defineStruct(name, std::move(fields));
    }
    // Ty::Int 且名字以 u 开头（u32/usize）→ true
    bool MirGen::isUnsigned(const sema::TyPtr& ty) {
        return ty && ty->kind == sema::Ty::Kind::Int &&
               !ty->name.empty() && ty->name[0] == 'u';
    }
    // 从 scopes_ 最内层向外查找 Local*，处理局部变量遮蔽
    MirGen::Local* MirGen::lookupLocal(const std::string& name) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto found = it->find(name);
            if (found != it->end()) {
                return &found->second;
            }
        }
        return nullptr;
    }
    // 整个模块的生成入口
    mir::Module MirGen::emit(const ast::Crate& crate) {
        auto i8 = mir::i8Ty();
        // 创建 3 条格式串全局
        fmtNl_ = module_.createGlobal("fmt_i32_nl", mir::arrayTy(i8, 4), true, "c\"%d\\0A\\00\"");
        fmtPlain_ = module_.createGlobal("fmt_i32", mir::arrayTy(i8, 3), true, "c\"%d\\00\"");
        fmtIn_ = module_.createGlobal("fmt_i32_in", mir::arrayTy(i8, 3), true, "c\"%d\\00\"");
        // 声明运行时函数
        auto* printfFn = module_.createDeclaration("printf", mir::i32Ty(), {{mir::ptrTy(), "fmt"}});
        printfFn->varargs = true;
        auto* scanfFn = module_.createDeclaration("scanf", mir::i32Ty(), {{mir::ptrTy(), "fmt"}});
        scanfFn->varargs = true;
        module_.createDeclaration("malloc", mir::ptrTy(), {{mir::i32Ty(), "size"}});
        module_.createDeclaration("realloc", mir::ptrTy(), {{mir::ptrTy(), "ptr"}, {mir::i32Ty(), "size"}});
        module_.createDeclaration("memmove", mir::ptrTy(), {{mir::ptrTy(), "dst"}, {mir::ptrTy(), "src"}, {mir::i32Ty(), "n"}});
        // 定义 VecHeader = { ptr data, i32 len, i32 cap }，缓存到 vecHeaderTy_
        module_.defineStruct("VecHeader", {{"data", mir::ptrTy()}, {"len", mir::i32Ty()}, {"cap", mir::i32Ty()}});
        vecHeaderTy_ = module_.structTypes["VecHeader"];
        // 对所有用户 struct 调 ensureStructType
        for (const auto& entry : sema_.symbols().structs()) {
            ensureStructType(entry.first);
        }
        // emitCloneEqHelpers() 生成派生 clone/eq 辅助函数
        emitCloneEqHelpers();
        // 遍历顶层 crate.items： FunctionDef → emitFunction
        // Impl → 取类型名，对内部方法调 emitMethodFunction
        for (const auto& item : crate.items) {
            if (auto* fn = dynamic_cast<const ast::FunctionDef*>(item.get())) {
                emitFunction(*fn);
                continue;
            }
            if (auto* impl = dynamic_cast<const ast::Impl*>(item.get())) {
                std::string typeName = implTargetName(*impl);
                if (typeName.empty()) {
                    continue;
                }
                for (const auto& sub : impl->items) {
                    if (auto* method = dynamic_cast<const ast::FunctionDef*>(sub.get())) {
                        emitMethodFunction(typeName, *method);
                    }
                }
            }
        }
        /// 若存在 main，生成 C 入口
        if (sema_.symbols().findGlobal("main")) {
            auto* mainFn = module_.createFunction("main", mir::i32Ty(), {});
            builder_.setFunction(mainFn);
            auto* entry = builder_.createBlock(*mainFn, "entry");
            builder_.setInsertPoint(entry);
            builder_.call(mir::voidTy(), "rx_main", {});
            auto zero = builder_.intConstant(mir::i32Ty(), 0);
            builder_.ret(zero);
        }
        return std::move(module_);
    }
    // 处理顶层普通函数
    void MirGen::emitFunction(const ast::FunctionDef& fn) {
        const sema::Symbol* sym = sema_.symbols().findGlobal(fn.name);
        if (!sym || !sym->type || sym->type->kind != sema::Ty::Kind::Fn) {
            return;
        }
        emitFunctionCommon(fn, "rx_" + fn.name, sym->type, "", sema::ReceiverKind::None);
    }
    // 处理 impl 方法
    void MirGen::emitMethodFunction(const std::string& typeName, const ast::FunctionDef& fn) {
        const sema::StructInfo* info = sema_.symbols().findStruct(typeName);
        if (!info) {
            return;
        }
        auto it = info->methods.find(fn.name);
        if (it == info->methods.end() || !it->second) {
            return;
        }
        auto rit = info->methodReceivers.find(fn.name);
        sema::ReceiverKind rk = (rit == info->methodReceivers.end()) ? sema::ReceiverKind::None : rit->second;
        emitFunctionCommon(fn, "rx_" + typeName + "__" + fn.name, it->second, typeName, rk);
    }
    // 从 impl Target 提取类型名
    std::string MirGen::implTargetName(const ast::Impl& impl) {
        const ast::Type* t = impl.target.get();
        while (auto* p = dynamic_cast<const ast::ParenType*>(t)) {
            t = p->inner.get();
        }
        auto* tp = dynamic_cast<const ast::TypePath*>(t);
        if (!tp || tp->segments.empty()) {
            return "";
        }
        return tp->segments.back().ident.text;
    }
    // 所有函数/方法共用的生成主体
    void MirGen::emitFunctionCommon(const ast::FunctionDef& fn, const std::string& irName, sema::TyPtr fnTy, const std::string& selfType, sema::ReceiverKind receiver) {
        if (!fnTy || fnTy->kind != sema::Ty::Kind::Fn) {
            return;
        }
        // 保存 curReturn_ / curSelfType_ / curFn_
        sema::TyPtr savedReturn = curReturn_;
        std::string savedSelf = curSelfType_;
        mir::Function* savedFn = curFn_;
        // 设置当前返回类型、Self 类型
        curReturn_ = fnTy->ret;
        curSelfType_ = selfType;
        // scopes_.clear() 并新建函数级作用域
        scopes_.clear();
        scopes_.emplace_back();
        // 若 receiver != None，把 self 作为第一个参数：- self → %struct.T
        // - &self / &mut self → ptr
        bool hasSelf = (receiver != sema::ReceiverKind::None);
        sema::TyPtr selfSemTy;
        std::vector<mir::Parameter> params;
        if (hasSelf) {
            sema::TyPtr structTy = sema::tyStruct(selfType);
            if (receiver == sema::ReceiverKind::Value) {
                selfSemTy = structTy;
            } else {
                selfSemTy = sema::tyRef(structTy, receiver == sema::ReceiverKind::RefMut);
            }
            params.push_back({mirType(selfSemTy), "self"});
        }
        // 按 fnTy->params 生成剩余参数（类型来自 Sema）
        for (const auto& pty : fnTy->params) {
            params.push_back({mirType(pty), ""});
        }
        // createFunction + createBlock("entry") + setInsertPoint
        curFn_ = module_.createFunction(irName, mirType(fnTy->ret), std::move(params));
        builder_.setFunction(curFn_);
        auto* entry = builder_.createBlock(*curFn_, "entry");
        builder_.setInsertPoint(entry);
        // self 和每个参数：builder_.parameter → alloca → store → 登记 Local
        std::size_t paramIndex = 0;
        if (hasSelf) {
            auto mty = mirType(selfSemTy);
            auto paramValue = builder_.parameter(mty, 0);
            auto addr = builder_.alloca(mty);
            builder_.store(paramValue, addr, mty);
            scopes_.back()["self"] = Local{addr, selfSemTy};
            paramIndex = 1;
        }

        for (std::size_t i = 0; i < fn.params.params.size(); ++i) {
            sema::TyPtr pty = (i < fnTy->params.size()) ? fnTy->params[i] : sema::tyInt("i32");
            mir::TypePtr mty = mirType(pty);
            auto paramValue = builder_.parameter(mty, static_cast<int>(paramIndex + i));
            auto addr = builder_.alloca(mty);
            builder_.store(paramValue, addr, mty);
            scopes_.back()[fn.params.params[i].binding.name] = Local{addr, pty};
        }
        // 若未终止，把块值作为返回值；仍未终止则 emitReturnValue(0) 补默认返回
        if (fn.body) {
            auto value = emitBlock(*fn.body, false);
            if (!builder_.terminated()) {
                emitReturnValue(value);
            }
        }

        if (!builder_.terminated()) {
            emitReturnValue(0);
        }
        // 恢复外层状态
        scopes_.clear();
        curFn_ = savedFn;
        curReturn_ = savedReturn;
        curSelfType_ = savedSelf;
    }

    mir::ValueId MirGen::emitBlock(const ast::Block& block, bool createsScope) {
        if (createsScope) {
            scopes_.emplace_back();
        }
        // 识别隐式尾：最后一条 ExprStmt 且 !hasSemi
        const ast::Stmt* implicitTail = nullptr;
        if (!block.tail && !block.stmts.empty()) {
            auto* es = dynamic_cast<const ast::ExprStmt*>(block.stmts.back().get());
            if (es && !es->hasSemi) {
                implicitTail = es;
            }
        }
        // 逐条 emitStmt，遇到 builder_.terminated() 停止， 跳过隐式尾语句，避免重复求值
        for (const auto& stmt : block.stmts) {
            if (builder_.terminated()) {
                break;
            }
            if (stmt.get() == implicitTail) {
                break;
            }
            emitStmt(*stmt);
        }
        // 未终止时：
        // 有 block.tail → emitExpr(tail)
        // 否则有隐式尾 → emitExpr(隐式尾)
        mir::ValueId result = 0;
        if (!builder_.terminated()) {
            if (block.tail) {
                result = emitExpr(*block.tail);
            } else if (implicitTail) {
                auto* es = static_cast<const ast::ExprStmt*>(implicitTail);
                result = emitExpr(*es->expr);
            }
        }
        // 弹作用域，返回块值
        if (createsScope) {
            scopes_.pop_back();
        }
        return result;
    }

    void MirGen::emitStmt(const ast::Stmt& stmt) {
        if (builder_.terminated()) {
            return;
        }

        if (auto* let = dynamic_cast<const ast::LetStmt*>(&stmt)) {
            // 先求初值，记录 actualTy
            sema::TyPtr actualTy = nullptr;
            if (let->init) {
                auto it = sema_.exprTypes().find(let->init.get());
                if (it != sema_.exprTypes().end()) {
                    actualTy = it->second;
                }
            }

            mir::ValueId value = 0;
            if (let->init) {
                value = emitExpr(*let->init);
            }
            if (builder_.terminated()) {
                return;
            }
            // 目标类型优先 sema_.resolvedType(let->type)，否则 actualTy，再兜底 i32
            sema::TyPtr ty = nullptr;
            if (let->type) {
                ty = sema_.resolvedType(let->type.get());
            }
            if (!ty) {
                ty = actualTy;
            }
            if (!ty) {
                ty = sema::tyInt("i32");
            }

            value = coerceValue(value, actualTy, ty);
            // 若 MIR 类型是 void，只登记 Local{0, ty}
            mir::TypePtr mty = mirType(ty);
            if (mir::isVoid(mty)) {
                scopes_.back()[let->binding.name] = Local{0, ty};
                return;
            }
            // 否则 alloca + store，登记 Local
            if (value == 0) {
                value = builder_.intConstant(mir::i32Ty(), 0);
            }

            auto addr = builder_.alloca(mty);
            builder_.store(value, addr, mty);
            scopes_.back()[let->binding.name] = Local{addr, ty};
            return;
        }

        if (auto* es = dynamic_cast<const ast::ExprStmt*>(&stmt)) {
            emitExpr(*es->expr);
        }
    }
    // 按 AST 节点类型调用对应 emit*，未识别节点返回 0
    mir::ValueId MirGen::emitExpr(const ast::Expr& expr) {
        if (auto* lit = dynamic_cast<const ast::Literal*>(&expr)) return emitLiteral(*lit);
        if (auto* path = dynamic_cast<const ast::Path*>(&expr)) return emitPath(*path);
        if (auto* un = dynamic_cast<const ast::Unary*>(&expr)) return emitUnary(*un);
        if (auto* bin = dynamic_cast<const ast::Binary*>(&expr)) return emitBinary(*bin);
        if (auto* cast = dynamic_cast<const ast::Cast*>(&expr)) return emitCast(*cast);
        if (auto* call = dynamic_cast<const ast::Call*>(&expr)) return emitCall(*call);
        if (auto* method = dynamic_cast<const ast::MethodCall*>(&expr)) return emitMethodCall(*method);
        if (auto* ret = dynamic_cast<const ast::Return*>(&expr)) return emitReturn(*ret);
        if (auto* assign = dynamic_cast<const ast::Assign*>(&expr)) return emitAssign(*assign);
        if (auto* field = dynamic_cast<const ast::Field*>(&expr)) return emitField(*field);
        if (auto* lit = dynamic_cast<const ast::StructLit*>(&expr)) return emitStructLit(*lit);
        if (auto* lit = dynamic_cast<const ast::ArrayLit*>(&expr)) return emitArrayLit(*lit);
        if (auto* rep = dynamic_cast<const ast::ArrayRepeat*>(&expr)) return emitArrayRepeat(*rep);
        if (auto* index = dynamic_cast<const ast::Index*>(&expr)) return emitIndex(*index);
        if (auto* block = dynamic_cast<const ast::Block*>(&expr)) return emitBlock(*block, true);
        if (auto* ifNode = dynamic_cast<const ast::If*>(&expr)) return emitIf(*ifNode);
        if (auto* whileNode = dynamic_cast<const ast::While*>(&expr)) return emitWhile(*whileNode);
        if (auto* loopNode = dynamic_cast<const ast::Loop*>(&expr)) return emitLoop(*loopNode);
        if (auto* brk = dynamic_cast<const ast::Break*>(&expr)) return emitBreak(*brk);
        if (auto* cont = dynamic_cast<const ast::Continue*>(&expr)) return emitContinue(*cont);
        return 0;
    }
    // 基本表达式
    mir::ValueId MirGen::emitLiteral(const ast::Literal& lit) {
        if (lit.kind == ast::LiteralKind::Bool) {
            return builder_.boolConstant(lit.text == "true");
        }
        return builder_.intConstant(mir::i32Ty(), parseInt(lit.text));
    }

    mir::ValueId MirGen::emitPath(const ast::Path& path) {
        if (path.segments.empty()) {
            return builder_.intConstant(mir::i32Ty(), 0);
        }
        // 单段先查局部变量：Local.addr != 0 就 load
        if (path.segments.size() == 1) {
            Local* local = lookupLocal(path.segments[0].ident.text);
            if (local && local->addr != 0) {
                return builder_.load(mirType(local->ty), local->addr);
            }
        }

        std::string key;
        if (path.segments.size() == 1) {
            key = path.segments[0].ident.text;
        } else if (path.segments.size() == 2) {
            std::string first = path.segments[0].ident.text;
            if (first == "Self") {
                first = curSelfType_;
            }
            key = first + "::" + path.segments[1].ident.text;
        }
        // 查常量 sema_.constValues()：
        // key 为 "NAME" 或 "Type::NAME"；
        // Self 替换成 curSelfType_；
        // bool 常量 → boolConstant，整数 → intConstant
        auto it = sema_.constValues().find(key);
        if (it != sema_.constValues().end()) {
            const sema::ConstValue& cv = it->second;
            if (cv.type && cv.type->kind == sema::Ty::Kind::Bool) {
                return builder_.boolConstant(cv.value != 0);
            }
            return builder_.intConstant(mir::i32Ty(), cv.value);
        }
        // 找不到返回 0
        return builder_.intConstant(mir::i32Ty(), 0);
    }
    // 求表达式地址
    mir::ValueId MirGen::emitRefValue(const ast::Expr& expr, bool isMut) {
        (void)isMut;
        // emitPlace(expr) 成功 → 直接返回地址
        Place place = emitPlace(expr);
        if (builder_.terminated()) {
            return 0;
        }
        if (place.addr != 0 && place.ty) {
            return place.addr;
        }
        // 否则求值 emitExpr，spill 到临时 alloca，返回槽地址（支持 &literal）
        auto value = emitExpr(expr);
        if (builder_.terminated() || value == 0) {
            return 0;
        }
        sema::TyPtr ty;
        auto it = sema_.exprTypes().find(&expr);
        if (it != sema_.exprTypes().end()) {
            ty = it->second;
        }
        if (!ty) {
            return 0;
        }
        auto mty = mirType(ty);
        if (mir::isVoid(mty)) {
            return 0;
        }
        auto slot = builder_.alloca(mty);
        builder_.store(value, slot, mty);
        return slot;
    }
    // 实现 Sema 允许的隐式转换
    mir::ValueId MirGen::coerceValue(mir::ValueId value, sema::TyPtr actual, sema::TyPtr expected) {
        // value == 0、类型缺失、typeEquals → 原样返回
        if (value == 0 || !actual || !expected) {
            return value;
        }
        if (sema::typeEquals(actual, expected)) {
            return value;
        }
        // Ref → Ref 且 refTo 相等 → 原样
        if (actual->kind == sema::Ty::Kind::Ref && expected->kind == sema::Ty::Kind::Ref) {
            if (sema::typeEquals(actual->refTo, expected->refTo)) {
                return value;
            }
            // 特殊处理 Ref<Box<T>>：逐层 load ptr 剥 Box，直到类型匹配
            while (actual->kind == sema::Ty::Kind::Ref && expected->kind == sema::Ty::Kind::Ref && actual->refTo && actual->refTo->kind == sema::Ty::Kind::Box) {
                value = builder_.load(mir::ptrTy(), value);
                if (value == 0) {
                    return 0;
                }
                actual = sema::tyRef(actual->refTo->element, actual->refMut);
                if (sema::typeEquals(actual, expected)) {
                    return value;
                }
                if (actual->kind == sema::Ty::Kind::Ref && sema::typeEquals(actual->refTo, expected->refTo)) {
                    return value;
                }
            }
        }
        return value;
    }
    // 类型大小与 Box
    // 用 GEP 技巧求 sizeof(T)
    mir::ValueId MirGen::emitTypeSize(const sema::TyPtr& ty) {
        auto mty = mirType(ty);
        if (mir::isVoid(mty)) {
            return builder_.intConstant(mir::i32Ty(), 0);
        }
        auto nullPtr = builder_.nullConstant(mir::ptrTy());
        auto one = builder_.intConstant(mir::i32Ty(), 1);
        auto end = builder_.gep(mty, nullPtr, {one});
        return builder_.cast(mir::Opcode::PtrToInt, mir::ptrTy(), mir::i32Ty(), end);
    }

    mir::ValueId MirGen::emitBoxNew(const ast::Call& call) {
        // 从 exprTypes 取 Box<T>
        sema::TyPtr boxTy;
        auto it = sema_.exprTypes().find(&call);
        if (it != sema_.exprTypes().end()) {
            boxTy = it->second;
        }
        if (!boxTy || boxTy->kind != sema::Ty::Kind::Box || !boxTy->element || call.args.size() != 1) {
            return 0;
        }
        // 求元素值
        sema::TyPtr elemTy = boxTy->element;
        auto value = emitExpr(*call.args[0]);
        if (builder_.terminated() || value == 0) {
            return 0;
        }
        // malloc(sizeof(T))
        auto size = emitTypeSize(elemTy);
        auto mem = builder_.call(mir::ptrTy(), "malloc", {size});
        // store 到堆
        builder_.store(value, mem, mirType(elemTy));
        // 返回堆指针
        return mem;
    }
    // Clone / Equality
    // 递归判断类型是否可 Clone
    bool MirGen::isCloneType(const sema::TyPtr& ty) {
        std::unordered_set<std::string> visiting;
        return isCloneTypeImpl(ty, visiting);
    }

    bool MirGen::isCloneTypeImpl(const sema::TyPtr& ty, std::unordered_set<std::string>& visiting) {
        if (!ty) {
            return false;
        }
        switch (ty->kind) {
            // 标量/Unit/Never → true
            case sema::Ty::Kind::Int:
            case sema::Ty::Kind::Bool:
            case sema::Ty::Kind::Unit:
            case sema::Ty::Kind::Never:
                return true;
            // &T（不可变引用）→ true
            case sema::Ty::Kind::Ref:
                return !ty->refMut;
            // Array/Box/Vec → 看元素
            case sema::Ty::Kind::Array:
            case sema::Ty::Kind::Box:
            case sema::Ty::Kind::Vec:
                return isCloneTypeImpl(ty->element, visiting);
            // Struct → 必须 deriveClone 且所有字段可 Clone, visiting 防递归类型死循环
            case sema::Ty::Kind::Struct: {
                const sema::StructInfo* info = sema_.symbols().findStruct(ty->name);
                if (!info || !info->deriveClone) {
                    return false;
                }
                if (!visiting.insert(ty->name).second) {
                    return true;
                }
                bool ok = true;
                for (auto& field : info->fieldTypes) {
                    if (!isCloneTypeImpl(field.second, visiting)) {
                        ok = false;
                        break;
                    }
                }
                visiting.erase(ty->name);
                return ok;
            }
            default:
                return false;
        }
    }
    // 遍历所有 struct
    void MirGen::emitCloneEqHelpers() {
        for (const auto& entry : sema_.symbols().structs()) {
            const sema::StructInfo& info = entry.second;
            if (!info.def) {
                continue;
            }
            if (info.deriveClone) {
                emitStructCloneHelper(entry.first);
            }
            if (info.derivePartialEq) {
                emitStructEqHelper(entry.first);
            }
        }
    }
    // 生成 rx_clone_X(ptr src) -> X, 为 #[derive(Clone)] 的结构体生成“深拷贝辅助函数”
    void MirGen::emitStructCloneHelper(const std::string& name) {
        // 分配目标 struct
        const sema::StructInfo* info = sema_.symbols().findStruct(name);
        if (!info || !info->def) {
            return;
        }
        auto structTy = mirType(sema::tyStruct(name));

        curFn_ = module_.createFunction("rx_clone_" + name, structTy, {{mir::ptrTy(), "src"}});
        builder_.setFunction(curFn_);
        auto* entry = builder_.createBlock(*curFn_, "entry");
        builder_.setInsertPoint(entry);

        auto src = builder_.parameter(mir::ptrTy(), 0);
        auto dst = builder_.alloca(structTy);
        // 按字段：GEP src → emitCloneFromPtr → GEP dst → store
        for (std::size_t i = 0; i < info->fieldOrder.size(); ++i) {
            const std::string& fname = info->fieldOrder[i];
            auto fit = info->fieldTypes.find(fname);
            if (fit == info->fieldTypes.end() || !fit->second) {
                continue;
            }
            auto zero = builder_.intConstant(mir::i32Ty(), 0);
            auto idx = builder_.intConstant(mir::i32Ty(), static_cast<long long>(i));
            auto srcField = builder_.gep(structTy, src, {zero, idx});
            auto cloned = emitCloneFromPtr(srcField, fit->second);
            auto dstField = builder_.gep(structTy, dst, {zero, idx});
            auto fieldMty = mirType(fit->second);
            if (!mir::isVoid(fieldMty)) {
                builder_.store(cloned, dstField, fieldMty);
            }
        }
        // load 整个 struct 返回
        auto result = builder_.load(structTy, dst);
        builder_.ret(result);
    }
    // 生成 rx_eq_X(ptr a, ptr b) -> i1
    void MirGen::emitStructEqHelper(const std::string& name) {
        const sema::StructInfo* info = sema_.symbols().findStruct(name);
        if (!info || !info->def) {
            return;
        }
        auto structTy = mirType(sema::tyStruct(name));

        curFn_ = module_.createFunction("rx_eq_" + name, mir::i1Ty(), {{mir::ptrTy(), "a"}, {mir::ptrTy(), "b"}});
        builder_.setFunction(curFn_);
        auto* entry = builder_.createBlock(*curFn_, "entry");
        builder_.setInsertPoint(entry);

        auto a = builder_.parameter(mir::ptrTy(), 0);
        auto b = builder_.parameter(mir::ptrTy(), 1);
        auto result = builder_.boolConstant(true);
        // 每字段 emitEqFromPtr 后与结果 and
        for (std::size_t i = 0; i < info->fieldOrder.size(); ++i) {
            const std::string& fname = info->fieldOrder[i];
            auto fit = info->fieldTypes.find(fname);
            if (fit == info->fieldTypes.end() || !fit->second) {
                continue;
            }
            auto zero = builder_.intConstant(mir::i32Ty(), 0);
            auto idx = builder_.intConstant(mir::i32Ty(), static_cast<long long>(i));
            auto fa = builder_.gep(structTy, a, {zero, idx});
            auto fb = builder_.gep(structTy, b, {zero, idx});
            auto eq = emitEqFromPtr(fa, fb, fit->second);
            result = builder_.binary(mir::Opcode::And, mir::i1Ty(), result, eq);
        }
        // 返回最终 i1
        builder_.ret(result);
    }
    // 按类型深拷贝
    mir::ValueId MirGen::emitCloneFromPtr(mir::ValueId ptr, sema::TyPtr ty) {
        if (!ty || ptr == 0) {
            return 0;
        }
        switch (ty->kind) {
            case sema::Ty::Kind::Int:
                return builder_.load(mir::i32Ty(), ptr);
            case sema::Ty::Kind::Bool:
                return builder_.load(mir::i1Ty(), ptr);
            case sema::Ty::Kind::Unit:
            case sema::Ty::Kind::Never:
            case sema::Ty::Kind::Error:
                return 0;
            case sema::Ty::Kind::Ref:
                return builder_.load(mir::ptrTy(), ptr);
            case sema::Ty::Kind::Struct:
                return builder_.call(mirType(ty), "rx_clone_" + ty->name, {ptr});
            case sema::Ty::Kind::Array:
                return emitCloneArrayFromPtr(ptr, ty);
            case sema::Ty::Kind::Box: {
                auto boxPtr = builder_.load(mir::ptrTy(), ptr);
                return emitCloneBoxPtr(boxPtr, ty);
            }
            case sema::Ty::Kind::Vec: {
                auto header = builder_.load(mir::ptrTy(), ptr);
                return emitCloneVecHeader(header, ty);
            }
            default:
                return 0;
        }
    }
    // 逐元素深拷贝到新 alloca 的数组，返回整个数组值
    mir::ValueId MirGen::emitCloneArrayFromPtr(mir::ValueId ptr, sema::TyPtr arrTy) {
        auto mty = mirType(arrTy);
        auto dst = builder_.alloca(mty);
        auto elemTy = arrTy->element;
        auto elemMty = mirType(elemTy);

        for (std::size_t i = 0; i < arrTy->len; ++i) {
            auto zero = builder_.intConstant(mir::i32Ty(), 0);
            auto idx = builder_.intConstant(mir::i32Ty(), static_cast<long long>(i));
            auto srcElem = builder_.gep(mty, ptr, {zero, idx});
            auto cloned = emitCloneFromPtr(srcElem, elemTy);
            auto dstElem = builder_.gep(mty, dst, {zero, idx});
            if (!mir::isVoid(elemMty)) {
                builder_.store(cloned, dstElem, elemMty);
            }
        }

        return builder_.load(mty, dst);
    }
    // malloc(sizeof(T)) + 深拷贝元素 + store，返回新 Box 指针
    mir::ValueId MirGen::emitCloneBoxPtr(mir::ValueId boxPtr, sema::TyPtr boxTy) {
        auto elemTy = boxTy->element;
        if (!elemTy) {
            return 0;
        }
        auto elemMty = mirType(elemTy);
        auto size = emitTypeSize(elemTy);
        auto mem = builder_.call(mir::ptrTy(), "malloc", {size});
        auto cloned = emitCloneFromPtr(boxPtr, elemTy);
        if (!mir::isVoid(elemMty)) {
            builder_.store(cloned, mem, elemMty);
        }
        return mem;
    }
    // 深拷贝一个 Vec<T>
    mir::ValueId MirGen::emitCloneVecHeader(mir::ValueId srcHeader, sema::TyPtr vecTy) {
        // 准备元素类型和大小
        auto elemTy = vecTy->element; // T
        if (!elemTy) {
            return 0;
        }
        auto elemMty = mirType(elemTy); // T 的 LLVM 类型
        auto elemSize = emitTypeSize(elemTy); // T 的字节数
        // 读源长度
        auto srcLenField = vecFieldPtr(srcHeader, 1);
        auto len = builder_.load(mir::i32Ty(), srcLenField);
        // 分配新 header，计算容量
        auto newHeader = builder_.call(mir::ptrTy(), "malloc", {builder_.intConstant(mir::i32Ty(), 12)});
        auto capIsZero = builder_.icmp(mir::Opcode::ICmpEq, mir::i32Ty(), len, builder_.intConstant(mir::i32Ty(), 0));
        auto cap = builder_.select(capIsZero, builder_.intConstant(mir::i32Ty(), 1), len, mir::i32Ty());
        auto dataSize = builder_.binary(mir::Opcode::Mul, mir::i32Ty(), cap, elemSize);
        auto newData = builder_.call(mir::ptrTy(), "malloc", {dataSize});
        // 初始化新 header
        auto newDataField = vecFieldPtr(newHeader, 0);
        builder_.store(newData, newDataField, mir::ptrTy());
        auto newLenField = vecFieldPtr(newHeader, 1);
        builder_.store(len, newLenField, mir::i32Ty());
        auto newCapField = vecFieldPtr(newHeader, 2);
        builder_.store(cap, newCapField, mir::i32Ty());
        // 取源数据指针 + 初始化循环变量
        auto srcDataField = vecFieldPtr(srcHeader, 0);
        auto srcData = builder_.load(mir::ptrTy(), srcDataField);

        auto iAddr = builder_.alloca(mir::i32Ty());
        builder_.store(builder_.intConstant(mir::i32Ty(), 0), iAddr, mir::i32Ty());
        // 建三个块，跑一个 while 循环
        auto* condBB = builder_.createBlock(*curFn_, freshLabel("vec.clone.cond."));
        auto* bodyBB = builder_.createBlock(*curFn_, freshLabel("vec.clone.body."));
        auto* endBB = builder_.createBlock(*curFn_, freshLabel("vec.clone.end."));
        builder_.br(condBB);
        // cond 块（条件判断）
        builder_.setInsertPoint(condBB);
        auto i = builder_.load(mir::i32Ty(), iAddr);
        auto lt = builder_.icmp(mir::Opcode::ICmpSLt, mir::i32Ty(), i, len);
        builder_.condBr(lt, bodyBB, endBB);
        // body 块（逐元素深拷贝）
        builder_.setInsertPoint(bodyBB);
        auto srcElem = builder_.gep(elemMty, srcData, {i});
        auto cloned = emitCloneFromPtr(srcElem, elemTy);
        auto dstElem = builder_.gep(elemMty, newData, {i});
        if (!mir::isVoid(elemMty)) {
            builder_.store(cloned, dstElem, elemMty);
        }
        auto next = builder_.binary(mir::Opcode::Add, mir::i32Ty(), i, builder_.intConstant(mir::i32Ty(), 1));
        builder_.store(next, iAddr, mir::i32Ty());
        builder_.br(condBB);
        // end 块（循环出口）
        builder_.setInsertPoint(endBB);
        return newHeader;
    }
    // 派生 PartialEq 的通用比较核心：它接收两个指针 a、b（分别指向同类型的两个值），返回一个 i1，表示“这两个指针指向的值是否相等”
    mir::ValueId MirGen::emitEqFromPtr(mir::ValueId a, mir::ValueId b, sema::TyPtr ty) {
        if (!ty || a == 0 || b == 0) {
            return builder_.boolConstant(true);
        }
        // 按类型比较
        switch (ty->kind) {
            // Int/Bool → load + icmp eq
            case sema::Ty::Kind::Int:
            case sema::Ty::Kind::Bool: {
                auto mty = mirType(ty);
                auto va = builder_.load(mty, a);
                auto vb = builder_.load(mty, b);
                return builder_.icmp(mir::Opcode::ICmpEq, mty, va, vb);
            }
            // Unit/Never/Error → true
            case sema::Ty::Kind::Unit:
            case sema::Ty::Kind::Never:
            case sema::Ty::Kind::Error:
                return builder_.boolConstant(true);
            // Ref/Box → 读指针后递归比较目标
            case sema::Ty::Kind::Ref: {
                auto pa = builder_.load(mir::ptrTy(), a);
                auto pb = builder_.load(mir::ptrTy(), b);
                return emitEqFromPtr(pa, pb, ty->refTo);
            }
            // Struct → call rx_eq_X
            case sema::Ty::Kind::Struct:
                return builder_.call(mir::i1Ty(), "rx_eq_" + ty->name, {a, b});
            // Array → 逐元素 and
            case sema::Ty::Kind::Array: {
                auto mty = mirType(ty);
                auto elemTy = ty->element;
                auto result = builder_.boolConstant(true);
                for (std::size_t i = 0; i < ty->len; ++i) {
                    auto zero = builder_.intConstant(mir::i32Ty(), 0);
                    auto idx = builder_.intConstant(mir::i32Ty(),
                                                    static_cast<long long>(i));
                    auto ea = builder_.gep(mty, a, {zero, idx});
                    auto eb = builder_.gep(mty, b, {zero, idx});
                    auto eq = emitEqFromPtr(ea, eb, elemTy);
                    result = builder_.binary(mir::Opcode::And, mir::i1Ty(),
                                             result, eq);
                }
                return result;
            }
            case sema::Ty::Kind::Box: {
                auto pa = builder_.load(mir::ptrTy(), a);
                auto pb = builder_.load(mir::ptrTy(), b);
                return emitEqFromPtr(pa, pb, ty->element);
            }
            // Vec → emitEqVecHeaders
            case sema::Ty::Kind::Vec: {
                auto ha = builder_.load(mir::ptrTy(), a);
                auto hb = builder_.load(mir::ptrTy(), b);
                return emitEqVecHeaders(ha, hb, ty);
            }
            default:
                return builder_.boolConstant(true);
        }
    }
    // Vec<T> 的相等比较器
    mir::ValueId MirGen::emitEqVecHeaders(mir::ValueId aHeader, mir::ValueId bHeader, sema::TyPtr vecTy) {
        // 取元素类型、读长度
        auto elemTy = vecTy->element;
        if (!elemTy) {
            return builder_.boolConstant(true);
        }
        auto aLenField = vecFieldPtr(aHeader, 1);
        auto bLenField = vecFieldPtr(bHeader, 1);
        auto aLen = builder_.load(mir::i32Ty(), aLenField);
        auto bLen = builder_.load(mir::i32Ty(), bLenField);
        auto lenEq = builder_.icmp(mir::Opcode::ICmpEq, mir::i32Ty(), aLen, bLen);
        // 结果槽（跨块合并）
        auto resAddr = builder_.alloca(mir::i1Ty());
        builder_.store(builder_.boolConstant(false), resAddr, mir::i1Ty());
        // 建 cmp / merge，按长度分支
        auto* cmpBB = builder_.createBlock(*curFn_, freshLabel("vec.eq.cmp."));
        auto* mergeBB = builder_.createBlock(*curFn_, freshLabel("vec.eq.merge."));
        builder_.condBr(lenEq, cmpBB, mergeBB);
        // cmp 块（长度相等时）
        builder_.setInsertPoint(cmpBB);
        builder_.store(builder_.boolConstant(true), resAddr, mir::i1Ty());
        auto aDataField = vecFieldPtr(aHeader, 0);
        auto bDataField = vecFieldPtr(bHeader, 0);
        auto aData = builder_.load(mir::ptrTy(), aDataField);
        auto bData = builder_.load(mir::ptrTy(), bDataField);
        auto iAddr = builder_.alloca(mir::i32Ty());
        builder_.store(builder_.intConstant(mir::i32Ty(), 0), iAddr, mir::i32Ty());
        // 建 cond/body/end，进入循环
        auto* condBB = builder_.createBlock(*curFn_, freshLabel("vec.eq.cond."));
        auto* bodyBB = builder_.createBlock(*curFn_, freshLabel("vec.eq.body."));
        auto* endBB = builder_.createBlock(*curFn_, freshLabel("vec.eq.end."));
        builder_.br(condBB);
        // cond 块
        builder_.setInsertPoint(condBB);
        auto i = builder_.load(mir::i32Ty(), iAddr);
        auto lt = builder_.icmp(mir::Opcode::ICmpSLt, mir::i32Ty(), i, aLen);
        builder_.condBr(lt, bodyBB, endBB);
        // body 块（逐元素比较）
        builder_.setInsertPoint(bodyBB);
        auto elemMty = mirType(elemTy);
        auto ea = builder_.gep(elemMty, aData, {i});
        auto eb = builder_.gep(elemMty, bData, {i});
        auto elemEq = emitEqFromPtr(ea, eb, elemTy);
        auto old = builder_.load(mir::i1Ty(), resAddr);
        auto nextRes = builder_.binary(mir::Opcode::And, mir::i1Ty(), old, elemEq);
        builder_.store(nextRes, resAddr, mir::i1Ty());
        auto next = builder_.binary(mir::Opcode::Add, mir::i32Ty(), i, builder_.intConstant(mir::i32Ty(), 1));
        builder_.store(next, iAddr, mir::i32Ty());
        builder_.br(condBB);
        // end → merge，返回结果
        builder_.setInsertPoint(endBB);
        builder_.br(mergeBB);

        builder_.setInsertPoint(mergeBB);
        return builder_.load(mir::i1Ty(), resAddr);
    }
    // 把内建/派生的 .clone() 调用翻译成 MIR
    mir::ValueId MirGen::emitCloneMethod(const ast::MethodCall& call) {
        // 输入与第一步：取 receiver 类型
        sema::TyPtr recvTy;
        auto it = sema_.exprTypes().find(call.target.get());
        if (it != sema_.exprTypes().end()) {
            recvTy = it->second;
        }
        if (!recvTy) {
            return 0;
        }
        // 剥掉引用层得到 cloneBase
        sema::TyPtr cloneBase = recvTy;
        while (cloneBase && cloneBase->kind == sema::Ty::Kind::Ref) {
            cloneBase = cloneBase->refTo;
        }
        if (!cloneBase) {
            return 0;
        }
        // 情况 1：&T（共享引用）且 T 不可 Clone → 直接返回引用本身
        if (recvTy->kind == sema::Ty::Kind::Ref && !recvTy->refMut && !isCloneType(cloneBase)) {
            return emitExpr(*call.target);
        }
        // 情况 2：receiver 是引用（&T 可 clone 或 &mut T）→ clone 被指对象
        if (recvTy->kind == sema::Ty::Kind::Ref) {
            auto ref = emitExpr(*call.target);
            if (builder_.terminated() || ref == 0) {
                return 0;
            }
            return emitCloneFromPtr(ref, cloneBase);
        }
        // 情况 3：receiver 是“位置”（变量 / 字段 / a[i] / *p）→ 取地址再 clone
        Place place = emitPlace(*call.target);
        if (builder_.terminated()) {
            return 0;
        }
        // 情况 4：receiver 是临时值（不是位置）→ 先物化到临时栈槽
        if (place.addr == 0 || !place.ty) {
            auto value = emitExpr(*call.target);
            if (builder_.terminated() || value == 0) {
                return 0;
            }
            auto mty = mirType(recvTy);
            if (mir::isVoid(mty)) {
                return 0;
            }
            auto slot = builder_.alloca(mty);
            builder_.store(value, slot, mty);
            place = {slot, recvTy};
        }
        return emitCloneFromPtr(place.addr, recvTy);
    }
    // 责把 == / != 翻译成 MIR
    mir::ValueId MirGen::emitEquality(const ast::Binary& binary) {
        //  取操作数类型
        sema::TyPtr ty;
        auto it = sema_.exprTypes().find(binary.lhs.get());
        if (it != sema_.exprTypes().end()) {
            ty = it->second;
        }
        if (!ty) {
            return builder_.boolConstant(false);
        }
        // 求值左右操作数
        auto lhs = emitExpr(*binary.lhs);
        if (builder_.terminated() || lhs == 0) {
            return 0;
        }
        auto rhs = emitExpr(*binary.rhs);
        if (builder_.terminated() || rhs == 0) {
            return 0;
        }
        // void 类型直接视为相等
        auto mty = mirType(ty);
        if (mir::isVoid(mty)) {
            return builder_.boolConstant(true);
        }
        // 把两个值物化到栈槽
        auto la = builder_.alloca(mty);
        builder_.store(lhs, la, mty);
        auto ra = builder_.alloca(mty);
        builder_.store(rhs, ra, mty);
        // 调用递归比较器
        auto eq = emitEqFromPtr(la, ra, ty);
        if (binary.op == ast::BinaryOp::Ne) {
            auto one = builder_.boolConstant(true);
            return builder_.binary(mir::Opcode::Xor, mir::i1Ty(), eq, one);
        }
        return eq;
    }
    // Vec 运行时
    // 当 ty 是 Ref 时循环 load 直到非引用，并同步更新 ty。用于标量运算前自动解引用
    mir::ValueId MirGen::scalarizeValue(mir::ValueId value, sema::TyPtr& ty) {
        while (ty && ty->kind == sema::Ty::Kind::Ref) {
            value = builder_.load(mirType(ty->refTo), value);
            ty = ty->refTo;
        }
        return value;
    }
    // 求 Vec 表达式的位置，load ptr 得到 header 指针；要求位置类型是 Vec
    mir::ValueId MirGen::emitVecHeader(const ast::Expr& expr) {
        Place place = emitBasePlace(expr);
        if (builder_.terminated() || place.addr == 0 || !place.ty || place.ty->kind != sema::Ty::Kind::Vec) {
            return 0;
        }
        return builder_.load(mir::ptrTy(), place.addr);
    }
    // 对 VecHeader 做 GEP, 求 VecHeader 某个字段的地址
    mir::ValueId MirGen::vecFieldPtr(mir::ValueId header, int index) {
        auto zero = builder_.intConstant(mir::i32Ty(), 0);
        auto idx = builder_.intConstant(mir::i32Ty(), index);
        return builder_.gep(vecHeaderTy_, header, {zero, idx});
    }
    // 生成 Vec::<T>::new()：分配 header，初始化为空 Vec
    mir::ValueId MirGen::emitVecNew(const ast::Call& call) {
        (void)call;
        auto header = builder_.call(mir::ptrTy(), "malloc", {builder_.intConstant(mir::i32Ty(), 12)});
        auto dataField = vecFieldPtr(header, 0);
        builder_.store(builder_.nullConstant(mir::ptrTy()), dataField, mir::ptrTy());
        auto lenField = vecFieldPtr(header, 1);
        builder_.store(builder_.intConstant(mir::i32Ty(), 0), lenField, mir::i32Ty());
        auto capField = vecFieldPtr(header, 2);
        builder_.store(builder_.intConstant(mir::i32Ty(), 0), capField, mir::i32Ty());
        return header;
    }
    // 读 Vec 的 len
    mir::ValueId MirGen::emitVecLenHeader(mir::ValueId header) {
        auto lenField = vecFieldPtr(header, 1);
        return builder_.load(mir::i32Ty(), lenField);
    }
    // 生成 Vec::push(value)：必要时扩容，然后把元素写到末尾并 len++
    mir::ValueId MirGen::emitVecPushHeader(mir::ValueId header, sema::TyPtr vecTy, mir::ValueId value) {
        if (!vecTy || !vecTy->element) {
            return 0;
        }
        // 读取字段、判断是否需要扩容
        sema::TyPtr elemTy = vecTy->element;
        auto elemSize = emitTypeSize(elemTy);
        auto lenField = vecFieldPtr(header, 1);
        auto capField = vecFieldPtr(header, 2);
        auto len = builder_.load(mir::i32Ty(), lenField);
        auto cap = builder_.load(mir::i32Ty(), capField);
        auto needGrow = builder_.icmp(mir::Opcode::ICmpEq, mir::i32Ty(), len, cap);
        // 控制流：两个基本块
        auto* growBB = builder_.createBlock(*curFn_, freshLabel("vec.grow."));
        auto* doneBB = builder_.createBlock(*curFn_, freshLabel("vec.push."));
        builder_.condBr(needGrow, growBB, doneBB);
        // grow 块：按倍数扩容
        builder_.setInsertPoint(growBB);
        auto capIsZero = builder_.icmp(mir::Opcode::ICmpEq, mir::i32Ty(), cap, builder_.intConstant(mir::i32Ty(), 0));
        auto capDouble = builder_.binary(mir::Opcode::Mul, mir::i32Ty(), cap, builder_.intConstant(mir::i32Ty(), 2));
        auto newCap = builder_.select(capIsZero, builder_.intConstant(mir::i32Ty(), 4), capDouble, mir::i32Ty());
        auto newSize = builder_.binary(mir::Opcode::Mul, mir::i32Ty(), newCap, elemSize);
        auto dataFieldGrow = vecFieldPtr(header, 0);
        auto oldData = builder_.load(mir::ptrTy(), dataFieldGrow);
        auto newData = builder_.call(mir::ptrTy(), "realloc", {oldData, newSize});
        builder_.store(newData, dataFieldGrow, mir::ptrTy());
        builder_.store(newCap, capField, mir::i32Ty());
        builder_.br(doneBB);
        // done 块：写入元素、长度加一
        builder_.setInsertPoint(doneBB);
        auto dataField = vecFieldPtr(header, 0);
        auto data = builder_.load(mir::ptrTy(), dataField);
        auto currentLen = builder_.load(mir::i32Ty(), lenField);
        auto elemPtr = builder_.gep(mirType(elemTy), data, {currentLen});
        builder_.store(value, elemPtr, mirType(elemTy));
        auto nextLen = builder_.binary(mir::Opcode::Add, mir::i32Ty(), currentLen, builder_.intConstant(mir::i32Ty(), 1));
        builder_.store(nextLen, lenField, mir::i32Ty());
        return 0;
    }
    // 生成 Vec::remove(index)：取出元素，把后面的元素前移，len--，返回被删除的值
    mir::ValueId MirGen::emitVecRemoveHeader(mir::ValueId header, sema::TyPtr vecTy, mir::ValueId index) {
        // 前置与字段
        if (!vecTy || !vecTy->element) {
            return 0;
        }
        sema::TyPtr elemTy = vecTy->element;
        auto lenField = vecFieldPtr(header, 1);
        auto dataField = vecFieldPtr(header, 0);
        auto len = builder_.load(mir::i32Ty(), lenField);
        auto data = builder_.load(mir::ptrTy(), dataField);
        // 先保存被删元素
        auto elemPtr = builder_.gep(mirType(elemTy), data, {index});
        auto oldValue = builder_.load(mirType(elemTy), elemPtr);
        // 计算要前移的范围
        auto nextIndex = builder_.binary(mir::Opcode::Add, mir::i32Ty(), index, builder_.intConstant(mir::i32Ty(), 1));
        auto src = builder_.gep(mirType(elemTy), data, {nextIndex});
        auto tail = builder_.binary(mir::Opcode::Sub, mir::i32Ty(), len, index);
        auto tailCount = builder_.binary(mir::Opcode::Sub, mir::i32Ty(), tail, builder_.intConstant(mir::i32Ty(), 1));
        auto elemSize = emitTypeSize(elemTy);
        auto bytes = builder_.binary(mir::Opcode::Mul, mir::i32Ty(), tailCount, elemSize);
        // 用 memmove 前移
        builder_.call(mir::ptrTy(), "memmove", {elemPtr, src, bytes});
        // 长度减一、返回旧值
        auto newLen = builder_.binary(mir::Opcode::Sub, mir::i32Ty(), len, builder_.intConstant(mir::i32Ty(), 1));
        builder_.store(newLen, lenField, mir::i32Ty());
        return oldValue;
    }
    // 统一处理 x.method(args) 形式的方法调用
    mir::ValueId MirGen::emitMethodCall(const ast::MethodCall& call) {
        // 取接收者类型
        sema::TyPtr recvTy;
        auto it = sema_.exprTypes().find(call.target.get());
        if (it != sema_.exprTypes().end()) {
            recvTy = it->second;
        }
        if (!recvTy) {
            return 0;
        }
        sema::TyPtr base = recvTy;
        while (base && (base->kind == sema::Ty::Kind::Ref || base->kind == sema::Ty::Kind::Box)) {
            base = (base->kind == sema::Ty::Kind::Ref) ? base->refTo : base->element;
        }
        const std::string& name = call.method.ident.text;
        // 数组 len()
        if (base && base->kind == sema::Ty::Kind::Array && name == "len") {
            emitExpr(*call.target);
            return builder_.intConstant(mir::i32Ty(), static_cast<long long>(base->len));
        }
        // Vec 方法
        if (base && base->kind == sema::Ty::Kind::Vec) {
            auto header = emitVecHeader(*call.target);
            if (header == 0) {
                return 0;
            }
            if (name == "len") {
                return emitVecLenHeader(header);
            }
            if (name == "is_empty") {
                auto len = emitVecLenHeader(header);
                auto zero = builder_.intConstant(mir::i32Ty(), 0);
                return builder_.icmp(mir::Opcode::ICmpEq, mir::i32Ty(), len, zero);
            }
            if (name == "push" && call.args.size() == 1) {
                auto value = emitExpr(*call.args[0]);
                if (builder_.terminated()) {
                    return 0;
                }
                sema::TyPtr actualTy;
                auto at = sema_.exprTypes().find(call.args[0].get());
                if (at != sema_.exprTypes().end()) {
                    actualTy = at->second;
                }
                value = coerceValue(value, actualTy, base->element);
                return emitVecPushHeader(header, base, value);
            }
            if (name == "remove" && call.args.size() == 1) {
                auto value = emitExpr(*call.args[0]);
                if (builder_.terminated()) {
                    return 0;
                }
                return emitVecRemoveHeader(header, base, value);
            }
        }
        // 用户结构体方法
        if (base && base->kind == sema::Ty::Kind::Struct) {
            const sema::StructInfo* info = sema_.symbols().findStruct(base->name);
            if (info) {
                // 从 StructInfo.methods 找方法，取 fnTy
                auto mit = info->methods.find(name);
                if (mit != info->methods.end() && mit->second && mit->second->kind == sema::Ty::Kind::Fn) {
                    sema::TyPtr fnTy = mit->second;
                    // 从 methodReceivers 取 ReceiverKind
                    auto rit = info->methodReceivers.find(name);
                    sema::ReceiverKind rk = (rit == info->methodReceivers.end()) ? sema::ReceiverKind::None : rit->second;
                    if (rk != sema::ReceiverKind::None) {
                        Place recv = emitBasePlace(*call.target);
                        if (builder_.terminated() || recv.addr == 0) {
                            return 0;
                        }
                        // 构造实参
                        std::vector<mir::ValueId> args;
                        // Value 接收者：load struct 后按值传, Ref/RefMut 接收者：直接传 recv.addr
                        if (rk == sema::ReceiverKind::Value) {
                            auto structTy = mirType(sema::tyStruct(base->name));
                            args.push_back(builder_.load(structTy, recv.addr));
                        } else {
                            args.push_back(recv.addr);
                        }
                        // 其余参数 emitExpr + coerceValue
                        for (std::size_t i = 0; i < call.args.size(); ++i) {
                            auto value = emitExpr(*call.args[i]);
                            if (builder_.terminated()) {
                                return 0;
                            }
                            sema::TyPtr actualTy;
                            auto at = sema_.exprTypes().find(call.args[i].get());
                            if (at != sema_.exprTypes().end()) {
                                actualTy = at->second;
                            }
                            sema::TyPtr expectedTy = (i < fnTy->params.size()) ? fnTy->params[i] : nullptr;
                            value = coerceValue(value, actualTy, expectedTy);
                            args.push_back(value);
                        }
                        std::string callee = "rx_" + base->name + "__" + name;
                        auto result = builder_.call(mirType(fnTy->ret), callee, args);
                        // 非 void 返回结果，void 返回 0
                        if (mir::isVoid(mirType(fnTy->ret))) {
                            return 0;
                        }
                        return result;
                    }
                }
            }
        }
        // .clone()
        if (name == "clone") {
            return emitCloneMethod(call);
        }
        // 其他返回 0
        return 0;
    }
    // 运算符
    // 生成一元运算：取引用、解引用、取反、逻辑非
    mir::ValueId MirGen::emitUnary(const ast::Unary& unary) {
        using UO = ast::UnaryOp;
        // Ref / RefMut -> emitRefValue(operand, isMut)
        if (unary.op == UO::Ref || unary.op == UO::RefMut) {
            return emitRefValue(*unary.operand, unary.op == UO::RefMut);
        }
        // RefRef/RefRefMut -> inner = emitRefValue(...); 再 spill 成 ptr 的地址
        if (unary.op == UO::RefRef || unary.op == UO::RefRefMut) {
            auto inner = emitRefValue(*unary.operand, unary.op == UO::RefRefMut);
            if (builder_.terminated() || inner == 0) {
                return 0;
            }
            auto slot = builder_.alloca(mir::ptrTy());
            builder_.store(inner, slot, mir::ptrTy());
            return slot;
        }
        // DeRef -> value = emitExpr(operand); load 出 exprTypes[unary] 类型
        if (unary.op == UO::DeRef) {
            auto value = emitExpr(*unary.operand);
            if (builder_.terminated() || value == 0) {
                return 0;
            }
            sema::TyPtr ty;
            auto it = sema_.exprTypes().find(&unary);
            if (it != sema_.exprTypes().end()) {
                ty = it->second;
            }
            if (!ty) {
                return 0;
            }
            return builder_.load(mirType(ty), value);
        }

        auto value = emitExpr(*unary.operand);
        if (builder_.terminated() || value == 0) {
            return 0;
        }
        // Neg/Not -> emitExpr；按 operand 类型 scalarizeValue
        if (unary.op == UO::Neg || unary.op == UO::Not) {
            sema::TyPtr operandTy;
            auto it = sema_.exprTypes().find(unary.operand.get());
            if (it != sema_.exprTypes().end()) {
                operandTy = it->second;
            }
            value = scalarizeValue(value, operandTy);
        }
        // Neg -> 0 - value
        if (unary.op == UO::Neg) {
            auto zero = builder_.intConstant(mir::i32Ty(), 0);
            return builder_.binary(mir::Opcode::Sub, mir::i32Ty(), zero, value);
        }
        // Not -> bool: xor i1 true；整数: xor i32 -1
        if (unary.op == UO::Not) {
            auto it = sema_.exprTypes().find(unary.operand.get());
            if (it != sema_.exprTypes().end() && it->second &&
                it->second->kind == sema::Ty::Kind::Bool) {
                auto one = builder_.boolConstant(true);
                return builder_.binary(mir::Opcode::Xor, mir::i1Ty(), value, one);
            }
            auto minusOne = builder_.intConstant(mir::i32Ty(), -1);
            return builder_.binary(mir::Opcode::Xor, mir::i32Ty(), value, minusOne);
        }
        return value;
    }
    // 生成二元运算
    mir::ValueId MirGen::emitBinary(const ast::Binary& binary) {
        using BO = ast::BinaryOp;
        // 特殊分派
        if (binary.op == BO::And || binary.op == BO::Or) {
            return emitLogical(binary);
        }
        if (binary.op == BO::Eq || binary.op == BO::Ne) {
            return emitEquality(binary);
        }
        // 普通运算
        sema::TyPtr lhsTy;
        auto lit = sema_.exprTypes().find(binary.lhs.get());
        if (lit != sema_.exprTypes().end()) {
            lhsTy = lit->second;
        }
        sema::TyPtr rhsTy;
        auto rit = sema_.exprTypes().find(binary.rhs.get());
        if (rit != sema_.exprTypes().end()) {
            rhsTy = rit->second;
        }

        auto lhs = emitExpr(*binary.lhs);
        if (builder_.terminated() || lhs == 0) return 0;
        auto rhs = emitExpr(*binary.rhs);
        if (builder_.terminated() || rhs == 0) return 0;

        lhs = scalarizeValue(lhs, lhsTy);
        rhs = scalarizeValue(rhs, rhsTy);

        mir::TypePtr opTy = mirType(lhsTy);
        bool isBool = lhsTy && lhsTy->kind == sema::Ty::Kind::Bool;
        bool unsignedCmp = isUnsigned(lhsTy) || isBool;
        // 选择指令
        switch (binary.op) {
            case BO::Add: return builder_.binary(mir::Opcode::Add, opTy, lhs, rhs);
            case BO::Sub: return builder_.binary(mir::Opcode::Sub, opTy, lhs, rhs);
            case BO::Mul: return builder_.binary(mir::Opcode::Mul, opTy, lhs, rhs);
            case BO::Div:
                return builder_.binary(isUnsigned(lhsTy) ? mir::Opcode::UDiv : mir::Opcode::SDiv, opTy, lhs, rhs);
            case BO::Rem:
                return builder_.binary(isUnsigned(lhsTy) ? mir::Opcode::URem : mir::Opcode::SRem, opTy, lhs, rhs);
            case BO::BitAnd: return builder_.binary(mir::Opcode::And, opTy, lhs, rhs);
            case BO::BitOr: return builder_.binary(mir::Opcode::Or, opTy, lhs, rhs);
            case BO::BitXor: return builder_.binary(mir::Opcode::Xor, opTy, lhs, rhs);
            case BO::Shl: {
                auto count = builder_.binary(mir::Opcode::And, mir::i32Ty(), rhs, builder_.intConstant(mir::i32Ty(), 31));
                return builder_.binary(mir::Opcode::Shl, opTy, lhs, count);
            }
            case BO::Shr: {
                auto count = builder_.binary(mir::Opcode::And, mir::i32Ty(), rhs, builder_.intConstant(mir::i32Ty(), 31));
                return builder_.binary(isUnsigned(lhsTy) ? mir::Opcode::LShr : mir::Opcode::AShr, opTy, lhs, count);
            }
            case BO::Lt:
                return builder_.icmp(unsignedCmp ? mir::Opcode::ICmpULt : mir::Opcode::ICmpSLt, opTy, lhs, rhs);
            case BO::Le:
                return builder_.icmp(unsignedCmp ? mir::Opcode::ICmpULe : mir::Opcode::ICmpSLe, opTy, lhs, rhs);
            case BO::Gt:
                return builder_.icmp(unsignedCmp ? mir::Opcode::ICmpUGt : mir::Opcode::ICmpSGt, opTy, lhs, rhs);
            case BO::Ge:
                return builder_.icmp(unsignedCmp ? mir::Opcode::ICmpUGe : mir::Opcode::ICmpSGe, opTy, lhs, rhs);
            default:
                return 0;
        }
    }
    // 生成短路 && / ||
    mir::ValueId MirGen::emitLogical(const ast::Binary& binary) {
        bool isAnd = binary.op == ast::BinaryOp::And;

        auto lhs = emitExpr(*binary.lhs);
        if (builder_.terminated() || lhs == 0) {
            return 0;
        }

        auto slot = builder_.alloca(mir::i1Ty());

        auto* rhsBB = builder_.createBlock(*curFn_, freshLabel("logic.rhs."));
        auto* shortBB = builder_.createBlock(*curFn_, freshLabel("logic.short."));
        auto* endBB = builder_.createBlock(*curFn_, freshLabel("logic.end."));

        if (isAnd) {
            builder_.condBr(lhs, rhsBB, shortBB);
        } else {
            builder_.condBr(lhs, shortBB, rhsBB);
        }

        builder_.setInsertPoint(shortBB);
        builder_.store(builder_.boolConstant(!isAnd), slot, mir::i1Ty());
        builder_.br(endBB);

        builder_.setInsertPoint(rhsBB);
        auto rhs = emitExpr(*binary.rhs);
        if (!builder_.terminated() && rhs != 0) {
            builder_.store(rhs, slot, mir::i1Ty());
            builder_.br(endBB);
        }

        builder_.setInsertPoint(endBB);
        return builder_.load(mir::i1Ty(), slot);
    }
    // 生成 as 类型转换
    mir::ValueId MirGen::emitCast(const ast::Cast& cast) {
        // 求操作数
        auto value = emitExpr(*cast.operand);
        if (builder_.terminated() || value == 0) {
            return 0;
        }
        // 取源类型和目标类型
        sema::TyPtr from;
        sema::TyPtr to;
        auto fit = sema_.exprTypes().find(cast.operand.get());
        if (fit != sema_.exprTypes().end()) from = fit->second;
        auto tit = sema_.exprTypes().find(&cast);
        if (tit != sema_.exprTypes().end()) to = tit->second;
        // bool → 整数：zext
        if (from && to && from->kind == sema::Ty::Kind::Bool && to->kind == sema::Ty::Kind::Int) {
            return builder_.cast(mir::Opcode::ZExt, mir::i1Ty(), mir::i32Ty(), value);
        }
        // 整数 → bool：icmp ne 0（实际不可达）
        if (from && to && from->kind == sema::Ty::Kind::Int && to->kind == sema::Ty::Kind::Bool) {
            auto zero = builder_.intConstant(mir::i32Ty(), 0);
            return builder_.icmp(mir::Opcode::ICmpNe, mir::i32Ty(), value, zero);
        }
        // 其余：恒等返回
        return value;
    }
    // 调用与返回
    // 把函数调用表达式 Call（也就是 f(...)、Type::method(...)、Box::new(...)、Vec::new(...) 这类带括号的调用）翻译成 MIR
    mir::ValueId MirGen::emitCall(const ast::Call& call) {
        // 目标必须是 Path，否则返回 0
        auto* path = dynamic_cast<const ast::Path*>(call.target.get());
        if (!path) {
            return 0;
        }
        // Box::new / Box::clone
        // new → emitBoxNew ，clone → 取参数值后 emitCloneFromPtr(value, boxTy)
        if (path->segments.size() == 2 && path->segments[0].ident.text == "Box") {
            const std::string& fn = path->segments[1].ident.text;
            if (fn == "new") {
                return emitBoxNew(call);
            }
            if (fn == "clone" && call.args.size() == 1) {
                sema::TyPtr boxTy;
                auto it = sema_.exprTypes().find(&call);
                if (it != sema_.exprTypes().end()) {
                    boxTy = it->second;
                }
                auto value = emitExpr(*call.args[0]);
                if (builder_.terminated()) {
                    return 0;
                }
                return emitCloneFromPtr(value, boxTy);
            }
            return 0;
        }
        // Vec::new / Vec::clone / 静态方法
        // new → emitVecNew， clone → emitCloneFromPtr(value, vecTy)
        // len/push/remove 的静态形式：args[0] 是 Vec 接收者；header = emitVecHeader(args[0])；
        // 剥 Ref/Box 得到 recvTy；再调对应 Vec helper
        if (path->segments.size() == 2 && path->segments[0].ident.text == "Vec") {
            const std::string& fn = path->segments[1].ident.text;
            if (fn == "new") {
                return emitVecNew(call);
            }
            if (fn == "clone" && call.args.size() == 1) {
                sema::TyPtr vecTy;
                auto it = sema_.exprTypes().find(&call);
                if (it != sema_.exprTypes().end()) {
                    vecTy = it->second;
                }
                auto value = emitExpr(*call.args[0]);
                if (builder_.terminated()) {
                    return 0;
                }
                return emitCloneFromPtr(value, vecTy);
            }
            if (!call.args.empty()) {
                auto header = emitVecHeader(*call.args[0]);
                if (header == 0) {
                    return 0;
                }
                sema::TyPtr recvTy;
                auto rit = sema_.exprTypes().find(call.args[0].get());
                if (rit != sema_.exprTypes().end()) {
                    recvTy = rit->second;
                }
                while (recvTy && (recvTy->kind == sema::Ty::Kind::Ref ||
                                  recvTy->kind == sema::Ty::Kind::Box)) {
                    recvTy = (recvTy->kind == sema::Ty::Kind::Ref)
                                 ? recvTy->refTo
                                 : recvTy->element;
                }
                if (!recvTy || recvTy->kind != sema::Ty::Kind::Vec) {
                    return 0;
                }
                if (fn == "len" && call.args.size() == 1) {
                    return emitVecLenHeader(header);
                }
                if (fn == "push" && call.args.size() == 2) {
                    auto value = emitExpr(*call.args[1]);
                    if (builder_.terminated()) {
                        return 0;
                    }
                    sema::TyPtr actualTy;
                    auto at = sema_.exprTypes().find(call.args[1].get());
                    if (at != sema_.exprTypes().end()) {
                        actualTy = at->second;
                    }
                    value = coerceValue(value, actualTy, recvTy->element);
                    return emitVecPushHeader(header, recvTy, value);
                }
                if (fn == "remove" && call.args.size() == 2) {
                    auto index = emitExpr(*call.args[1]);
                    if (builder_.terminated()) {
                        return 0;
                    }
                    return emitVecRemoveHeader(header, recvTy, index);
                }
            }
            return 0;
        }
        // 用户结构体的关联调用 Type::method(...) / Type::fn(...)
        if (path->segments.size() == 2) {
            std::string typeName = path->segments[0].ident.text;
            if (typeName == "Self") {
                typeName = curSelfType_;
            }
            const std::string& fnName = path->segments[1].ident.text;
            if (auto* info = sema_.symbols().findStruct(typeName)) {
                auto mit = info->methods.find(fnName);
                if (mit != info->methods.end() && mit->second && mit->second->kind == sema::Ty::Kind::Fn) {
                    // // 根据 ReceiverKind 决定是否有 self、self 期望类型
                    sema::TyPtr fnTy = mit->second;
                    auto rit = info->methodReceivers.find(fnName);
                    sema::ReceiverKind rk = (rit == info->methodReceivers.end()) ? sema::ReceiverKind::None : rit->second;

                    sema::TyPtr selfExpected;
                    std::size_t selfCount = 0;
                    if (rk == sema::ReceiverKind::Value) {
                        selfExpected = sema::tyStruct(typeName);
                        selfCount = 1;
                    } else if (rk == sema::ReceiverKind::Ref || rk == sema::ReceiverKind::RefMut) {
                        selfExpected = sema::tyRef(
                            sema::tyStruct(typeName),
                            rk == sema::ReceiverKind::RefMut);
                        selfCount = 1;
                    }
                    // 逐个求值实参 + coerce 到期望类型
                    std::vector<mir::ValueId> args;
                    for (std::size_t i = 0; i < call.args.size(); ++i) {
                        auto value = emitExpr(*call.args[i]);
                        if (builder_.terminated()) {
                            return 0;
                        }
                        sema::TyPtr actualTy;
                        auto at = sema_.exprTypes().find(call.args[i].get());
                        if (at != sema_.exprTypes().end()) {
                            actualTy = at->second;
                        }
                        sema::TyPtr expectedTy;
                        if (i < selfCount) {
                            expectedTy = selfExpected;
                        } else if (i - selfCount < fnTy->params.size()) {
                            expectedTy = fnTy->params[i - selfCount];
                        }
                        value = coerceValue(value, actualTy, expectedTy);
                        args.push_back(value);
                    }
                    // // 调 rx_<Type>__<method>
                    std::string callee = "rx_" + typeName + "__" + fnName;
                    auto result = builder_.call(mirType(fnTy->ret), callee, args);
                    if (mir::isVoid(mirType(fnTy->ret))) {
                        return 0;
                    }
                    return result;
                }
                // 派生 Clone 的显式形式：Outer::clone(&a)
                if (fnName == "clone" && info->deriveClone && call.args.size() == 1) {
                    auto value = emitExpr(*call.args[0]);
                    if (builder_.terminated()) {
                        return 0;
                    }
                    return emitCloneFromPtr(value, sema::tyStruct(typeName));
                }
            }
        }
        // 单段路径的内建函数
        if (path->segments.size() != 1) {
            return 0;
        }
        const std::string& name = path->segments[0].ident.text;

        if (name == "get_i32") {
            return emitRuntimeGetI32();
        }

        if (name == "println_i32" || name == "print_i32") {
            if (call.args.empty()) {
                return 0;
            }
            auto value = emitExpr(*call.args[0]);
            if (builder_.terminated() || value == 0) {
                return 0;
            }
            mir::Global* fmt = (name == "println_i32") ? fmtNl_ : fmtPlain_;
            auto fmtValue = builder_.globalAddress(fmt);
            builder_.call(mir::voidTy(), "printf", {fmtValue, value});
            return 0;
        }
        // 普通全局函数 f(args...)
        // 查全局符号，确认是函数
        const sema::Symbol* sym = sema_.symbols().findGlobal(name);
        if (!sym || !sym->type || sym->type->kind != sema::Ty::Kind::Fn) {
            return 0;
        }
        // 逐个求值实参（从左到右）并 coerceValue 到形参类型
        std::vector<mir::ValueId> args;
        for (std::size_t i = 0; i < call.args.size(); ++i) {
            auto value = emitExpr(*call.args[i]);
            if (builder_.terminated()) {
                return 0;
            }
            sema::TyPtr actualTy;
            auto it = sema_.exprTypes().find(call.args[i].get());
            if (it != sema_.exprTypes().end()) {
                actualTy = it->second;
            }
            sema::TyPtr expectedTy = (i < sym->type->params.size()) ? sym->type->params[i] : nullptr;
            value = coerceValue(value, actualTy, expectedTy);
            args.push_back(value);
        }
        // 调 rx_<name>（用户顶层函数统一加 rx_ 前缀）
        auto result = builder_.call(mirType(sym->type->ret), "rx_" + name, args);
        // 返回 void → 0；否则返回调用结果 ValueId
        if (mir::isVoid(mirType(sym->type->ret))) {
            return 0;
        }
        return result;
    }
    // 生成 return
    mir::ValueId MirGen::emitReturn(const ast::Return& ret) {
        // 先按 curReturn_ 做必要转换
        mir::ValueId value = 0;
        sema::TyPtr actualTy;
        if (ret.value) {
            auto it = sema_.exprTypes().find(ret.value.get());
            if (it != sema_.exprTypes().end()) {
                actualTy = it->second;
            }
            value = emitExpr(*ret.value);
            value = coerceValue(value, actualTy, curReturn_);
        }
        // 交给 emitReturnValue 统一生成 ret
        emitReturnValue(value);
        return 0;
    }
    // Place 与赋值
    // 求左值的地址（可写位置）
    MirGen::Place MirGen::emitPlace(const ast::Expr& expr) {
        // 分支 1：局部变量 x
        if (auto* path = dynamic_cast<const ast::Path*>(&expr)) {
            if (path->segments.size() == 1) {
                if (Local* local = lookupLocal(path->segments[0].ident.text)) {
                    return {local->addr, local->ty};
                }
            }
            return {0, nullptr};
        }
        // 分支 2：解引用 *p
        if (auto* un = dynamic_cast<const ast::Unary*>(&expr)) {
            if (un->op == ast::UnaryOp::DeRef) {
                auto value = emitExpr(*un->operand);
                sema::TyPtr ty;
                auto it = sema_.exprTypes().find(&expr);
                if (it != sema_.exprTypes().end()) {
                    ty = it->second;
                }
                return {value, ty};
            }
        }
        // 分支 3：字段 s.f
        if (auto* field = dynamic_cast<const ast::Field*>(&expr)) {
            Place base = emitBasePlace(*field->target); // 先拿到 s 的地址
            if (builder_.terminated() || base.addr == 0 || !base.ty || base.ty->kind != sema::Ty::Kind::Struct) {
                return {0, nullptr};
            }
            const sema::StructInfo* info = sema_.symbols().findStruct(base.ty->name);
            if (!info) {
                return {0, nullptr};
            }
            auto it = std::find(info->fieldOrder.begin(), info->fieldOrder.end(), field->name);
            if (it == info->fieldOrder.end()) {
                return {0, nullptr};
            }
            auto fit = info->fieldTypes.find(field->name);
            if (fit == info->fieldTypes.end() || !fit->second) {
                return {0, nullptr};
            }
            // 字段在声明顺序里的下标
            std::size_t index = static_cast<std::size_t>(std::distance(info->fieldOrder.begin(), it));
            auto zero = builder_.intConstant(mir::i32Ty(), 0);
            auto idx = builder_.intConstant(mir::i32Ty(), static_cast<long long>(index));
            auto ptr = builder_.gep(mirType(base.ty), base.addr, {zero, idx});
            return {ptr, fit->second};
        }
        // 分支 4：下标 a[i]
        if (auto* index = dynamic_cast<const ast::Index*>(&expr)) {
            Place base = emitBasePlace(*index->target);
            if (builder_.terminated() || base.addr == 0 || !base.ty) {
                return {0, nullptr};
            }
            auto idx = emitExpr(*index->index); // 求下标值
            if (builder_.terminated() || idx == 0) {
                return {0, nullptr};
            }
            // [N x T]：gep [N x T], ptr base, i32 0, i32 idx
            if (base.ty->kind == sema::Ty::Kind::Array) {
                auto zero = builder_.intConstant(mir::i32Ty(), 0);
                auto ptr = builder_.gep(mirType(base.ty), base.addr, {zero, idx});
                return {ptr, base.ty->element};
            }
            // Vec<T>：load header → load data → gep T, data, idx
            if (base.ty->kind == sema::Ty::Kind::Vec) {
                auto header = builder_.load(mir::ptrTy(), base.addr);
                auto dataField = vecFieldPtr(header, 0);
                auto data = builder_.load(mir::ptrTy(), dataField);
                auto ptr = builder_.gep(mirType(base.ty->element), data, {idx});
                return {ptr, base.ty->element};
            }
            return {0, nullptr};
        }
        return {0, nullptr};
    }
    // 求字段/下标访问的“基地址”，并处理引用/Box
    MirGen::Place MirGen::emitBasePlace(const ast::Expr& expr) {
        Place place = emitPlace(expr);
        if (builder_.terminated()) {
            return {0, nullptr};
        }
        // 不是位置 → 求值成临时值，物化到 alloca
        if (place.addr == 0 || !place.ty) {
            auto value = emitExpr(expr);
            if (builder_.terminated() || value == 0) {
                return {0, nullptr};
            }
            sema::TyPtr ty;
            auto it = sema_.exprTypes().find(&expr);
            if (it != sema_.exprTypes().end()) {
                ty = it->second;
            }
            if (!ty) {
                return {0, nullptr};
            }
            auto mty = mirType(ty);
            if (mir::isVoid(mty)) {
                return {0, nullptr};
            }
            auto slot = builder_.alloca(mty);
            builder_.store(value, slot, mty);
            place = {slot, ty};
        }
        // 自动解引用 &T / Box<T>
        while (place.ty && (place.ty->kind == sema::Ty::Kind::Ref || place.ty->kind == sema::Ty::Kind::Box)) {
            auto ptr = builder_.load(mir::ptrTy(), place.addr);
            place.addr = ptr;
            place.ty = (place.ty->kind == sema::Ty::Kind::Ref) ? place.ty->refTo : place.ty->element;
        }

        return place;
    }
    // 读取结构体字段
    mir::ValueId MirGen::emitField(const ast::Field& field) {
        Place place = emitPlace(field);
        if (builder_.terminated() || place.addr == 0 || !place.ty) {
            return 0;
        }
        auto mty = mirType(place.ty);
        if (mir::isVoid(mty)) {
            return 0;
        }
        return builder_.load(mty, place.addr);
    }
    // 读取数组/Vec 元素
    mir::ValueId MirGen::emitIndex(const ast::Index& index) {
        Place place = emitPlace(index);
        if (builder_.terminated() || place.addr == 0 || !place.ty) {
            return 0;
        }
        auto mty = mirType(place.ty);
        if (mir::isVoid(mty)) {
            return 0;
        }
        return builder_.load(mty, place.addr);
    }
    // 把结构体字面量 S { x: 1, y: 2 } 翻译成 MIR
    mir::ValueId MirGen::emitStructLit(const ast::StructLit& lit) {
        // 取类型和结构体信息
        sema::TyPtr ty;
        auto it = sema_.exprTypes().find(&lit);
        if (it != sema_.exprTypes().end()) {
            ty = it->second;
        }
        if (!ty || ty->kind != sema::Ty::Kind::Struct) {
            return 0;
        }
        const sema::StructInfo* info = sema_.symbols().findStruct(ty->name);
        if (!info) {
            return 0;
        }
        // 分配栈上临时结构体
        auto mty = mirType(ty);
        auto slot = builder_.alloca(mty);
        // 逐个字段求值并写入
        for (const auto& fi : lit.fields) {
            auto fit = info->fieldTypes.find(fi.name);
            if (fit == info->fieldTypes.end() || !fit->second) {
                emitExpr(*fi.value);
                continue;
            }
            auto pos = std::find(info->fieldOrder.begin(), info->fieldOrder.end(), fi.name);
            if (pos == info->fieldOrder.end()) {
                emitExpr(*fi.value);
                continue;
            }
            auto value = emitExpr(*fi.value);
            if (builder_.terminated()) {
                return 0;
            }
            std::size_t index = static_cast<std::size_t>(std::distance(info->fieldOrder.begin(), pos));
            auto zero = builder_.intConstant(mir::i32Ty(), 0);
            auto idx = builder_.intConstant(mir::i32Ty(), static_cast<long long>(index));
            auto ptr = builder_.gep(mty, slot, {zero, idx});
            auto fieldTy = mirType(fit->second);
            if (!mir::isVoid(fieldTy)) {
                builder_.store(value, ptr, fieldTy);
            }
        }
        // 返回结构体值
        return builder_.load(mty, slot);
    }
    // 把数组字面量 [e0, e1, ..., e_{n-1}] 翻译成 MIR
    mir::ValueId MirGen::emitArrayLit(const ast::ArrayLit& lit) {
        // 取数组类型
        sema::TyPtr ty;
        auto it = sema_.exprTypes().find(&lit);
        if (it != sema_.exprTypes().end()) {
            ty = it->second;
        }
        if (!ty || ty->kind != sema::Ty::Kind::Array) {
            return 0;
        }
        auto mty = mirType(ty);
        auto slot = builder_.alloca(mty);
        // 逐个元素求值并写入
        for (std::size_t i = 0; i < lit.elements.size(); ++i) {
            auto value = emitExpr(*lit.elements[i]);
            if (builder_.terminated()) {
                return 0;
            }
            auto zero = builder_.intConstant(mir::i32Ty(), 0);
            auto idx = builder_.intConstant(mir::i32Ty(),
                                            static_cast<long long>(i));
            auto ptr = builder_.gep(mty, slot, {zero, idx});
            auto elemTy = mirType(ty->element);
            if (!mir::isVoid(elemTy)) {
                builder_.store(value, ptr, elemTy);
            }
        }
        // 整个数组作为值返回
        return builder_.load(mty, slot);
    }
    // 把重复数组字面量 [v; N] 翻译成 MIR
    mir::ValueId MirGen::emitArrayRepeat(const ast::ArrayRepeat& repeat) {
        // 类型与长度来源
        sema::TyPtr ty;
        auto it = sema_.exprTypes().find(&repeat);
        if (it != sema_.exprTypes().end()) {
            ty = it->second;
        }
        if (!ty || ty->kind != sema::Ty::Kind::Array) {
            return 0;
        }
        // 分配数组槽
        auto mty = mirType(ty);
        auto slot = builder_.alloca(mty);
        // 元素只求值一次
        auto value = emitExpr(*repeat.element);
        if (builder_.terminated()) {
            return 0;
        }
        auto elemTy = mirType(ty->element);
        // 展开写 N 份
        for (std::size_t i = 0; i < ty->len; ++i) {
            auto zero = builder_.intConstant(mir::i32Ty(), 0);
            auto idx = builder_.intConstant(mir::i32Ty(), static_cast<long long>(i));
            auto ptr = builder_.gep(mty, slot, {zero, idx});
            if (!mir::isVoid(elemTy)) {
                builder_.store(value, ptr, elemTy);
            }
        }
        // 返回数组值
        return builder_.load(mty, slot);
    }
    // 生成赋值和复合赋值
    mir::ValueId MirGen::emitAssign(const ast::Assign& assign) {
        // 普通赋值 lhs = rhs
        if (assign.op == ast::AssignOp::Assign) {
            // 普通赋值右值优先
            auto value = emitExpr(*assign.rhs);
            if (builder_.terminated()) {
                return 0;
            }
            // 再求左值地址
            Place place = emitPlace(*assign.lhs);
            if (place.addr == 0 || !place.ty) {
                return 0;
            }
            // 隐式 coercion（右值 → 左值类型）
            sema::TyPtr actualTy;
            auto it = sema_.exprTypes().find(assign.rhs.get());
            if (it != sema_.exprTypes().end()) {
                actualTy = it->second;
            }
            value = coerceValue(value, actualTy, place.ty);
            // 写入
            builder_.store(value, place.addr, mirType(place.ty));
            return 0;
        }
        // 复合赋值 lhs op= rhs
        // 先求左值地址
        Place place = emitPlace(*assign.lhs);
        if (place.addr == 0 || !place.ty) {
            return 0;
        }
        // 读旧值
        auto old = builder_.load(mirType(place.ty), place.addr);
        // 再求右值
        auto rhs = emitExpr(*assign.rhs);
        if (builder_.terminated()) {
            return 0;
        }
        // 右值若带引用，先 load 成标量
        sema::TyPtr rhsTy;
        auto rit = sema_.exprTypes().find(assign.rhs.get());
        if (rit != sema_.exprTypes().end()) {
            rhsTy = rit->second;
        }
        rhs = scalarizeValue(rhs, rhsTy);
        // 把 AssignOp 映射成 Opcode（按左值类型选有符号/无符号版本）
        mir::Opcode op = mir::Opcode::Add;
        switch (assign.op) {
            case ast::AssignOp::AddAssign: op = mir::Opcode::Add; break;
            case ast::AssignOp::SubAssign: op = mir::Opcode::Sub; break;
            case ast::AssignOp::MulAssign: op = mir::Opcode::Mul; break;
            case ast::AssignOp::DivAssign:
                op = isUnsigned(place.ty) ? mir::Opcode::UDiv : mir::Opcode::SDiv;
                break;
            case ast::AssignOp::RemAssign:
                op = isUnsigned(place.ty) ? mir::Opcode::URem : mir::Opcode::SRem;
                break;
            case ast::AssignOp::BitAndAssign: op = mir::Opcode::And; break;
            case ast::AssignOp::BitOrAssign: op = mir::Opcode::Or; break;
            case ast::AssignOp::BitXorAssign: op = mir::Opcode::Xor; break;
            case ast::AssignOp::ShlAssign: op = mir::Opcode::Shl; break;
            case ast::AssignOp::ShrAssign:
                op = isUnsigned(place.ty) ? mir::Opcode::LShr : mir::Opcode::AShr;
                break;
            default: break;
        }
        // 移位量掩码 & 31（防止 LLVM 移位 >= 32 的未定义行为）
        if (op == mir::Opcode::Shl || op == mir::Opcode::LShr || op == mir::Opcode::AShr) {
            rhs = builder_.binary(mir::Opcode::And, mir::i32Ty(), rhs, builder_.intConstant(mir::i32Ty(), 31));
        }
        // 计算并写回
        auto mty = mirType(place.ty);
        auto result = builder_.binary(op, mty, old, rhs);
        builder_.store(result, place.addr, mty);
        return 0;
    }
    // 控制流
    // 生成 if 表达式，支持有值/无值
    mir::ValueId MirGen::emitIf(const ast::If& node) {
        // 取类型、求条件
        sema::TyPtr ty;
        auto it = sema_.exprTypes().find(&node);
        if (it != sema_.exprTypes().end()) {
            ty = it->second;
        }
        auto mty = mirType(ty);

        auto cond = emitExpr(*node.condition);
        if (builder_.terminated() || cond == 0) {
            return 0;
        }
        // 需要时分配结果槽
        mir::ValueId slot = 0;
        if (!mir::isVoid(mty)) {
            slot = builder_.alloca(mty);
        }
        // 建三个块、发条件分支
        auto* thenBB = builder_.createBlock(*curFn_, freshLabel("if.then."));
        auto* elseBB = builder_.createBlock(*curFn_, freshLabel("if.else."));
        auto* endBB = builder_.createBlock(*curFn_, freshLabel("if.end."));

        builder_.condBr(cond, thenBB, elseBB);
        // then 分支
        builder_.setInsertPoint(thenBB);
        auto thenValue = emitBlock(*node.thenBlock, true);
        if (!builder_.terminated()) {
            if (slot != 0) {
                builder_.store(thenValue, slot, mty);
            }
            builder_.br(endBB);
        }
        // else 分支
        builder_.setInsertPoint(elseBB);
        mir::ValueId elseValue = 0;
        if (node.elseBranch) {
            if (auto* block = dynamic_cast<const ast::Block*>(node.elseBranch.get())) {
                elseValue = emitBlock(*block, true);
            } else {
                elseValue = emitExpr(*node.elseBranch);
            }
        }
        if (!builder_.terminated()) {
            if (slot != 0) {
                builder_.store(elseValue, slot, mty);
            }
            builder_.br(endBB);
        }
        // 汇合、取结果
        builder_.setInsertPoint(endBB);
        if (slot != 0) {
            return builder_.load(mty, slot);
        }
        return 0;
    }
    // 生成 while 循环
    mir::ValueId MirGen::emitWhile(const ast::While& node) {
        // 先建三个块
        auto* condBB = builder_.createBlock(*curFn_, freshLabel("while.cond."));
        auto* bodyBB = builder_.createBlock(*curFn_, freshLabel("while.body."));
        auto* endBB = builder_.createBlock(*curFn_, freshLabel("while.end."));
        // 登记循环上下文（供 break/continue 用）
        loops_.push_back({endBB, condBB, 0, sema::tyUnit()});
        // 进入条件块
        builder_.br(condBB);
        // 条件块：求值 + 条件分支
        builder_.setInsertPoint(condBB);
        auto cond = emitExpr(*node.condition);
        if (!builder_.terminated()) {
            builder_.condBr(cond, bodyBB, endBB);
        }
        // 循环体块
        builder_.setInsertPoint(bodyBB);
        emitBlock(*node.body, true);
        if (!builder_.terminated()) {
            builder_.br(condBB);
        }
        // 出口块
        builder_.setInsertPoint(endBB);
        loops_.pop_back();
        return 0;
    }
    // 生成 loop，支持 break value
    mir::ValueId MirGen::emitLoop(const ast::Loop& node) {
        //  取类型、按需分配结果槽
        sema::TyPtr ty;
        auto it = sema_.exprTypes().find(&node);
        if (it != sema_.exprTypes().end()) {
            ty = it->second;
        }
        auto mty = mirType(ty);

        mir::ValueId slot = 0;
        if (!mir::isVoid(mty)) {
            slot = builder_.alloca(mty);
        }
        // 建 body / end 两块
        auto* bodyBB = builder_.createBlock(*curFn_, freshLabel("loop.body."));
        auto* endBB = builder_.createBlock(*curFn_, freshLabel("loop.end."));
        // 登记循环上下文
        loops_.push_back({endBB, bodyBB, slot, ty});
        // 进入循环体
        builder_.br(bodyBB);
        builder_.setInsertPoint(bodyBB);
        emitBlock(*node.body, true);
        if (!builder_.terminated()) {
            builder_.br(bodyBB);
        }
        // 出口
        loops_.pop_back();
        builder_.setInsertPoint(endBB);
        if (slot != 0) {
            return builder_.load(mty, slot);
        }
        return 0;
    }
    // 生成 break，可带值
    mir::ValueId MirGen::emitBreak(const ast::Break& node) {
        if (loops_.empty()) {
            return 0;
        }
        LoopCtx ctx = loops_.back();
        if (node.value) {
            auto value = emitExpr(*node.value);
            if (ctx.resultSlot != 0 && value != 0) {
                builder_.store(value, ctx.resultSlot, mirType(ctx.ty)); // 存 break 值
            }
        }
        builder_.br(ctx.breakBlock);
        return 0;
    }
    // 生成 continue
    mir::ValueId MirGen::emitContinue(const ast::Continue&) {
        if (!loops_.empty()) {
            builder_.br(loops_.back().continueBlock);
        }
        return 0;
    }
    // 统一生成函数返回指令
    void MirGen::emitReturnValue(mir::ValueId value) {
        if (!curReturn_ || curReturn_->kind == sema::Ty::Kind::Unit || curReturn_->kind == sema::Ty::Kind::Never) {
            builder_.retVoid();
            return;
        }

        if (value == 0) {
            if (curReturn_->kind == sema::Ty::Kind::Bool) {
                value = builder_.boolConstant(false);
            } else {
                value = builder_.intConstant(mir::i32Ty(), 0);
            }
        }
        builder_.ret(value);
    }
    // IO
    // 生成 get_i32()：从标准输入读一个整数
    mir::ValueId MirGen::emitRuntimeGetI32() {
        auto addr = builder_.alloca(mir::i32Ty());
        auto fmtValue = builder_.globalAddress(fmtIn_);
        builder_.call(mir::i32Ty(), "scanf", {fmtValue, addr});
        return builder_.load(mir::i32Ty(), addr);
    }
} // namespace rx::mirgen
