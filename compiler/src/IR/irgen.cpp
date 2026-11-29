#include "IR/irgen.h"
#include <algorithm>
#include <cctype>
#include <string>
#include <cstdlib>

namespace rx::ir {
    namespace {
        long long intValue(const std::string& text) {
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
                if (base == 8)  return c >= '0' && c <= '7';
                if (base == 2)  return c == '0' || c == '1';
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
            return std::strtoll(digits.c_str(), nullptr, base);
        }
    }
    // 辅助空值
    std::string zeroValue(const std::string& ty) {
        if (ty == "i1") {
            return "false";
        }
        if (ty == "ptr") {
            return "null";
        }
        if (!ty.empty() && (ty[0] == '%' || ty[0] == '[')) {
            return "zeroinitializer";
        }
        return "0";
    }
    // 类型辅助
    std::string IrGen::llvmType(const sema::TyPtr& ty) {
        if (!ty) {
            return "i32";
        }
        switch (ty->kind) {
            case sema::Ty::Kind::Unit: return "void";
            case sema::Ty::Kind::Bool: return "i1";
            case sema::Ty::Kind::Ref:
            case sema::Ty::Kind::Box: return "ptr";
            case sema::Ty::Kind::Array: return "[" + std::to_string(ty->len) + " x " + llvmType(ty->element) + "]";
            case sema::Ty::Kind::Struct: return "%struct." + ty->name;
            case sema::Ty::Kind::Vec: return "ptr";
            case sema::Ty::Kind::Fn: return "ptr";
            case sema::Ty::Kind::Int:
            case sema::Ty::Kind::Never:
            case sema::Ty::Kind::Error:
            default:
                return "i32";
        }
    }

    bool IrGen::isUnsigned(const sema::TyPtr& ty) {
        return ty && ty->kind == sema::Ty::Kind::Int && !ty->name.empty() && ty->name[0] == 'u';
    }

    bool IrGen::isUnitType(const sema::TyPtr& ty) {
        return !ty || ty->kind == sema::Ty::Kind::Unit;
    }

    // 模块
    void IrGen::emitCrate(const ast::Crate& crate) {
        line("; ModuleID = 'rx'");
        line("source_filename = \"rx\"");
        line("");
        // printf("%d\n") / printf("%d") / scanf("%d")
        line("@fmt_i32_nl = private unnamed_addr constant [4 x i8] c\"%d\\0A\\00\"");
        line("@fmt_i32    = private unnamed_addr constant [3 x i8] c\"%d\\00\"");
        line("@fmt_i32_in = private unnamed_addr constant [3 x i8] c\"%d\\00\"");
        line("");
        // REIMU 提供 C libc
        line("declare i32 @printf(ptr, ...)");
        line("declare i32 @scanf(ptr, ...)");
        line("declare ptr @malloc(i32)");
        line("declare void @free(ptr)");
        line("");
        // 结构体类型必须在任何函数定义之前出现
        emitStructTypes();
        line("");
        for (auto& item : crate.items) {
            if (auto* fn = dynamic_cast<const ast::FunctionDef*>(item.get())) {
                emitFunction(*fn);
                continue;
            }
            if (auto* impl = dynamic_cast<const ast::Impl*>(item.get())) {
                std::string typeName = implTargetName(*impl);
                if (typeName.empty()) {
                    continue;
                }
                for (auto& sub : impl->items) {
                    if (auto* m = dynamic_cast<const ast::FunctionDef*>(sub.get())) {
                        emitMethodFunction(typeName, *m);
                    }
                    // impl 里的 const 已经在 Sema 求值，不需要 emit
                }
            }
        }
        // REIMU 从全局 main 启动；用户 main 改名 rx_main
        if (sema_.symbols().findGlobal("main")) {
            line("define i32 @main() {");
            line("entry:");
            line("  call void @rx_main()");
            line("  ret i32 0");
            line("}");
        }
    }
    // 函数
    void IrGen::emitFunction(const ast::FunctionDef& fn) {
        const sema::Symbol* sym = sema_.symbols().findGlobal(fn.name);
        if (!sym || !sym->type || sym->type->kind != sema::Ty::Kind::Fn) {
            return;
        }

        emitFunctionCommon(
            fn,
            "rx_" + fn.name,
            sym->type,
            "",                          // 顶层函数没有 Self
            sema::ReceiverKind::None
        );
    }
    // 方法查找
    void IrGen::emitMethodFunction(const std::string& typeName,
                                   const ast::FunctionDef& fn) {
        const sema::StructInfo* info = sema_.symbols().findStruct(typeName);
        if (!info) {
            return;
        }

        auto it = info->methods.find(fn.name);
        if (it == info->methods.end() || !it->second) {
            return;
        }

        auto rit = info->methodReceivers.find(fn.name);
        sema::ReceiverKind rk =
            (rit == info->methodReceivers.end())
                ? sema::ReceiverKind::None
                : rit->second;

        emitFunctionCommon(
            fn,
            "rx_" + typeName + "__" + fn.name,
            it->second,
            typeName,
            rk
        );
    }
    void IrGen::emitFunctionCommon(const ast::FunctionDef& fn, const std::string& irName, sema::TyPtr fnTy, const std::string& selfType, sema::ReceiverKind receiver) {
        if (!fnTy || fnTy->kind != sema::Ty::Kind::Fn) {
            return;
        }
        sema::TyPtr savedReturn = curReturn_;
        bool savedTerminated = terminated_;
        std::string savedSelf = curSelfType_;
        curReturn_ = fnTy->ret;
        curSelfType_ = selfType;
        terminated_ = false;
        scopes_.clear();
        scopes_.emplace_back();
        std::string params;
        // self 参数
        bool hasSelf = (receiver != sema::ReceiverKind::None);
        sema::TyPtr selfTy;
        std::string selfTyName;
        if (hasSelf) {
            sema::TyPtr structTy = sema::tyStruct(selfType);
            if (receiver == sema::ReceiverKind::Value) {
                selfTy = structTy;
            } else {
                selfTy = sema::tyRef(
                    structTy,
                    receiver == sema::ReceiverKind::RefMut
                );
            }
            selfTyName = llvmType(selfTy);
            params += selfTyName + " %self";
        }
        // 普通参数
        for (std::size_t i = 0; i < fn.params.params.size(); ++i) {
            sema::TyPtr pty = (i < fnTy->params.size()) ? fnTy->params[i] : sema::tyInt("i32");
            if (!params.empty()) {
                params += ", ";
            }
            params += llvmType(pty) + " %a" + std::to_string(i);
        }
        line("define " + llvmType(curReturn_) + " @" + irName + "(" + params + ") {");
        line("entry:");
        // self alloca + 绑定名字 "self"
        if (hasSelf) {
            std::string addr = freshSlot();
            line("  " + addr + " = alloca " + selfTyName);
            line("  store " + selfTyName + " %self, ptr " + addr);
            scopes_.back()["self"] = Local{addr, selfTy};
        }
        // 普通参数 alloca
        for (std::size_t i = 0; i < fn.params.params.size(); ++i) {
            sema::TyPtr pty = (i < fnTy->params.size()) ? fnTy->params[i] : sema::tyInt("i32");
            std::string addr = freshSlot();
            line("  " + addr + " = alloca " + llvmType(pty));
            line("  store " + llvmType(pty) + " %a" +
                 std::to_string(i) + ", ptr " + addr);

            scopes_.back()[fn.params.params[i].binding.name] =
                Local{addr, pty};
        }

        if (fn.body) {
            Value v = emitBlock(*fn.body, false);

            if (!terminated_) {
                emitReturnValue(v);
                terminated_ = true;
            }
        }

        if (!terminated_) {
            if (isUnitType(curReturn_)) {
                line("  ret void");
            } else {
                std::string ty = llvmType(curReturn_);
                line("  ret " + ty + " " + zeroValue(ty));
            }
        }

        line("}");
        line("");

        scopes_.pop_back();
        curReturn_ = savedReturn;
        terminated_ = savedTerminated;
        curSelfType_ = savedSelf;
    }
    std::string IrGen::implTargetName(const ast::Impl& impl) {
        const ast::Type* t = impl.target.get();
        // impl (S) 允许括号
        while (auto* p = dynamic_cast<const ast::ParenType*>(t)) {
            t = p->inner.get();
        }
        auto* tp = dynamic_cast<const ast::TypePath*>(t);
        if (!tp || tp->segments.empty()) {
            return "";
        }
        // impl<'a> View<'a> -> "View"
        return tp->segments.back().ident.text;
    }
    // 语句
    void IrGen::emitStmt(const ast::Stmt& s) {
        if (terminated_) {
            return;
        }
        if (auto* l = dynamic_cast<const ast::LetStmt*>(&s)) {
            // 初值默认是 i32 0；没有初值时使用这个占位。
            Value v{"0", nullptr};
            if (l->init) {
                v = emitExpr(*l->init);
            }
            // 例如 let x = return 1; 这种，return 后不需要再分配变量。
            if (terminated_) {
                return;
            }

            sema::TyPtr ty = v.ty ? v.ty : sema::tyInt("i32");
            std::string addr = freshSlot();
            line("  " + addr + " = alloca " + llvmType(ty));
            line("  store " + llvmType(ty) + " " + v.reg + ", ptr " + addr);
            scopes_.back()[l->binding.name] = Local{addr, ty};
            return;
        }

        if (auto* es = dynamic_cast<const ast::ExprStmt*>(&s)) {
            emitExpr(*es->expr);
            return;
        }
    }

