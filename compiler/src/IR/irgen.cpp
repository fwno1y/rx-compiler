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
            if (i) {
                params += ", ";
            }
            params += "i32 %a" + std::to_string(i);
        }

        line("define " + llvmType(curReturn_) + " @rx_" + fn.name +
             "(" + params + ") {");
        line("entry:");

        for (std::size_t i = 0; i < fn.params.params.size(); ++i) {
            std::string addr = "%a" + std::to_string(i) + ".addr";
            line("  " + addr + " = alloca i32");
            line("  store i32 %a" + std::to_string(i) + ", ptr " + addr);
            sema::TyPtr pty = (i < fnTy->params.size()) ? fnTy->params[i]
                                                        : sema::tyInt("i32");
            scopes_.back()[fn.params.params[i].binding.name] = Local{addr, pty};
        }

        if (fn.body) {
            for (auto& st : fn.body->stmts) {
                if (terminated_) break;
                emitStmt(*st);
            }
            if (!terminated_ && fn.body->tail) {
                Value v = emitExpr(*fn.body->tail);
                emitReturnValue(v);
                terminated_ = true;
            }
        }

        if (!terminated_) {
            if (isUnitType(curReturn_)) {
                line("  ret void");
            } else {
                line("  ret i32 0");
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
            Value v{"0", nullptr};
            if (l->init) {
                v = emitExpr(*l->init);
            }
            if (terminated_) return;

            sema::TyPtr ty = v.ty ? v.ty : sema::tyInt("i32");
            std::string addr = "%" + l->binding.name + ".addr";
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
        if (auto* n = dynamic_cast<const ast::Path*>(&e))    return emitPath(*n);
        if (auto* n = dynamic_cast<const ast::Binary*>(&e))  return emitBinary(*n);
        if (auto* n = dynamic_cast<const ast::Unary*>(&e))   return emitUnary(*n);
        if (auto* n = dynamic_cast<const ast::Cast*>(&e))    return emitCast(*n);
        if (auto* n = dynamic_cast<const ast::Call*>(&e))    return emitCall(*n);
        if (auto* n = dynamic_cast<const ast::Return*>(&e))  return emitReturn(*n);
        if (dynamic_cast<const ast::UnitExpr*>(&e))          return {"", sema::tyUnit()};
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
        Value v = emitExpr(*u.operand);
        std::string t = tmp();

        if (u.op == ast::UnaryOp::Neg) {
            line("  " + t + " = sub i32 0, " + v.reg);
            return {t, v.ty};
        }
        if (u.op == ast::UnaryOp::Not) {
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

        if (v.ty && v.ty->kind == sema::Ty::Kind::Bool &&
            to && to->kind == sema::Ty::Kind::Int) {
            std::string t = tmp();
            line("  " + t + " = zext i1 " + v.reg + " to i32");
            return {t, to};
        }
        // 32 位整数之间是恒等转换
        return {v.reg, to};
    }

    IrGen::Value IrGen::emitBinary(const ast::Binary& b) {
        Value l = emitExpr(*b.lhs);
        Value r = emitExpr(*b.rhs);
        sema::TyPtr ty = sema_.exprTypes().at(&b);
        std::string t = tmp();

        using BO = ast::BinaryOp;
        switch (b.op) {
            case BO::Add: line("  " + t + " = add i32 " + l.reg + ", " + r.reg); break;
            case BO::Sub: line("  " + t + " = sub i32 " + l.reg + ", " + r.reg); break;
            case BO::Mul: line("  " + t + " = mul i32 " + l.reg + ", " + r.reg); break;
            case BO::Div: line("  " + t + " = " + (isUnsigned(l.ty) ? "udiv" : "sdiv") + " i32 " + l.reg + ", " + r.reg); break;
            case BO::Rem: line("  " + t + " = " + (isUnsigned(l.ty) ? "urem" : "srem") + " i32 " + l.reg + ", " + r.reg); break;
            case BO::BitAnd: line("  " + t + " = and i32 " + l.reg + ", " + r.reg); break;
            case BO::BitOr: line("  " + t + " = or i32 " + l.reg + ", " + r.reg); break;
            case BO::BitXor: line("  " + t + " = xor i32 " + l.reg + ", " + r.reg); break;
            case BO::Shl: line("  " + t + " = shl i32 " + l.reg + ", " + r.reg); break;
            case BO::Shr: line("  " + t + " = " + (isUnsigned(l.ty) ? "lshr" : "ashr") + " i32 " + l.reg + ", " + r.reg); break;
            default: {
                std::string pred;
                switch (b.op) {
                    case BO::Eq: pred = "eq"; break;
                    case BO::Ne: pred = "ne"; break;
                    case BO::Lt: pred = isUnsigned(l.ty) ? "ult" : "slt"; break;
                    case BO::Le: pred = isUnsigned(l.ty) ? "ule" : "sle"; break;
                    case BO::Gt: pred = isUnsigned(l.ty) ? "ugt" : "sgt"; break;
                    case BO::Ge: pred = isUnsigned(l.ty) ? "uge" : "sge"; break;
                    default:     pred = "eq"; break;
                }
                line("  " + t + " = icmp " + pred + " i32 " + l.reg + ", " + r.reg);
                break;
            }
        }
        return {t, ty};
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
            if (i) args += ", ";
            args += "i32 " + a.reg;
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

    void IrGen::emitReturnValue(const Value& v) {
        if (isUnitType(curReturn_)) {
            line("  ret void");
        } else {
            line("  ret i32 " + (v.reg.empty() ? std::string("0") : v.reg));
        }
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
