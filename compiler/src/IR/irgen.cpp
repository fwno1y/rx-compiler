#include "IR/irgen.h"
#include <algorithm>
#include <cctype>
#include <string>

namespace rx::ir {
    namespace {
        // 解析十进制整数字面量；后缀（i32/u32/isize/usize）忽略。
        long long intValue(const std::string& text) {
            std::size_t end = 0;
            while (end < text.size() && (std::isdigit(static_cast<unsigned char>(text[end])) || text[end] == '_')) {
                ++end;
            }
            std::string digits = text.substr(0, end);
            digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
            if (digits.empty()) {
                return 0;
            }
            try {
                return std::stoll(digits);
            } catch (...) {
                return 0;
            }
        }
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
            case sema::Ty::Kind::Box:  return "ptr";
            default: return "i32";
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
        line("");

        for (auto& item : crate.items) {
            auto* fn = dynamic_cast<const ast::FunctionDef*>(item.get());
            if (fn) {
                emitFunction(*fn);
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
        sema::TyPtr fnTy = sym->type;

        sema::TyPtr savedReturn = curReturn_;
        bool savedTerminated = terminated_;
        curReturn_ = fnTy->ret;
        terminated_ = false;
        scopes_.clear();
        scopes_.emplace_back();

        std::string params;
        for (std::size_t i = 0; i < fn.params.params.size(); ++i) {
            // 参数类型从 Sema 的函数类型里取
            sema::TyPtr pty = (i < fnTy->params.size()) ? fnTy->params[i] : sema::tyInt("i32");
            if (i) {
                params += ", ";
            }
            params += llvmType(pty) + " %a" + std::to_string(i);
        }

        line("define " + llvmType(curReturn_) + " @rx_" + fn.name +
             "(" + params + ") {");
        line("entry:");

        for (std::size_t i = 0; i < fn.params.params.size(); ++i) {
            sema::TyPtr pty = (i < fnTy->params.size()) ? fnTy->params[i] : sema::tyInt("i32");
            std::string addr = freshSlot();
            line("  " + addr + " = alloca " + llvmType(pty));
            line("  store " + llvmType(pty) + " %a" + std::to_string(i) + ", ptr " + addr);
            // 参数名 -> Local{地址, 类型}
            scopes_.back()[fn.params.params[i].binding.name] = Local{addr, pty};
        }

        if (fn.body) {
            // 函数体本身已经处于函数级作用域，所以 createsScope=false。
            Value v = emitBlock(*fn.body, false);
            // 如果函数体没有在内部 return，则把块结果作为返回值。
            if (!terminated_) {
                emitReturnValue(v);
                terminated_ = true;
            }
        }
        // 如果函数体没有任何 return，也没有尾表达式，补默认返回。
        if (!terminated_) {
            if (isUnitType(curReturn_)) {
                line("  ret void");
            } else {
                // 这里只是保证生成的 IR 有终结指令。
                std::string ty = llvmType(curReturn_);
                std::string val = (ty == "i1") ? "false" : "0";
                line("  ret " + ty + " " + val);;
            }
        }

        line("}");
        line("");

        scopes_.pop_back();
        curReturn_ = savedReturn;
        terminated_ = savedTerminated;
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
        if (dynamic_cast<const ast::UnitExpr*>(&e)) return {"", sema::tyUnit()};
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
        if (p.segments.size() != 1) {
            return {"0", sema::tyInt("i32")};
        }
        Local* local = lookupLocal(p.segments[0].ident.text);
        if (!local) {
            return {"0", sema::tyInt("i32")};
        }
        std::string t = tmp();
        line("  " + t + " = load " + llvmType(local->ty) + ", ptr " + local->addr);
        return {t, local->ty};
    }

    IrGen::Value IrGen::emitUnary(const ast::Unary& u) {
        using UO = ast::UnaryOp;
        // &x / &mut x：结果是 x 的地址，类型是 Sema 记录的引用类型
        if (u.op == UO::Ref || u.op == UO::RefMut) {
            Place p = emitPlace(*u.operand);
            // 操作数是位置：直接返回地址
            // 例如 &x -> %s0
            if (!p.addr.empty()) {
                return {p.addr, sema_.exprTypes().at(&u)};
            }
            // 操作数不是位置，例如 &2：
            // 先给值分配一个临时栈槽，存进去，再把栈槽地址作为引用。
            Value v = emitExpr(*u.operand);
            std::string slot = freshSlot();
            line("  " + slot + " = alloca " + llvmType(v.ty));
            line("  store " + llvmType(v.ty) + " " + v.reg + ", ptr " + slot);
            return {slot, sema_.exprTypes().at(&u)};
        }
        // *p：p.reg 是 ptr，load 出被指向的值。
        if (u.op == UO::DeRef) {
            Value v = emitExpr(*u.operand);
            sema::TyPtr ty = sema_.exprTypes().at(&u);
            std::string t = tmp();
            line("  " + t + " = load " + llvmType(ty) + ", ptr " + v.reg);
            return {t, ty};
        }
        // 其它一元运算先求操作数。
        Value v = emitExpr(*u.operand);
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

        if (v.ty && v.ty->kind == sema::Ty::Kind::Bool && to && to->kind == sema::Ty::Kind::Int) {
            std::string t = tmp();
            line("  " + t + " = icmp ne i32 " + v.reg + ", 0");
            return {t, to};
        }
        // 32 位整数之间是恒等转换
        return {v.reg, to};
    }

    IrGen::Value IrGen::emitBinary(const ast::Binary& b) {
        if (b.op == ast::BinaryOp::And || b.op == ast::BinaryOp::Or) {
            return emitLogical(b);
        }
        Value l = scalarize(emitExpr(*b.lhs));
        Value r = scalarize(emitExpr(*b.rhs));
        sema::TyPtr ty = sema_.exprTypes().at(&b);
        return emitBinaryOp(b.op, l, r, ty);
    }

    IrGen::Value IrGen::emitCall(const ast::Call& c) {
        auto* p = dynamic_cast<const ast::Path*>(c.target.get());
        if (!p || p->segments.size() != 1) {
            return {"0", sema::tyInt("i32")};
        }
        const std::string name = p->segments[0].ident.text;

        if (name == "get_i32") {
            return emitRuntimeGetI32(c);
        }

        if (name == "println_i32" || name == "print_i32") {
            if (c.args.empty()) return {"", sema::tyUnit()};
            Value v = emitExpr(*c.args[0]);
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
        line("  " + t + " = call i32 @rx_" + name + "(" + args + ")");
        return {t, fnTy->ret};
    }

    IrGen::Value IrGen::emitReturn(const ast::Return& r) {
        Value v{"", sema::tyUnit()};
        if (r.value) {
            v = emitExpr(*r.value);
        }
        emitReturnValue(v);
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
        return {"", nullptr};
    }

    IrGen::Value IrGen::emitAssign(const ast::Assign &a) {
        // 普通赋值按语言语义是“先求右值，再求左值位置”
        if (a.op == ast::AssignOp::Assign) {
            Value rhs = emitExpr(*a.rhs);
            Place lhs = emitPlace(*a.lhs);
            if (lhs.addr.empty() || !lhs.ty) {
                return {"", sema::tyUnit()};
            }
            line("  store " + llvmType(lhs.ty) + " " + rhs.reg + ", ptr " + lhs.addr);
            return {"", sema::tyUnit()};
        }
        // 复合赋值：先定位左值，再读旧值
        Place lhs = emitPlace(*a.lhs);
        if (lhs.addr.empty() || !lhs.ty) {
            // 非法左值应该已经被 Sema 拒绝
            emitExpr(*a.rhs);
            return {"", sema::tyUnit()};
        }
        std::string oldT = tmp();
        line("  " + oldT + " = load " + llvmType(lhs.ty) + ", ptr " + lhs.addr);
        Value old{oldT, lhs.ty};
        // 右值如果是 &2 这种引用，先 load 成标量。
        Value rhs = scalarize(emitExpr(*a.rhs));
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
                line("  " + t + " = shl i32 " +
                     l.reg + ", " + r.reg);
                break;
            case BO::Shr:
                line("  " + t + " = " +
                     (isUnsigned(l.ty) ? "lshr" : "ashr") +
                     " i32 " + l.reg + ", " + r.reg);
                break;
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
                if (op == BO::Lt) pred = isUnsigned(l.ty) ? "ult" : "slt";
                if (op == BO::Le) pred = isUnsigned(l.ty) ? "ule" : "sle";
                if (op == BO::Gt) pred = isUnsigned(l.ty) ? "ugt" : "sgt";
                if (op == BO::Ge) pred = isUnsigned(l.ty) ? "uge" : "sge";
                // i1 上做 slt/sgt 也是合法的，false < true 成立。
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
        std::string slot = freshSlot();
        line("  " + slot + " = alloca i1");
        // 先求左值。
        Value l = scalarize(emitExpr(*b.lhs));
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
        line("  store i1 " + r.reg + ", ptr " + slot);
        line("  br label %" + endL);
        // 汇合点
        line(endL + ":");
        terminated_ = false;
        std::string t = tmp();
        line("  " + t + " = load i1, ptr " + slot);
        return {t, sema_.exprTypes().at(&b)};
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
        // 只有 then 分支没有 return/break/continue 时，
        // 才需要把值写进结果槽并跳到汇合块。
        if (!terminated_) {
            if (!slot.empty()) {
                line("  store " + llvmType(ty) + " " + tv.reg +
                     ", ptr " + slot);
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
        if (!terminated_) {
            if (!slot.empty()) {
                line("  store " + llvmType(ty) + " " + ev.reg +
                     ", ptr " + slot);
            }
            line("  br label %" + endL);
        }
        // 汇合块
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
        line("  br i1 " + cond.reg + ", label %" + bodyL + ", label %" + endL);
        // 循环体
        line(bodyL + ":");
        terminated_ = false;
        emitBlock(*n.body, true);
        // 循环体没有 break/continue/return 时，回到条件块
        if (!terminated_) {
            line("  br label %" + condL);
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
            Value v = scalarize(emitExpr(*n.value));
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

    void IrGen::emitReturnValue(const Value& v) {
        if (isUnitType(curReturn_)) {
            line("  ret void");
            return;
        }
        std::string ty = llvmType(curReturn_);
        std::string val = v.reg;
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