    // 表达式分派
    IrGen::Value IrGen::emitExpr(const ast::Expr& e) {
        if (auto* n = dynamic_cast<const ast::Literal*>(&e)) return emitLiteral(*n);
        if (auto* n = dynamic_cast<const ast::Path*>(&e)) return emitPath(*n);
        if (auto* n = dynamic_cast<const ast::Binary*>(&e)) return emitBinary(*n);
        if (auto* n = dynamic_cast<const ast::Unary*>(&e)) return emitUnary(*n);
        if (auto* n = dynamic_cast<const ast::Cast*>(&e)) return emitCast(*n);
        if (auto* n = dynamic_cast<const ast::Call*>(&e)) return emitCall(*n);
        if (auto* n = dynamic_cast<const ast::Return*>(&e)) return emitReturn(*n);
        if (auto* n = dynamic_cast<const ast::Assign*>(&e)) return emitAssign(*n);
        if (auto* n = dynamic_cast<const ast::Block*>(&e)) return emitBlock(*n, true);
        if (auto* n = dynamic_cast<const ast::If*>(&e)) return emitIf(*n);
        if (auto* n = dynamic_cast<const ast::Loop*>(&e)) return emitLoop(*n);
        if (auto* n = dynamic_cast<const ast::While*>(&e)) return emitWhile(*n);
        if (auto* n = dynamic_cast<const ast::Break*>(&e)) return emitBreak(*n);
        if (auto* n = dynamic_cast<const ast::Continue*>(&e)) return emitContinue(*n);
        if (auto* n = dynamic_cast<const ast::Field*>(&e)) return emitField(*n);
        if (auto* n = dynamic_cast<const ast::StructLit*>(&e)) return emitStructLit(*n);
        if (dynamic_cast<const ast::UnitExpr*>(&e)) return {"", sema::tyUnit()};
        if (auto* n = dynamic_cast<const ast::ArrayLit*>(&e)) return emitArrayLit(*n);
        if (auto* n = dynamic_cast<const ast::ArrayRepeat*>(&e)) return emitArrayRepeat(*n);
        if (auto* n = dynamic_cast<const ast::Index*>(&e)) return emitIndex(*n);
        if (auto* n = dynamic_cast<const ast::MethodCall*>(&e)) return emitMethodCall(*n);
        return {"0", sema::tyInt("i32")};
    }

    IrGen::Value IrGen::emitLiteral(const ast::Literal& lit) {
        sema::TyPtr ty = sema_.exprTypes().at(&lit);
        if (lit.kind == ast::LiteralKind::Bool) {
            return {lit.text == "true" ? "1" : "0", ty};
        }
        return {std::to_string(intValue(lit.text)), ty};
    }

    IrGen::Value IrGen::emitPath(const ast::Path& p) {
        if (p.segments.empty()) {
            return {"0", sema::tyInt("i32")};
        }
        // 1. 单段路径先查局部变量
        // 局部变量必须优先，因为它可以遮蔽全局常量。
        if (p.segments.size() == 1) {
            const std::string& name = p.segments[0].ident.text;
            if (Local* local = lookupLocal(name)) {
                std::string t = tmp();
                line("  " + t + " = load " + llvmType(local->ty) +
                     ", ptr " + local->addr);
                return {t, local->ty};
            }
        }
        // 2. 再查常量
        std::string key;
        if (p.segments.size() == 1) {
            key = p.segments[0].ident.text;
        } else if (p.segments.size() == 2) {
            std::string first = p.segments[0].ident.text;
            // 方法体里的 Self::START
            if (first == "Self") {
                first = curSelfType_;
            }
            key = first + "::" + p.segments[1].ident.text;
        } else {
            return {"0", sema::tyInt("i32")};
        }
        const auto& consts = sema_.constValues();
        auto it = consts.find(key);
        if (it != consts.end()) {
            const sema::ConstValue& cv = it->second;
            // bool 常量用 true/false
            if (cv.type && cv.type->kind == sema::Ty::Kind::Bool) {
                return {cv.value ? "true" : "false", cv.type};
            }
            // 整数常量直接内联成立即数
            return {std::to_string(cv.value), cv.type};
        }
        // 3. 仍然找不到：保持原来的 typed zero fallback。
        sema::TyPtr ty = sema_.exprTypes().at(&p);
        if (ty && (ty->kind == sema::Ty::Kind::Ref || ty->kind == sema::Ty::Kind::Box)) {
            return {"null", ty};
          }
        if (ty && ty->kind == sema::Ty::Kind::Bool) {
            return {"false", ty};
        }
        return {"0", ty};
    }

