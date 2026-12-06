#pragma once
#include <string>
#include "ast/AST.h"
#include "Diagnostics.h"
#include "Symbols.h"
#include "Ty.h"
#include "ConstEval.h"
#include "Layout.h"
#include "Traits.h"

namespace rx::sema {
    class Sema {
    public:
        explicit Sema(const ast::Crate& crate) : crate_(crate), traits_(symbols_, diags_), constEval_(symbols_, diags_,
                         [this](const ast::Type* t) { return resolveType(t); }) {}
        bool run(); // 执行完整语义分析，返回是否无错误
        const Diagnostics& diagnostics() const {
            return diags_;
        }
        const SymbolTable& symbols() const {
            return symbols_;
        }
        const std::unordered_map<const ast::Expr*, TyPtr>& exprTypes() const {
            return exprTypes_;
        }
        const std::unordered_map<std::string, ConstValue>& constValues() const {
            return constValues_;
        }
        // IR 阶段复用 Sema 已经解析过的显式类型（例如 let 的类型标注）
        TyPtr resolvedType(const ast::Type* t) const {
            auto it = resolvedTypes_.find(t);
            return it == resolvedTypes_.end() ? nullptr : it->second;
        }

    private:
        // 每个正在检查的循环一个上下文，栈顶是最近的可跳转目标
        struct LoopCtx {
            TyPtr breakTy; // break 值类型；无值 break 记为 ()
            bool isWhile = false; // while 不接受 break 值
            bool sawBreak = false; // 是否出现过 break
            TyPtr expected; // 用于推断 break
        };

        const ast::Crate& crate_; //被检查的AST根
        Diagnostics diags_; // 所有语义错误
        SymbolTable symbols_; // 符号表
        Traits traits_; // Copy/Clone/PartialEq/Eq 能力推导器
        TyPtr curReturn_; // 当前所在函数的返回类型
        std::string curSelfType_; // impl / struct 上下文里的 Self 实际类型名
        std::vector<LoopCtx> loops; // 循环上下文栈，栈顶是最近的可跳转目标
        ConstEval constEval_; // 常量求值器
        std::unordered_map<const ast::Expr*, TyPtr> exprTypes_; // 每个表达式 ->  推导出的语义类型
        std::unordered_map<std::string, ConstValue> constValues_; // 已经求值过的常量：key 是 "NAME" 或 "Type::NAME"
        std::unordered_map<const ast::Type*, TyPtr> resolvedTypes_; // 已经解析过的显式类型

        // 容器/方法辅助
        TyPtr unref(const TyPtr& t); // 去掉所有引用层
        bool canCoerce(const TyPtr& actual, const TyPtr& expected); // 判断隐式转换是否允许， &mut T -> &T 等
        TyPtr scalarView(const TyPtr& t, bool& ok); // 剥一层共享引用的标量视图
        TyPtr lub(const TyPtr& a, const TyPtr& b, const ast::SourceLoc& loc); // 引用 LUB：&mut T / &T -> &T
        TyPtr typeArgOf(const ast::PathSegment& seg); // 取 <T> 里的 T
        std::optional<TyPtr> tryBuiltinCall(const ast::Path* p, const ast::Call* c); // Box/Vec 构造/关联调用
        std::optional<TyPtr> tryExplicitAssocCall(const ast::Path* p, const ast::Call* c);   // 处理 Type::method(args) 显式关联调用
        bool isMutableAccess(const ast::Expr* e, const TyPtr& ty); // 判断一次访问是否具有可变权限

        // 收集
        void declareBuiltins(); // 登记内建函数
        void collectItems(); // 收集所有顶层项
        void collectStruct(const ast::StructDef* s); // 登记结构体名字与字段占位
        void resolveStruct(const ast::StructDef* s); // 解析结构体字段类型与 derive 标记
        void collectFunction(const ast::FunctionDef* f); // 登记函数符号与签名
        void collectConst(const ast::ConstItem* c); // 登记常量符号与类型
        void collectImpl(const ast::Impl* impl); // 收集 impl 中的方法与关联常量
        // 类型解析
        TyPtr resolveType(const ast::Type* t); // AST 类型 -> Ty
        TyPtr resolveNamedType(const ast::TypePath* tp); // 解析命名类型（整型/bool/Self/Box/Vec/结构体）
        TyPtr resolveFunctionType(const ast::FunctionDef* f); // 由函数定义构造 Fn 类型
        // 检查
        void checkFunction(const ast::FunctionDef* f); // 检查单个函数体
        TyPtr checkBlock(const ast::Block* b, bool createsScope, TyPtr expected = nullptr); // 检查语句块并返回块类型
        TyPtr checkExprImpl(const ast::Expr* e,  TyPtr expected = nullptr);
        TyPtr checkExpr(const ast::Expr* e, TyPtr expected = nullptr); // 表达式类型检查的总分发
        TyPtr checkLiteral(const ast::Literal* n, const TyPtr& expected); // 字面量类型
        TyPtr checkPath(const ast::Path* n); // 路径/名字/关联常量
        TyPtr checkBinary(const ast::Binary* n); // 二元运算
        TyPtr checkUnary(const ast::Unary* n); // 一元运算（含取引用/解引用）
        TyPtr checkAssign(const ast::Assign* n); // 赋值与复合赋值
        TyPtr checkCast(const ast::Cast* n); // as 强转
        TyPtr checkCall(const ast::Call* n); // 函数调用
        TyPtr checkMethodCall(const ast::MethodCall* n); // 方法调用
        TyPtr checkField(const ast::Field* n); // 字段访问
        TyPtr checkIndex(const ast::Index* n); // 下标访问
        TyPtr checkIf(const ast::If* n, const TyPtr& expected); // if 表达式
        TyPtr checkLoop(const ast::Loop* n, const TyPtr& expected); // loop 表达式
        TyPtr checkWhile(const ast::While* n); // while 循环
        TyPtr checkReturn(const ast::Return* n); // return
        TyPtr checkBreak(const ast::Break* n); // break
        TyPtr checkStructLit(const ast::StructLit* n); // 结构体字面量
        TyPtr checkArrayLit(const ast::ArrayLit* n, const TyPtr& expected); // 数组字面量
        TyPtr checkArrayRepeat(const ast::ArrayRepeat* n, const TyPtr& expected); // [v; N] 重复数组
        TyPtr checkStmt(const ast::Stmt* s); // 语句检查
        void checkMain(); // 校验 main
        void checkConstants(); // 求值全部常量
        void checkLayout(); // 触发布局检查
        // 向诊断器追加错误
        void error(const ast::SourceLoc& loc, const std::string& message) {
            diags_.error(loc, message);
        }
        // 需要查符号表，所以不是 const
        bool isPlace(const ast::Expr* e); // 是否为可赋值位置
        bool isMutablePlace(const ast::Expr* e); // 是否为可变位置
        bool isFrozenPlace(const ast::Expr* e); // 是否经过共享引用投影
        bool isImmutableContainerAccess(const ast::Expr* e); // 不可变 Vec 里取非 Copy 元素
        bool isCopyType(const TyPtr& t, int depth = 0); // 类型是否实现 Copy
    };
}