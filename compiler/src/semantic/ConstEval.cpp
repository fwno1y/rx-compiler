#include "ConstEval.h"
#include <algorithm>
#include <cstring>
#include <string>

namespace rx::sema {
namespace {

    std::string intSuffix(const std::string& text) {
        static const char* kSuffixes[] = { "isize", "usize", "i32", "u32" };
        for (auto* s : kSuffixes) {
            std::size_t n = std::strlen(s);
            if (text.size() > n && text.compare(text.size() - n, n, s) == 0)
                return s;
        }
        return {};
    }

    struct ParsedInt {
        long long value = 0;
        std::string suffix;
    };

    // 解析整数字面量：支持 0x/0o/0b、_ 分隔和四种后缀
    std::optional<ParsedInt> parseInt(const std::string& text) {
        ParsedInt out;
        out.suffix = intSuffix(text);

        std::string body = text;
        if (!out.suffix.empty()) body.resize(body.size() - out.suffix.size());

        std::size_t start = 0;
        int base = 10;
        if (body.size() > 2 && body[0] == '0') {
            switch (body[1]) {
                case 'x': case 'X': start = 2; base = 16; break;
                case 'b': case 'B': start = 2; base = 2;  break;
                case 'o': case 'O': start = 2; base = 8;  break;
                default: break;
            }
        }

        std::string digits = body.substr(start);
        digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
        if (digits.empty()) return std::nullopt;

        try { out.value = std::stoll(digits, nullptr, base); }
        catch (...) { return std::nullopt; }
        return out;
    }

    } // namespace

    // 全局常量入口：统一 key 就是常量名本身。
    std::optional<ConstValue> ConstEval::evalGlobal(const std::string& name) {
        return evalRef(name);
    }

    // 关联常量入口：拼成 "Type::NAME"，与 lookupConst 的解析约定保持一致。
    std::optional<ConstValue> ConstEval::evalAssoc(const std::string& typeName, const std::string& name) {
        return evalRef(typeName + "::" + name);
    }

    // 用于数组长度和 repeat 次数：结果必须是 usize 且非负。
    // 这里把 usize 作为期望类型传给 eval，无后缀字面量（如 [i32; 4] 的 4）会被推成 usize。
    std::optional<long long> ConstEval::evalUsize(const ast::Expr* e, const ast::SourceLoc& loc) {
        auto v = eval(e, tyInt("usize"));       // 把 usize 作为期望类型传下去
        if (!v) return std::nullopt;            // 子表达式的错误已经报告过

        // 即使期望是 usize，带后缀的字面量仍可能得到别的类型，
        // 例如 [i32; 1i32] 求值结果是 i32，这里必须拒绝。
        if (!isInt(v->type) || v->type->name != "usize") {
            error(loc, "array length and repeat count must be usize");
            return std::nullopt;
        }
        // 长度在语义上不能为负；负数在转换为 size_t 前就拦下。
        if (v->value < 0) {
            error(loc, "array length cannot be negative");
            return std::nullopt;
        }
        return v->value;
    }

    // 把 key 解析成具体的常量定义：
    //   "N"       -> 全局常量
    //   "Type::N" -> 关联常量（Self 用当前 impl 类型替换）
    // 找不到返回 nullptr，由调用方决定如何报错。
    const ast::ConstItem* ConstEval::lookupConst(const std::string& key) {
        auto pos = key.find("::");
        if (pos == std::string::npos) {
            // 全局名字空间里函数和常量共用，必须确认符号确实是 Const，
            // 而不是同名的顶层函数或内建函数。
            Symbol* s = symbols_.findGlobal(key);
            if (s && s->kind == Symbol::Kind::Const) return s->constItem;
            return nullptr;
        }

        // 关联常量：拆出 "类型名" 和 "常量名" 两段。
        std::string typeName = key.substr(0, pos);
        std::string name = key.substr(pos + 2);
        // Self::X 依赖当前 impl 上下文，由 setSelfType 提前设置。
        if (typeName == "Self") typeName = selfType_;

        auto* info = symbols_.findStruct(typeName);
        if (!info) return nullptr;

        // 关联常量存放在 StructInfo::assocConsts，取回它的 AST 定义。
        auto it = info->assocConsts.find(name);
        return it == info->assocConsts.end() ? nullptr : it->second.def;
    }