    IrGen::Value IrGen::emitUnary(const ast::Unary& u) {
        using UO = ast::UnaryOp;
        // &x / &mut x：结果是 x 的地址，类型是 Sema 记录的引用类型
        if (u.op == UO::Ref || u.op == UO::RefMut) {
            Place p = emitPlace(*u.operand);
            if (terminated_) {
                return {"", sema_.exprTypes().at(&u)};
            }
            // 操作数是位置：直接返回地址
            // 例如 &x -> %s0
            if (!p.addr.empty()) {
                return {p.addr, sema_.exprTypes().at(&u)};
            }
            // 操作数不是位置，例如 &2：
            // 先给值分配一个临时栈槽，存进去，再把栈槽地址作为引用。
            Value v = emitExpr(*u.operand);
            if (terminated_) {
                return {"", sema_.exprTypes().at(&u)};
            }
            std::string slot = freshSlot();
            line("  " + slot + " = alloca " + llvmType(v.ty));
            line("  store " + llvmType(v.ty) + " " + v.reg + ", ptr " + slot);
            return {slot, sema_.exprTypes().at(&u)};
        }
        // *p：p.reg 是 ptr，load 出被指向的值。
        if (u.op == UO::DeRef) {
            Value v = emitExpr(*u.operand);
            if (terminated_) {
                return {"", sema_.exprTypes().at(&u)};
            }
            sema::TyPtr ty = sema_.exprTypes().at(&u);
            std::string t = tmp();
            line("  " + t + " = load " + llvmType(ty) + ", ptr " + v.reg);
            return {t, ty};
        }
        // 其它一元运算先求操作数。
        Value v = emitExpr(*u.operand);
        if (terminated_) {
            return {"", sema_.exprTypes().at(&u)};
        }
        // 标量引用参与标量一元运算时自动 load
        if (u.op == UO::Neg || u.op == UO::Not) {
            v = scalarize(v);
        }
        std::string t = tmp();
        // -x
        if (u.op == UO::Neg) {
            line("  " + t + " = sub i32 0, " + v.reg);
            return {t, v.ty};
        }
        // !x
        if (u.op == UO::Not) {
            if (v.ty && v.ty->kind == sema::Ty::Kind::Bool) {
                line("  " + t + " = xor i1 " + v.reg + ", true");
            } else {
                line("  " + t + " = xor i32 " + v.reg + ", -1");
            }
            return {t, v.ty};
        }
        return v;
    }

    IrGen::Value IrGen::emitCast(const ast::Cast& c) {
        Value v = emitExpr(*c.operand);
        sema::TyPtr to = sema_.exprTypes().at(&c);
        if (terminated_) {
            return {"", to};
        }
        // bool -> int
        if (v.ty && v.ty->kind == sema::Ty::Kind::Bool && to && to->kind == sema::Ty::Kind::Int) {
            std::string t = tmp();
            line("  " + t + " = zext i1 " + v.reg + " to " + llvmType(to));
            return {t, to};
        }
        // int->bool
        if (v.ty && v.ty->kind == sema::Ty::Kind::Int && to && to->kind == sema::Ty::Kind::Bool) {
            std::string t = tmp();
            line("  " + t + " = icmp ne " + llvmType(v.ty) +
                 " " + v.reg + ", 0");
            return {t, to};
            }
        // 32 位整数之间是恒等转换
        return {v.reg, to};
    }

    IrGen::Value IrGen::emitBinary(const ast::Binary& b) {
        if (b.op == ast::BinaryOp::And || b.op == ast::BinaryOp::Or) {
            return emitLogical(b);
        }
        sema::TyPtr ty = sema_.exprTypes().at(&b);
        Value l = scalarize(emitExpr(*b.lhs));
        if (terminated_) {
            return {"", ty};
        }
        Value r = scalarize(emitExpr(*b.rhs));
        if (terminated_) {
            return {"", ty};
        }
        return emitBinaryOp(b.op, l, r, ty);
    }

    IrGen::Value IrGen::emitCall(const ast::Call& c) {
        auto* p = dynamic_cast<const ast::Path*>(c.target.get());
        if (!p) {
            return {"0", sema::tyInt("i32")};
        }
        // Box::<T>::new / Box::<T>::clone
        if (p->segments.size() == 2) {
            const std::string& tyName = p->segments[0].ident.text;
            const std::string& fnName = p->segments[1].ident.text;

            if (tyName == "Box") {
                if (fnName == "new") {
                    return emitBoxNew(c);
                }
                if (fnName == "clone") {
                    return emitBoxClone(c);
                }
            }
        }
        if (p->segments.size() == 2) {
            std::string typeName = p->segments[0].ident.text;
            if (typeName == "Self") {
                typeName = curSelfType_;
            }
            const std::string& fnName = p->segments[1].ident.text;
            if (auto* info = sema_.symbols().findStruct(typeName)) {
                auto it = info->methods.find(fnName);
                if (it != info->methods.end() && it->second && it->second->kind == sema::Ty::Kind::Fn) {
                    sema::TyPtr fnTy = it->second;
                    std::string args;
                    for (std::size_t i = 0; i < c.args.size(); ++i) {
                        Value a = emitExpr(*c.args[i]);
                        if (terminated_) {
                            return {"", fnTy->ret};
                        }
                        if (i) {
                            args += ", ";
                        }
                        args += llvmType(a.ty) + " " + a.reg;
                    }
                    std::string callee =
                        "rx_" + typeName + "__" + fnName;
                    if (isUnitType(fnTy->ret)) {
                        line("  call void @" + callee + "(" + args + ")");
                        return {"", sema::tyUnit()};
                    }
                    std::string t = tmp();
                    line("  " + t + " = call " + llvmType(fnTy->ret) + " @" + callee + "(" + args + ")");
                    return {t, fnTy->ret};
                }
            }
        }
        if (p->segments.size() != 1) {
            return {"0", sema::tyInt("i32")};
        }
        const std::string name = p->segments[0].ident.text;
        if (name == "get_i32") {
            return emitRuntimeGetI32(c);
        }

        if (name == "println_i32" || name == "print_i32") {
            if (c.args.empty()) return {"", sema::tyUnit()};
            Value v = emitExpr(*c.args[0]);
            if (terminated_) {
                return {"", sema::tyUnit()};
            }
            emitPrint(name == "println_i32" ? "fmt_i32_nl" : "fmt_i32", v.reg);
            return {"", sema::tyUnit()};
        }

        const sema::Symbol* sym = sema_.symbols().findGlobal(name);
        if (!sym || !sym->type || sym->type->kind != sema::Ty::Kind::Fn) {
            return {"0", sema::tyInt("i32")};
        }
        sema::TyPtr fnTy = sym->type;
        std::string args;
        for (std::size_t i = 0; i < c.args.size(); ++i) {
            Value a = emitExpr(*c.args[i]);
            if (terminated_) {
                return {"", sema_.exprTypes().at(&c)};
            }
            if (i) {
                args += ", ";
            }
            args += llvmType(a.ty) + " " + a.reg;
        }

        if (isUnitType(fnTy->ret)) {
            line("  call void @rx_" + name + "(" + args + ")");
            return {"", sema::tyUnit()};
        }

        std::string t = tmp();
        line("  " + t + " = call " + llvmType(fnTy->ret) + " @rx_" + name + "(" + args + ")");
        return {t, fnTy->ret};
    }

    IrGen::Value IrGen::emitReturn(const ast::Return& r) {
        Value v{"", sema::tyUnit()};
        if (r.value) {
            v = emitExpr(*r.value);
            if (terminated_) {
                return {"", sema::tyUnit()};
            }
            emitReturnValue(v);
        } else {
            emitReturnValue({"", sema::tyUnit()});
        }
        terminated_ = true;
        return {"", sema::tyUnit()};
    }

