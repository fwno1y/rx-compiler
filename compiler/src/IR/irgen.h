#pragma once

#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

#include "ast/AST.h"
#include "semantic/Sema.h"

namespace rx::ir {
    class IrGen {
    public:
        // 构造时绑定输出流和语义结果
        IrGen(std::ostream& out, const sema::Sema& sema) : out_(out), sema_(sema) {}
        // 生成整个模块：文件头、格式串、printf/scanf 声明、遍历所有 FunctionDef 调 emitFunction、最后生成 main wrapper
        void emitCrate(const ast::Crate& crate);

    private:
        struct Value {
            std::string reg; // 一个 IR 值名（%t3）或字面常量（42）
            sema::TyPtr ty; // 该值的语义类型
        };
        struct Local {
            std::string addr;  // 局部变量 alloca 地址
            sema::TyPtr ty; // 变量类型
        };

        std::ostream& out_; // IR 文本输出流
        const sema::Sema& sema_; // 语义分析结果（只读引用）
        int tmp_ = 0; // 临时寄存器计数器
        std::vector<std::unordered_map<std::string, Local>> scopes_; // 作用域栈
        sema::TyPtr curReturn_; // 当前函数的返回类型
        bool terminated_ = false; // 当前块是否已经遇到过 return
        // 生成新临时值名
        std::string tmp() {
            return "%t" + std::to_string(tmp_++);
        }
        // 向输出流写一行 IR
        void line(const std::string& s) {
            out_ << s << "\n";
        }
        // 语义类型 → LLVM 类型
        std::string llvmType(const sema::TyPtr& ty);
        // 类型名首字母是 u（u32/usize）就返回 true
        bool isUnsigned(const sema::TyPtr& ty);
        // nullptr 或 Unit
        bool isUnitType(const sema::TyPtr& ty);
        // 从最内层作用域向外找局部变量
        Local* lookupLocal(const std::string& name);
        // 函数生成
        void emitFunction(const ast::FunctionDef& fn);
        // 语句生成
        void emitStmt(const ast::Stmt& s);
        // 表达式生成
        Value emitExpr(const ast::Expr& e);
        Value emitLiteral(const ast::Literal& lit);
        Value emitPath(const ast::Path& p);
        Value emitBinary(const ast::Binary& b);
        Value emitUnary(const ast::Unary& u);
        Value emitCast(const ast::Cast& c);
        Value emitCall(const ast::Call& c);
        Value emitReturn(const ast::Return& r);
        // 辅助函数
        void emitReturnValue(const Value& v);
        void emitPrint(const std::string& fmt, const std::string& value);
        Value emitRuntimeGetI32(const ast::Call& call);
    };
} // namespace rx::ir