    // 常量求值的唯一入口：按 key 找到定义、递归依赖、记忆化并检测环。
    // 返回 nullopt 表示“没有可用值”（可能已经报过错误，也可能依赖失败）。
    std::optional<ConstValue> ConstEval::evalRef(const std::string& key) {
        // 每个常量在 state_ 里有一条记录；首次访问时由 operator[] 创建为 Unresolved。
        Entry& entry = state_[key];

        // 情况 1：还在求值中又绕回来，说明存在依赖环，例如 A = B、B = A。
        // 这里用空 SourceLoc，诊断里不会带行号。
        if (entry.state == State::InProgress) {
            error(ast::SourceLoc{}, "cyclic constant dependency involving `" + key + "`");
            return std::nullopt;
        }
        // 情况 2：已经算完（无论成功还是失败），直接返回缓存。
        // 失败也缓存，避免同一个错误被反复报告。
        if (entry.state == State::Done)
            return entry.hasValue ? std::optional<ConstValue>(entry.value) : std::nullopt;

        // 情况 3：首次求值。先找到常量的 AST 定义。
        const ast::ConstItem* def = lookupConst(key);
        if (!def) {
            error(ast::SourceLoc{}, "constant `" + key + "` cannot be resolved");
            entry.state = State::Done;      // 失败也要收尾，防止反复尝试
            return std::nullopt;
        }

        // 必须先置 InProgress 再递归，否则无法发现 "A 依赖 B，B 又依赖 A" 的环。
        entry.state = State::InProgress;

        // 解析声明类型；解析失败（Error）时直接跳过求值，抑制级联报错。
        TyPtr declared = resolveType_(def->type.get());

        if (!isError(declared)) {
            // 把声明类型作为 expected 传给表达式求值，让无后缀字面量采用它，
            // 例如 const N: usize = 1 + 2 里的 1、2 都会被推成 usize。
            auto value = eval(def->value.get(), declared);
            if (value) {
                // 初始值的类型必须与声明类型严格一致，不做隐式整数转换。
                if (!typeEquals(value->type, declared)) {
                    error(def->loc, "constant initializer does not match its declared type");
                } else {
                    entry.value = *value;
                    entry.hasValue = true;
                }
            }
            // 若 eval 返回 nullopt，说明具体错误已经在 eval/evalPath 里报告过。
        }

        // 收尾：成功存了值就标记 hasValue，失败则保持 false，统一进入 Done。
        entry.state = State::Done;
        return entry.hasValue ? std::optional<ConstValue>(entry.value) : std::nullopt;
    }

    // 把常量表达式里的路径解析成对另一个常量的求值请求。
    // 只支持 "N" 和 "Type::N" / "Self::N"；常量里不允许引用局部变量。
    std::optional<ConstValue> ConstEval::evalPath(const ast::Path* p) {
        if (p->segments.empty()) return std::nullopt;

        // 单段：全局常量名。
        if (p->segments.size() == 1) {
            const std::string& name = p->segments[0].ident.text;
            Symbol* s = symbols_.lookup(name);
            if (!s) {
                error(p->loc, "unresolved constant `" + name + "`");
                return std::nullopt;
            }
            // 常量表达式是编译期求值，不能依赖运行期的局部变量/形参。
            if (s->kind == Symbol::Kind::Local || s->kind == Symbol::Kind::Param) {
                error(p->loc, "constant expression cannot refer to a local `" + name + "`");
                return std::nullopt;
            }
            // 同名函数/内建也不是常量。
            if (s->kind != Symbol::Kind::Const || !s->constItem) {
                error(p->loc, "`" + name + "` is not a constant");
                return std::nullopt;
            }
            // 交给 evalRef：由它负责记忆化、依赖递归和环检测。
            return evalRef(name);
        }

        // 两段：Type::CONST 或 Self::CONST。
        if (p->segments.size() == 2) {
            std::string typeName = p->segments[0].ident.text;
            const std::string& name = p->segments[1].ident.text;
            // Self 依赖当前 impl 上下文，由 setSelfType 设置。
            if (typeName == "Self") typeName = selfType_;
            if (typeName.empty()) {
                error(p->loc, "`Self` is not available here");
                return std::nullopt;
            }
            return evalRef(typeName + "::" + name);
        }

        // 三段及以上：当前语言不支持模块/命名空间路径。
        error(p->loc, "unsupported constant path");
        return std::nullopt;
    }