    IrGen::Value IrGen::emitBlock(const ast::Block &b, bool createsScope) {
        // 函数最外层块不新建作用域：emitFunction 已经建好函数级作用域。
        // 普通 { ... } 块、if 分支、循环体则新建一层。
        if (createsScope) {
            scopes_.emplace_back();
        }
        // Rx 有两种块尾：
        // 1. b.tail != nullptr：显式尾表达式
        // 2. 最后一条 ExprStmt 且 hasSemi == false：隐式尾表达式
        // 隐式尾必须从普通语句循环里排除，否则会被先当语句求值一次，
        // 后面又当尾表达式求值一次，副作用会重复。
        const ast::Stmt* implicitTail = nullptr;
        if (!b.tail && !b.stmts.empty()) {
            auto* es = dynamic_cast<const ast::ExprStmt*>(b.stmts.back().get());
            if (es && !es->hasSemi) {
                implicitTail = es;
            }
        }
        // 生成普通语句。
        for (auto& st : b.stmts) {
            if (terminated_) {
                break;
            }
            // 隐式尾表达式留到后面作为“值”处理，不当普通语句处理。
            if (st.get() == implicitTail) {
                break;
            }
            emitStmt(*st);
        }
        // 块的默认结果类型是 ()。
        Value result{"", sema::tyUnit()};
        // 如果当前块没有被 return/break/continue 终止，才生成尾表达式。
        if (!terminated_) {
            if (b.tail) {
                result = emitExpr(*b.tail);
            } else if (implicitTail) {
                auto* es = static_cast<const ast::ExprStmt*>(implicitTail);
                result = emitExpr(*es->expr);
            }
        }
        // 退出作用域，只弹符号表，不回收 LLVM alloca
        // 栈槽在函数结束前都有效，生命周期由 Sema 检查
        if (createsScope) {
            scopes_.pop_back();
        }
        return result;
    }

    IrGen::Place IrGen::emitPlace(const ast::Expr &e) {
        // 局部变量：直接返回它的 alloca 地址
        if (auto* p = dynamic_cast<const ast::Path*>(&e)) {
            if (p->segments.size() == 1) {
                if (Local* local = lookupLocal(p->segments[0].ident.text)) {
                    return {local->addr, local->ty};
                }
            }
            // 全局常量、关联常量等暂时不是可写位置。
            return {"", nullptr};
        }
        // *p 是位置：p 的值就是目标地址
        // *p 的类型由 Sema 记录在表达式上
        if (auto* u = dynamic_cast<const ast::Unary*>(&e)) {
            if (u->op == ast::UnaryOp::DeRef) {
                Value v = emitExpr(*u->operand); // v.reg 是 ptr
                sema::TyPtr ty = sema_.exprTypes().at(&e); // 被指向的类型
                return {v.reg, ty};
            }
        }
        // s.x 这种字段位置
        if (auto* f = dynamic_cast<const ast::Field*>(&e)) {
            // 先拿到结构体本身的地址
            Place base = emitBasePlace(*f->target);
            if (terminated_ || base.addr.empty() || !base.ty || base.ty->kind != sema::Ty::Kind::Struct) {
                return {"", nullptr};
            }
            const sema::StructInfo* info = sema_.symbols().findStruct(base.ty->name);
            if (!info) {
                return {"", nullptr};
            }
            auto it = std::find(info->fieldOrder.begin(), info->fieldOrder.end(), f->name);
            if (it == info->fieldOrder.end()) {
                return {"", nullptr};
            }
            std::size_t index = static_cast<std::size_t>(std::distance(info->fieldOrder.begin(), it));
            auto ft = info->fieldTypes.find(f->name);
            if (ft == info->fieldTypes.end() || !ft->second) {
                return {"", nullptr};
            }
            // getelementptr %struct.Pair, ptr %base, i32 0, i32 fieldIndex
            std::string fieldAddr = tmp();
            line("  " + fieldAddr + " = getelementptr inbounds " + llvmType(base.ty) + ", ptr " + base.addr + ", i32 0, i32 " + std::to_string(index));
            return {fieldAddr, ft->second};
        }
        // a[i] 这种下标位置
        if (auto* ix = dynamic_cast<const ast::Index*>(&e)) {
            // 先求 base 的地址。
            // base 可能是局部数组、数组字段、&[T;N]、Box<[T;N]> 等。
            Place base = emitBasePlace(*ix->target);
            if (terminated_ || base.addr.empty() || !base.ty) {
                return {"", nullptr};
            }
            // 再求 index。
            // Rx/Rust 的顺序是 base 先求值，index 后求值
            Value idx = scalarize(emitExpr(*ix->index));
            if (terminated_) {
                return {"", nullptr};
            }
            // 目前只处理固定长度数组。
            if (base.ty->kind == sema::Ty::Kind::Array) {
                std::string elemAddr = tmp();
                // [N x T] 的 GEP 两个索引：
                //   第一个 0：从“指向数组”走到“数组本身”
                //   第二个 idx：数组内第 idx 个元素
                line("  " + elemAddr + " = getelementptr inbounds " +
                     llvmType(base.ty) + ", ptr " + base.addr +
                     ", i32 0, i32 " + idx.reg);

                return {elemAddr, base.ty->element};
            }
            // Vec 下一阶段
            return {"", nullptr};
        }
        return {"", nullptr};
    }

    IrGen::Value IrGen::emitAssign(const ast::Assign &a) {
        // 普通赋值按语言语义是“先求右值，再求左值位置”
        if (a.op == ast::AssignOp::Assign) {
            Value rhs = emitExpr(*a.rhs);
            if (terminated_) {
                return {"", sema::tyUnit()};
            }
            Place lhs = emitPlace(*a.lhs);
            if (terminated_ || lhs.addr.empty() || !lhs.ty) {
                return {"", sema::tyUnit()};
            }
            line("  store " + llvmType(lhs.ty) + " " + rhs.reg + ", ptr " + lhs.addr);
            return {"", sema::tyUnit()};
        }
        // 复合赋值：先定位左值，再读旧值
        Place lhs = emitPlace(*a.lhs);
        if (terminated_ || lhs.addr.empty() || !lhs.ty) {
            return {"", sema::tyUnit()};
        }
        std::string oldT = tmp();
        line("  " + oldT + " = load " + llvmType(lhs.ty) + ", ptr " + lhs.addr);
        Value old{oldT, lhs.ty};
        // 右值如果是 &2 这种引用，先 load 成标量。
        Value rhs = scalarize(emitExpr(*a.rhs));
        if (terminated_) {
            return {"", sema::tyUnit()};
        }
        // 把 +=/-= 等映射成普通二元运算。
        ast::BinaryOp bop = ast::BinaryOp::Add;
        switch (a.op) {
            case ast::AssignOp::AddAssign: bop = ast::BinaryOp::Add; break;
            case ast::AssignOp::SubAssign: bop = ast::BinaryOp::Sub; break;
            case ast::AssignOp::MulAssign: bop = ast::BinaryOp::Mul; break;
            case ast::AssignOp::DivAssign: bop = ast::BinaryOp::Div; break;
            case ast::AssignOp::RemAssign: bop = ast::BinaryOp::Rem; break;
            case ast::AssignOp::BitAndAssign: bop = ast::BinaryOp::BitAnd; break;
            case ast::AssignOp::BitOrAssign: bop = ast::BinaryOp::BitOr; break;
            case ast::AssignOp::BitXorAssign: bop = ast::BinaryOp::BitXor; break;
            case ast::AssignOp::ShlAssign: bop = ast::BinaryOp::Shl; break;
            case ast::AssignOp::ShrAssign: bop = ast::BinaryOp::Shr; break;
            default: break;
        }
        // 生成 op 指令，结果类型和左值相同。
        Value res = emitBinaryOp(bop, old, rhs, lhs.ty);
        // 写回原位置。
        line("  store " + llvmType(lhs.ty) + " " + res.reg + ", ptr " + lhs.addr);
        return {"", sema::tyUnit()};
    }

