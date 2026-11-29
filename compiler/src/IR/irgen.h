#pragma once

#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>
#include <unordered_set>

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
        // 一个“可读写的位置”，例如局部变量、*p、以后 a[i]、s.x。
        struct Place {
            std::string addr; // 指向该位置的指针
            sema::TyPtr ty; // 该位置里存的类型
        };
        // 当前正在生成的一个循环。
        // break/continue 需要知道跳到哪个基本块，loop 还需要知道 break 值存到哪里
        struct LoopCtx {
            std::string breakLabel; // break 的目标块
            std::string continueLabel; // continue 的目标块
            sema::TyPtr ty; // loop 表达式的结果类型
            std::string resultSlot; // break value 的 alloca；空表示 ()
        };

        int slot_ = 0; // 生成唯一的局部 alloca 名字
        std::string freshSlot() {
            return "%s" + std::to_string(slot_++);
        }
        int label_ = 0; // 生成唯一的基本块标签。
        std::string freshLabel(const std::string& base) {
            return base + std::to_string(label_++);
        }
        // 循环上下文栈。
        // 内层 loop 在栈顶，所以 break/continue 总是绑定最近的循环。
        std::vector<LoopCtx> loops_;
        // 已经输出过定义的 struct，避免重复定义
        std::unordered_set<std::string> emittedStructs_;

        std::ostream& out_; // IR 文本输出流
        const sema::Sema& sema_; // 语义分析结果（只读引用）
        int tmp_ = 0; // 临时寄存器计数器
        std::vector<std::unordered_map<std::string, Local>> scopes_; // 作用域栈
        sema::TyPtr curReturn_; // 当前函数的返回类型
        bool terminated_ = false; // 当前块是否已经遇到过 return
        std::string curSelfType_; // 用于 Self::CONST、Self::method 的解析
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
        // 顶层函数
        void emitFunction(const ast::FunctionDef& fn);
        // impl 里的方法
        void emitMethodFunction(const std::string& typeName, const ast::FunctionDef& fn);
        // 顶层函数和方法共用的生成逻辑
        void emitFunctionCommon(const ast::FunctionDef& fn, const std::string& irName, sema::TyPtr fnTy, const std::string& selfType, sema::ReceiverKind receiver);
        // 从 impl 的 target 里取出 struct 名字
        std::string implTargetName(const ast::Impl& impl);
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
        // 生成一个块；createsScope=false 用于函数最外层块
        // 返回值是块的尾表达式值；如果块中途 return/break，返回值可能是 ()
        Value emitBlock(const ast::Block& b, bool createsScope);
        // 求一个表达式的“地址”，用于赋值/取引用/解引用
        Place emitPlace(const ast::Expr& e);
        // 赋值和复合赋值
        Value emitAssign(const ast::Assign& a);
        // 控制流
        Value emitIf(const ast::If& n);
        Value emitLoop(const ast::Loop& n);
        Value emitWhile(const ast::While& n);
        Value emitBreak(const ast::Break& n);
        Value emitContinue(const ast::Continue& n);
        // 短路逻辑 && / ||
        Value emitLogical(const ast::Binary& b);
        // 真正生成二元指令；emitBinary 负责求值和分派，emitBinaryOp 负责发指令
        Value emitBinaryOp(ast::BinaryOp op, Value l, Value r, sema::TyPtr resultTy);
        // 如果值是引用，自动 load 出标量值
        // 例如 (x += &2) 中右值是 &i32，需要 load 成 i32 才能加法
        Value scalarize(Value v);
        // 输出所有 struct 类型定义。
        void emitStructTypes();
        // 输出单个 struct 类型定义；会先输出它依赖的内联 struct。
        void emitStructType(const std::string& name);
        // struct 字段中通过 Array/Struct 内联依赖到的 struct。
        // Ref/Box/Vec 是间接存储，不会形成内联布局依赖。
        void emitInlineStructDeps(const sema::TyPtr& t);
        // 求一个“可用于字段访问的基地址”。
        // 如果表达式不是位置，会先 spill 到临时 alloca；
        // 如果是 Ref/Box，会逐层 load 出真正指向的对象地址。
        Place emitBasePlace(const ast::Expr& e);
        // struct 字面量和字段读取。
        Value emitStructLit(const ast::StructLit& n);
        Value emitField(const ast::Field& n);
        // 数组字面量和重复数组
        Value emitArrayLit(const ast::ArrayLit& n);
        Value emitArrayRepeat(const ast::ArrayRepeat& n);
        // 下标读取
        Value emitIndex(const ast::Index& n);
        // 方法调用；先支持数组 len
        Value emitMethodCall(const ast::MethodCall& n);
        // Box 内建
        Value emitBoxNew(const ast::Call& c);
        Value emitBoxClone(const ast::Call& c);
        // 计算类型大小（字节）
        Value emitTypeSize(const sema::TyPtr& ty);
        // 辅助函数
        void emitReturnValue(const Value& v);
        void emitPrint(const std::string& fmt, const std::string& value);
        Value emitRuntimeGetI32(const ast::Call& call);
    };
} // namespace rx::ir