    // 常量表达式的递归求值器：只接受编译期可确定的最小子集。
    // expected 是“上下文期望类型”，主要用来决定无后缀整数字面量的类型。
    std::optional<ConstValue> ConstEval::eval(const ast::Expr* e, const TyPtr& expected) {
        if (!e) return std::nullopt;

        // ---- 字面量 ----
        // 类型优先级：显式后缀 > expected（若是整型）> 默认 i32。
        if (auto* lit = dynamic_cast<const ast::Literal*>(e)) {
            if (lit->kind == ast::LiteralKind::Bool)
                return ConstValue{tyBool(), lit->text == "true" ? 1 : 0};

            auto parsed = parseInt(lit->text);
            if (!parsed) {
                error(lit->loc, "invalid integer literal");
                return std::nullopt;
            }

            TyPtr ty;
            if (!parsed->suffix.empty()) {
                // 带后缀时以后缀为准，期望类型不能覆盖它。
                ty = builtinIntTy(parsed->suffix);
                if (!ty) {
                    error(lit->loc, "unknown integer suffix");
                    return std::nullopt;
                }
            } else if (isInt(expected)) {
                // 无后缀时采用期望类型，例如把数组长度里的 4 推成 usize。
                ty = expected;
            } else {
                ty = tyInt("i32");
            }
            return ConstValue{ty, parsed->value};
        }

        // ---- 路径：引用另一个常量 ----
        if (auto* p = dynamic_cast<const ast::Path*>(e))
            return evalPath(p);

        // ---- 一元运算：只支持 - 和 ! ----
        if (auto* u = dynamic_cast<const ast::Unary*>(e)) {
            if (u->op == ast::UnaryOp::Neg) {
                auto v = eval(u->operand.get(), expected);
                if (!v) return std::nullopt;
                if (!isInt(v->type) || !v->type->isSigned) {
                    error(u->loc, "unary `-` requires a signed integer");
                    return std::nullopt;
                }
                return ConstValue{v->type, -v->value};
            }
            if (u->op == ast::UnaryOp::Not) {
                auto v = eval(u->operand.get(), expected);
                if (!v) return std::nullopt;
                if (isBool(v->type)) return ConstValue{tyBool(), v->value ? 0 : 1};
                if (isInt(v->type))  return ConstValue{v->type, ~v->value};
                error(u->loc, "invalid operand for `!`");
                return std::nullopt;
            }
            error(u->loc, "unsupported unary operator in constant");
            return std::nullopt;
        }

        // ---- 二元运算：整数算术 / 布尔位运算 ----
        // expected 会同时传给左右两边；两边必须同型，不做隐式整数转换。
        if (auto* b = dynamic_cast<const ast::Binary*>(e)) {
            auto l = eval(b->lhs.get(), expected);
            auto r = eval(b->rhs.get(), expected);
            if (!l || !r) return std::nullopt;   // 子表达式的错误已经报告过

            if (!typeEquals(l->type, r->type)) {
                error(b->loc, "constant operand types must match");
                return std::nullopt;
            }

            if (isInt(l->type)) {
                switch (b->op) {
                    case ast::BinaryOp::Add: return ConstValue{l->type, l->value + r->value};
                    case ast::BinaryOp::Sub: return ConstValue{l->type, l->value - r->value};
                    case ast::BinaryOp::Mul: return ConstValue{l->type, l->value * r->value};
                    case ast::BinaryOp::Div:
                        if (r->value == 0) { error(b->loc, "division by zero"); return std::nullopt; }
                        return ConstValue{l->type, l->value / r->value};
                    case ast::BinaryOp::Rem:
                        if (r->value == 0) { error(b->loc, "division by zero"); return std::nullopt; }
                        return ConstValue{l->type, l->value % r->value};
                    default: break;
                }
            }

            if (isBool(l->type)) {
                // 注意左右两边都会先求值，所以这里没有短路语义。
                switch (b->op) {
                    case ast::BinaryOp::And:    return ConstValue{tyBool(), (l->value && r->value) ? 1 : 0};
                    case ast::BinaryOp::Or:     return ConstValue{tyBool(), (l->value || r->value) ? 1 : 0};
                    case ast::BinaryOp::BitAnd: return ConstValue{tyBool(), (l->value & r->value) ? 1 : 0};
                    case ast::BinaryOp::BitOr:  return ConstValue{tyBool(), (l->value | r->value) ? 1 : 0};
                    case ast::BinaryOp::BitXor: return ConstValue{tyBool(), (l->value ^ r->value) ? 1 : 0};
                    default: break;
                }
            }

            // 比较、移位等其它运算不在常量求值范围内。
            error(b->loc, "unsupported binary operator in constant");
            return std::nullopt;
        }

        // ---- 其它表达式（调用、块、类型转换等）一律不支持 ----
        error(e->loc, "unsupported expression in constant");
        return std::nullopt;
    }
}