    IrGen::Value IrGen::emitBinaryOp(ast::BinaryOp op, Value l, Value r, sema::TyPtr resultTy) {
        using BO = ast::BinaryOp;
        std::string t = tmp();
        // bool 的位运算和比较要用 i1
        // i32/usize 等整数用 i32
        const bool isBool = l.ty && l.ty->kind == sema::Ty::Kind::Bool;
        const std::string opTy = isBool ? "i1" : "i32";
        switch (op) {
            case BO::Add:
                line("  " + t + " = add i32 " + l.reg + ", " + r.reg);
                break;

            case BO::Sub:
                line("  " + t + " = sub i32 " + l.reg + ", " + r.reg);
                break;
            case BO::Mul:
                line("  " + t + " = mul i32 " + l.reg + ", " + r.reg);
                break;
            case BO::Div:
                // u32/usize -> udiv；i32/isize -> sdiv
                line("  " + t + " = " +
                     (isUnsigned(l.ty) ? "udiv" : "sdiv") +
                     " i32 " + l.reg + ", " + r.reg);
                break;
            case BO::Rem:
                line("  " + t + " = " +
                     (isUnsigned(l.ty) ? "urem" : "srem") +
                     " i32 " + l.reg + ", " + r.reg);
                break;
            case BO::BitAnd:
                // bool -> and i1；整数 -> and i32
                line("  " + t + " = and " + opTy + " " +
                     l.reg + ", " + r.reg);
                break;
            case BO::BitOr:
                line("  " + t + " = or " + opTy + " " +
                     l.reg + ", " + r.reg);
                break;
            case BO::BitXor:
                line("  " + t + " = xor " + opTy + " " +
                     l.reg + ", " + r.reg);
                break;
            case BO::Shl:
            case BO::Shr: {
                // Rx 的 32 位移位计数按低 5 位截断
                // 动态移位之前碰巧靠 RV32 硬件 masking 通过了
                // 但 LLVM 常量折叠会在我们之前把越界移位折成 poison/0。
                std::string count = tmp();
                line("  " + count + " = and i32 " + r.reg + ", 31");

                if (op == BO::Shl) {
                    line("  " + t + " = shl i32 " + l.reg + ", " + count);
                } else {
                    line("  " + t + " = " + (isUnsigned(l.ty) ? "lshr" : "ashr") + " i32 " + l.reg + ", " + count);
                }
                break;
            }
            case BO::Eq:
            case BO::Ne:
                // bool 比较 -> icmp eq i1
                // 整数比较 -> icmp eq i32
                line("  " + t + " = icmp " + (op == BO::Eq ? "eq" : "ne") + " " + opTy + " " + l.reg + ", " + r.reg);
                break;
            case BO::Lt:
            case BO::Le:
            case BO::Gt:
            case BO::Ge: {
                std::string pred;
                bool unsignedPred = isBool || isUnsigned(l.ty);
                if (op == BO::Lt) pred = unsignedPred ? "ult" : "slt";
                if (op == BO::Le) pred = unsignedPred ? "ule" : "sle";
                if (op == BO::Gt) pred = unsignedPred ? "ugt" : "sgt";
                if (op == BO::Ge) pred = unsignedPred ? "uge" : "sge";
                // i1 的 signed 解释下 1 == -1，slt false,true 会得到 false
                // 所以 bool 的比较必须用 unsigned predicate
                line("  " + t + " = icmp " + pred + " " + opTy + " " + l.reg + ", " + r.reg);
                break;
            }
            case BO::And:
            case BO::Or:
                // 正常不会到这里：短路逻辑在 emitLogical 里处理。
                // 这里保底生成非短路指令，避免 switch 漏分支。
                line("  " + t + " = and i1 " + l.reg + ", " + r.reg);
                break;
        }
        return {t, resultTy};
    }

    IrGen::Value IrGen::emitLogical(const ast::Binary &b) {
        const bool isAnd = b.op == ast::BinaryOp::And;
        sema::TyPtr ty = sema_.exprTypes().at(&b);
        // 逻辑结果先存这里，最后统一 load
        std::string slot = freshSlot();
        line("  " + slot + " = alloca i1");
        // 先求左值。
        Value l = scalarize(emitExpr(*b.lhs));
        if (terminated_) {
            return {"", ty};
        }
        std::string rhsL = freshLabel("logic.rhs.");
        std::string shortL = freshLabel("logic.short.");
        std::string endL = freshLabel("logic.end.");
        // &&：左值为 false 直接短路
        // ||：左值为 true  直接短路
        if (isAnd) {
            line("  br i1 " + l.reg + ", label %" + rhsL + ", label %" + shortL);
        } else {
            line("  br i1 " + l.reg + ", label %" + shortL + ", label %" + rhsL);
        }
        // 短路分支：直接写结果常量
        line(shortL + ":");
        line("  store i1 " + std::string(isAnd ? "false" : "true") + ", ptr " + slot);
        line("  br label %" + endL);
        // 需要求右值的分支
        line(rhsL + ":");
        terminated_ = false;
        Value r = scalarize(emitExpr(*b.rhs));
        if (!terminated_) {
            line("  store i1 " + r.reg + ", ptr " + slot);
            line("  br label %" + endL);
        }
        // 汇合点
        line(endL + ":");
        terminated_ = false;
        std::string t = tmp();
        line("  " + t + " = load i1, ptr " + slot);
        return {t, ty};
    }

    IrGen::Value IrGen::emitIf(const ast::If &n) {
        // if 表达式的类型可能是 i32、bool、()、Never。
        sema::TyPtr ty = sema_.exprTypes().at(&n);
        // 条件求值，引用自动解引用。
        Value cond = scalarize(emitExpr(*n.condition));
        // 如果条件表达式自身已经终止（例如 return）
        // 后面不应该再生成 br。
        if (terminated_) {
            return {"", ty};
        }
        // 结果槽必须在 br 之前分配
        // 不能在 br 之后再 alloca，否则 LLVM 会报 "instruction after terminator"
        std::string slot;
        if (!isUnitType(ty) && ty->kind != sema::Ty::Kind::Never) {
            slot = freshSlot();
            line("  " + slot + " = alloca " + llvmType(ty));
        }
        std::string thenL = freshLabel("if.then.");
        std::string elseL = freshLabel("if.else.");
        std::string endL = freshLabel("if.end.");
        line("  br i1 " + cond.reg + ", label %" + thenL + ", label %" + elseL);
        // then 分支
        line(thenL + ":");
        terminated_ = false;
        Value tv = emitBlock(*n.thenBlock, true);
        bool thenTerm = terminated_;
        // 只有 then 分支没有 return/break/continue 时，
        // 才需要把值写进结果槽并跳到汇合块。
        if (!thenTerm) {
            if (!slot.empty()) {
                line("  store " + llvmType(ty) + " " + tv.reg + ", ptr " + slot);
            }
            line("  br label %" + endL);
        }
        // else 分支
        line(elseL + ":");
        terminated_ = false;
        Value ev{"", sema::tyUnit()};
        if (n.elseBranch) {
            // else 可以是块，也可以是另一个 if。
            if (auto* eb = dynamic_cast<const ast::Block*>(n.elseBranch.get())) {
                ev = emitBlock(*eb, true);
            } else {
                ev = emitExpr(*n.elseBranch);
            }
        }
        bool elseTerm = terminated_;
        if (!elseTerm) {
            if (!slot.empty()) {
                line("  store " + llvmType(ty) + " " + ev.reg + ", ptr " + slot);
            }
            line("  br label %" + endL);
        }
        // 两个分支都发散：整个 if 表达式永远不会正常产生值，类型通常是 Never
        // 此时不生成 if.end，保持 terminated_ = true，让外层 emitBlock / emitFunction 停止生成后续语句。
        if (thenTerm && elseTerm) {
            terminated_ = true;
            return {"", ty};
        }
        // 汇合块
        line(endL + ":");
        terminated_ = false;
        if (!slot.empty()) {
            std::string t = tmp();
            line("  " + t + " = load " + llvmType(ty) + ", ptr " + slot);
            return {t, ty};
        }
        return {"", sema::tyUnit()};
    }

    IrGen::Value IrGen::emitWhile(const ast::While &n) {
        std::string condL = freshLabel("while.cond.");
        std::string bodyL = freshLabel("while.body.");
        std::string endL  = freshLabel("while.end.");
        // while 的 break 没有值，continue 跳到条件块
        loops_.push_back({endL, condL, sema::tyUnit(), ""});
        // 进入条件块。
        line("  br label %" + condL);
        // 条件块
        line(condL + ":");
        terminated_ = false;
        Value cond = scalarize(emitExpr(*n.condition));
        if (!terminated_) {
            line("  br i1 " + cond.reg + ", label %" + bodyL + ", label %" + endL);
            // 循环体
            line(bodyL + ":");
            terminated_ = false;
            emitBlock(*n.body, true);
            // 循环体没有 break/continue/return 时，回到条件块
            if (!terminated_) {
                line("  br label %" + condL);
            }
        }
        // 退出块
        line(endL + ":");
        terminated_ = false;
        loops_.pop_back();
        return {"", sema::tyUnit()};
    }

    IrGen::Value IrGen::emitLoop(const ast::Loop &n) {
        // loop 表达式可以有 break 值，所以类型可能是 i32/bool/()/Never
        sema::TyPtr ty = sema_.exprTypes().at(&n);
        std::string bodyL = freshLabel("loop.body.");
        std::string endL  = freshLabel("loop.end.");
        // 非 unit、非 Never 的 loop 需要一个槽保存 break value
        std::string slot;
        if (!isUnitType(ty) && ty->kind != sema::Ty::Kind::Never) {
            slot = freshSlot();
            line("  " + slot + " = alloca " + llvmType(ty));
        }
        // continue 跳到 body 开头，break 跳到 end
        loops_.push_back({endL, bodyL, ty, slot});
        // 进入循环体
        line("  br label %" + bodyL);
        // 循环体
        line(bodyL + ":");
        terminated_ = false;
        emitBlock(*n.body, true);
        // 没有 break/continue/return 时，继续下一轮
        if (!terminated_) {
            line("  br label %" + bodyL);
        }
        loops_.pop_back();
        // 退出块
        line(endL + ":");
        terminated_ = false;
        if (!slot.empty()) {
            std::string t = tmp();
            line("  " + t + " = load " + llvmType(ty) +
                 ", ptr " + slot);
            return {t, ty};
        }
        return {"", sema::tyUnit()};
    }

    IrGen::Value IrGen::emitBreak(const ast::Break &n) {
        if (loops_.empty()) {
            // 非法 break 应该已经被 Sema 拒绝。
            return {"", sema::tyUnit()};
        }
        LoopCtx ctx = loops_.back();
        if (n.value) {
            Value v = emitExpr(*n.value);
            if (terminated_) {
                return {"", sema::tyUnit()};
            }
            // 只有 loop 表达式需要保存 break value
            // while 的 resultSlot 为空
            if (!ctx.resultSlot.empty()) {
                line("  store " + llvmType(ctx.ty) + " " +
                     v.reg + ", ptr " + ctx.resultSlot);
            }
        }
        // 跳到最近循环的退出块
        line("  br label %" + ctx.breakLabel);
        terminated_ = true;
        return {"", sema::tyUnit()};
    }

    IrGen::Value IrGen::emitContinue(const ast::Continue &n) {
        if (!loops_.empty()) {
            // while 跳到条件块，loop 跳到循环体开头
            line("  br label %" + loops_.back().continueLabel);
            terminated_ = true;
        }
        return {"", sema::tyUnit()};
    }

    IrGen::Value IrGen::scalarize(Value v) {
        while (v.ty && v.ty->kind == sema::Ty::Kind::Ref) {
            std::string t = tmp();
            line("  " + t + " = load " + llvmType(v.ty->refTo) + ", ptr " + v.reg);
            v = {t, v.ty->refTo};
        }
        return v;
    }

    void IrGen::emitStructTypes() {
        for (auto& entry : sema_.symbols().structs()) {
            emitStructType(entry.first);
        }
    }

    void IrGen::emitInlineStructDeps(const sema::TyPtr& t) {
        if (!t) {
            return;
        }
        switch (t->kind) {
            case sema::Ty::Kind::Struct:
                // 字段直接内联另一个 struct，必须先定义它。
                emitStructType(t->name);
                return;
            case sema::Ty::Kind::Array:
                // 数组的元素内联在布局里，继续往元素里找。
                emitInlineStructDeps(t->element);
                return;
            case sema::Ty::Kind::Ref:
            case sema::Ty::Kind::Box:
            case sema::Ty::Kind::Vec:
            case sema::Ty::Kind::Int:
            case sema::Ty::Kind::Bool:
            case sema::Ty::Kind::Unit:
            case sema::Ty::Kind::Never:
            case sema::Ty::Kind::Fn:
            case sema::Ty::Kind::Error:
                // 间接或叶子，不会形成内联布局依赖。
                return;
        }
    }

    void IrGen::emitStructType(const std::string& name) {
        if (emittedStructs_.count(name)) {
            return;
        }
        const sema::StructInfo* info = sema_.symbols().findStruct(name);
        if (!info || !info->def) {
            return;
        }
        // 先标记，避免非法内联递归时无限递归。
        // 合法程序里 Sema 的 Layout 已经拒绝内联环。
        emittedStructs_.insert(name);
        // 先输出字段内联依赖的 struct。
        for (const auto& fname : info->fieldOrder) {
            auto it = info->fieldTypes.find(fname);
            if (it != info->fieldTypes.end()) {
                emitInlineStructDeps(it->second);
            }
        }
        // 按字段声明顺序输出 LLVM struct 类型。
        std::string fields;
        for (std::size_t i = 0; i < info->fieldOrder.size(); ++i) {
            if (i) {
                fields += ", ";
            }
            auto it = info->fieldTypes.find(info->fieldOrder[i]);
            if (it != info->fieldTypes.end() && it->second) {
                fields += llvmType(it->second);
            } else {
                // 正常不会走到这里,Sema 已经保证字段类型有效。
                fields += "i32";
            }
        }
        line("%struct." + name + " = type { " + fields + " }");
    }

    IrGen::Place IrGen::emitBasePlace(const ast::Expr& e) {
        // 先尝试把表达式当成“位置”处理。
        Place p = emitPlace(e);
        if (terminated_) {
            return {"", nullptr};
        }
        // 不是位置：求值后 spill 到临时栈槽，得到地址。
        // 例如 make().x、Pair { ... }.x。
        if (p.addr.empty() || !p.ty) {
            Value v = emitExpr(e);
            if (terminated_) {
                return {"", nullptr};
            }
            std::string slot = freshSlot();
            line("  " + slot + " = alloca " + llvmType(v.ty));
            line("  store " + llvmType(v.ty) + " " + v.reg + ", ptr " + slot);
            p = {slot, v.ty};
        }
        // 逐层剥掉 Ref / Box。
        // 对局部变量：
        //   let r: &Pair = ...;
        // 的 addr 是 r 变量本身的地址，里面存的是 ptr；
        // 需要 load 一次才拿到 Pair 的地址。
        while (p.ty && (p.ty->kind == sema::Ty::Kind::Ref || p.ty->kind == sema::Ty::Kind::Box)) {
            std::string t = tmp();
            line("  " + t + " = load ptr, ptr " + p.addr);
            p.addr = t;
            p.ty = (p.ty->kind == sema::Ty::Kind::Ref) ? p.ty->refTo : p.ty->element;
        }
        return p;
    }

    IrGen::Value IrGen::emitField(const ast::Field& n) {
        Place p = emitPlace(n);
        if (terminated_ || p.addr.empty() || !p.ty) {
            // 正常不会走到这里；Sema 已保证字段合法。
            return {"0", sema_.exprTypes().at(&n)};
        }
        std::string t = tmp();
        line("  " + t + " = load " + llvmType(p.ty) + ", ptr " + p.addr);
        return {t, p.ty};
    }

    IrGen::Value IrGen::emitStructLit(const ast::StructLit& n) {
        sema::TyPtr ty = sema_.exprTypes().at(&n);
        if (!ty || ty->kind != sema::Ty::Kind::Struct) {
            return {"0", ty};
        }
        const sema::StructInfo* info = sema_.symbols().findStruct(ty->name);
        if (!info) {
            return {"0", ty};
        }
        // 先分配一个临时 struct。
        std::string slot = freshSlot();
        line("  " + slot + " = alloca " + llvmType(ty));
        // 按源码书写顺序求值字段初值。
        // 这对带副作用的初始化很重要：
        //   S { y: [mark(1), mark(2)], x: mark(3) }
        // 应该先打印 1、2，再打印 3。
        for (const auto& fi : n.fields) {
            auto it = std::find(info->fieldOrder.begin(), info->fieldOrder.end(),fi.name);
            if (it == info->fieldOrder.end()) {
                // Sema 已报错；这里仍然求值一次，保持副作用顺序。
                emitExpr(*fi.value);
                continue;
            }
            std::size_t index = static_cast<std::size_t>(std::distance(info->fieldOrder.begin(), it));
            auto ft = info->fieldTypes.find(fi.name);
            sema::TyPtr fieldTy = (ft != info->fieldTypes.end()) ? ft->second : nullptr;
            Value v = emitExpr(*fi.value);
            if (terminated_) {
                return {"", ty};
            }
            std::string fieldAddr = tmp();
            line("  " + fieldAddr + " = getelementptr inbounds " + llvmType(ty) + ", ptr " + slot + ", i32 0, i32 " + std::to_string(index));
            line("  store " + llvmType(fieldTy) + " " + v.reg + ", ptr " + fieldAddr);
        }
        // 把整个 struct load 成值返回。
        // let p = Pair { ... } 会再 store 到 p 的栈槽，实现按值复制。
        std::string result = tmp();
        line("  " + result + " = load " + llvmType(ty) + ", ptr " + slot);
        return {result, ty};
    }

    IrGen::Value IrGen::emitIndex(const ast::Index& n) {
        Place p = emitPlace(n);
        if (terminated_ || p.addr.empty() || !p.ty) {
            // 正常不会走到这里；Sema 已保证 index 合法
            return {"0", sema_.exprTypes().at(&n)};
        }
        std::string t = tmp();
        line("  " + t + " = load " + llvmType(p.ty) + ", ptr " + p.addr);
        return {t, p.ty};
    }

    IrGen::Value IrGen::emitArrayLit(const ast::ArrayLit& n) {
        sema::TyPtr ty = sema_.exprTypes().at(&n);
        if (!ty || ty->kind != sema::Ty::Kind::Array) {
            return {"0", ty};
        }
        std::string slot = freshSlot();
        line("  " + slot + " = alloca " + llvmType(ty));
        // 从左到右求值。
        // 这对带副作用的元素很重要。
        for (std::size_t i = 0; i < n.elements.size(); ++i) {
            Value v = emitExpr(*n.elements[i]);
            if (terminated_) {
                return {"", ty};
            }
            std::string elemAddr = tmp();
            line("  " + elemAddr + " = getelementptr inbounds " + llvmType(ty) + ", ptr " + slot + ", i32 0, i32 " + std::to_string(i));
            line("  store " + llvmType(ty->element) + " " + v.reg + ", ptr " + elemAddr);
        }
        // 把整个数组 load 成值返回。
        // let b = a 会再 store 到 b 的栈槽，实现按值复制。
        std::string result = tmp();
        line("  " + result + " = load " + llvmType(ty) + ", ptr " + slot);
        return {result, ty};
    }

    IrGen::Value IrGen::emitArrayRepeat(const ast::ArrayRepeat& n) {
        sema::TyPtr ty = sema_.exprTypes().at(&n);
        if (!ty || ty->kind != sema::Ty::Kind::Array) {
            return {"0", ty};
        }
        std::string slot = freshSlot();
        line("  " + slot + " = alloca " + llvmType(ty));
        // 只求值一次。
        Value v = emitExpr(*n.element);
        if (terminated_) {
            return {"", ty};
        }
        // 复制到每个槽位。
        // 如果元素是 struct/array，这里 store 聚合值，会做按位复制。
        for (std::size_t i = 0; i < ty->len; ++i) {
            std::string elemAddr = tmp();
            line("  " + elemAddr + " = getelementptr inbounds " + llvmType(ty) + ", ptr " + slot + ", i32 0, i32 " + std::to_string(i));
            line("  store " + llvmType(ty->element) + " " + v.reg + ", ptr " + elemAddr);
        }
        std::string result = tmp();
        line("  " + result + " = load " + llvmType(ty) + ", ptr " + slot);
        return {result, ty};
    }

    IrGen::Value IrGen::emitTypeSize(const sema::TyPtr& ty) {
        // getelementptr T, ptr null, i32 1 得到“一个 T 之后”的地址，
        // 再 ptrtoint 成 i32 就是 sizeof(T)。
        std::string endPtr = tmp();
        line("  " + endPtr + " = getelementptr inbounds " + llvmType(ty) + ", ptr null, i32 1");
        std::string size = tmp();
        line("  " + size + " = ptrtoint ptr " + endPtr + " to i32");
        return {size, sema::tyInt("usize")};
    }

    IrGen::Value IrGen::emitBoxNew(const ast::Call& c) {
        sema::TyPtr boxTy = sema_.exprTypes().at(&c);
        if (!boxTy || boxTy->kind != sema::Ty::Kind::Box || !boxTy->element || c.args.size() != 1) {
            return {"null", boxTy};
        }
        sema::TyPtr elemTy = boxTy->element;
        // 先求值被装箱的值。
        Value v = emitExpr(*c.args[0]);
        if (terminated_) {
            return {"", boxTy};
        }
        // malloc(sizeof(T))
        Value size = emitTypeSize(elemTy);
        std::string mem = tmp();
        line("  " + mem + " = call ptr @malloc(i32 " + size.reg + ")");
        // store T 到堆上
        line("  store " + llvmType(elemTy) + " " + v.reg + ", ptr " + mem);
        // Box<T> 就是 ptr
        return {mem, boxTy};
    }

    IrGen::Value IrGen::emitBoxClone(const ast::Call& c) {
        sema::TyPtr boxTy = sema_.exprTypes().at(&c);
        if (!boxTy || boxTy->kind != sema::Ty::Kind::Box || !boxTy->element || c.args.size() != 1) {
            return {"null", boxTy};
        }
        sema::TyPtr elemTy = boxTy->element;
        // 参数类型是 &Box<T>
        Value arg = emitExpr(*c.args[0]);
        if (terminated_) {
            return {"", boxTy};
        }
        // arg.reg 指向 Box 变量，里面存的是堆上的 T 指针
        std::string src = tmp();
        line("  " + src + " = load ptr, ptr " + arg.reg);
        // 新 Box
        Value size = emitTypeSize(elemTy);
        std::string mem = tmp();
        line("  " + mem + " = call ptr @malloc(i32 " + size.reg + ")");
        // 目前做浅复制：load T，再 store T
        std::string val = tmp();
        line("  " + val + " = load " + llvmType(elemTy) + ", ptr " + src);
        line("  store " + llvmType(elemTy) + " " + val + ", ptr " + mem);
        return {mem, boxTy};
    }

    IrGen::Value IrGen::emitMethodCall(const ast::MethodCall& n) {
        sema::TyPtr recvTy = sema_.exprTypes().at(n.target.get());
        // 自动剥 Ref / Box
        sema::TyPtr base = recvTy;
        while (base && (base->kind == sema::Ty::Kind::Ref || base->kind == sema::Ty::Kind::Box)) {
            base = (base->kind == sema::Ty::Kind::Ref) ? base->refTo : base->element;
        }
        const std::string& name = n.method.ident.text;
        // 固定数组的 len 是编译期常量
        if (base && base->kind == sema::Ty::Kind::Array && name == "len") {
            // 但 target 本身可能有副作用，例如 arr().len()
            Place p = emitPlace(*n.target);
            if (terminated_) {
                return {"", sema::tyInt("usize")};
            }
            if (p.addr.empty()) {
                // 不是位置，求值一次保留副作用
                Value v = emitExpr(*n.target);
                if (terminated_) {
                    return {"", sema::tyInt("usize")};
                }
            }
            return {std::to_string(base->len), sema::tyInt("usize")};
        }

        // 用户结构体方法。
        // 例如 c.add(4)、make().value()、b.add(1)、r.value()。
        if (base && base->kind == sema::Ty::Kind::Struct) {
            const sema::StructInfo* info = sema_.symbols().findStruct(base->name);
            if (info) {
                auto it = info->methods.find(name);
                if (it != info->methods.end() && it->second &&
                    it->second->kind == sema::Ty::Kind::Fn) {
                    sema::TyPtr fnTy = it->second;
                    sema::TyPtr retTy = fnTy->ret ? fnTy->ret : sema::tyUnit();

                    auto rit = info->methodReceivers.find(name);
                    sema::ReceiverKind rk =
                        (rit == info->methodReceivers.end())
                            ? sema::ReceiverKind::None
                            : rit->second;

                    // 关联函数不能用点调用，Sema 已经拒绝。
                    if (rk != sema::ReceiverKind::None) {
                        // receiver 统一先求地址：
                        // - 普通值：&place / 临时值 spill 后的地址
                        // - &T / &mut T：剥引用后的地址
                        // - Box<T>：Box 内部的 T 地址
                        Place recv = emitBasePlace(*n.target);
                        if (terminated_ || recv.addr.empty()) {
                            return {"0", retTy};
                        }

                        std::string args;

                        if (rk == sema::ReceiverKind::Value) {
                            // fn owned(self)：按值接收，load 出整个 struct。
                            sema::TyPtr structTy = sema::tyStruct(base->name);
                            std::string selfVal = tmp();
                            line("  " + selfVal + " = load " +
                                 llvmType(structTy) + ", ptr " + recv.addr);
                            args = llvmType(structTy) + " " + selfVal;
                        } else {
                            // fn value(&self) / fn add(&mut self, ...)
                            // LLVM 层都是 ptr。
                            args = "ptr " + recv.addr;
                        }

                        for (std::size_t i = 0; i < n.args.size(); ++i) {
                            Value a = emitExpr(*n.args[i]);
                            if (terminated_) {
                                return {"0", retTy};
                            }
                            args += ", " + llvmType(a.ty) + " " + a.reg;
                        }

                        std::string callee =
                            "rx_" + base->name + "__" + name;

                        if (isUnitType(fnTy->ret)) {
                            line("  call void @" + callee +
                                 "(" + args + ")");
                            return {"", sema::tyUnit()};
                        }

                        std::string t = tmp();
                        line("  " + t + " = call " +
                             llvmType(retTy) + " @" + callee +
                             "(" + args + ")");
                        return {t, retTy};
                    }
                }
            }
        }

        // 其它方法先求值以免漏副作用，再返回 0 占位
        emitExpr(*n.target);
        for (auto& a : n.args) {
            emitExpr(*a);
        }
        return {"0", sema_.exprTypes().at(&n)};
    }

    void IrGen::emitReturnValue(const Value& v) {
        if (isUnitType(curReturn_)) {
            line("  ret void");
            return;
        }
        std::string ty = llvmType(curReturn_);
        std::string val = v.reg.empty() ? zeroValue(ty) : v.reg;
        if (val.empty()) {
            if (ty == "i1") {
                val = "false";
            } else if (ty == "ptr") {
                val = "null";
            } else {
                val = "0";
            }
        }
        line("  ret " + ty + " " + val);
    }

    void IrGen::emitPrint(const std::string& fmt, const std::string& value) {
        std::string t = tmp();
        line("  " + t + " = call i32 (ptr, ...) @printf(ptr @" + fmt +
             ", i32 " + value + ")");
    }

    IrGen::Value IrGen::emitRuntimeGetI32(const ast::Call& call) {
        std::string a = tmp();
        line("  " + a + " = alloca i32");
        std::string r = tmp();
        line("  " + r + " = call i32 (ptr, ...) @scanf(ptr @fmt_i32_in, ptr " + a + ")");
        std::string v = tmp();
        line("  " + v + " = load i32, ptr " + a);
        return {v, sema_.exprTypes().at(&call)};
    }

    IrGen::Local* IrGen::lookupLocal(const std::string& name) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->find(name);
            if (f != it->end()) {
                return &f->second;
            }
        }
        return nullptr;
    }
} // namespace rx::ir
