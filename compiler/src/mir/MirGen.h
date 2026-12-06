#pragma once

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "ast/AST.h"
#include "mir/Mir.h"
#include "semantic/Sema.h"

namespace rx::mirgen {
    class MirGen {
    public:
        explicit MirGen(const sema::Sema& sema) : sema_(sema), builder_(module_) {}
        mir::Module emit(const ast::Crate& crate);

    private:
        // 变量名 -> 栈地址 + 语义类型
        struct Local {
            mir::ValueId addr = 0;
            sema::TyPtr ty;
        };
        // 可读写位置
        struct Place {
            mir::ValueId addr = 0;
            sema::TyPtr ty;
        };
        // 循环栈，支持 break/continue 和 loop 的 break 值
        struct LoopCtx {
            mir::BasicBlock* breakBlock = nullptr; // break 跳哪里
            mir::BasicBlock* continueBlock = nullptr; // continue 跳哪里
            mir::ValueId resultSlot = 0; // loop 的 break 值存哪里
            sema::TyPtr ty; // loop 表达式的类型
        };

        const sema::Sema& sema_; // 唯一语义事实来源
        mir::Module module_; // 正在构建的模块
        mir::Builder builder_; // 往 module_ 里发指令

        std::vector<std::unordered_map<std::string, Local>> scopes_; // 局部作用域栈
        mir::Function* curFn_ = nullptr; // 当前正在生成的函数
        sema::TyPtr curReturn_; // 当前函数返回类型
        std::string curSelfType_; // impl / Self 上下文类型名
        std::vector<LoopCtx> loops_; // 循环上下文栈
        int label_ = 0; // 标签唯一编号
        std::unordered_set<std::string> definedStructs_; // 已生成的 struct 名，防递归
        // 三条格式串全局
        mir::Global* fmtNl_ = nullptr;
        mir::Global* fmtPlain_ = nullptr;
        mir::Global* fmtIn_ = nullptr;
        mir::TypePtr vecHeaderTy_; // VecHeader 结构体类型缓存
        // 生成唯一基本块标签：base + 编号++
        std::string freshLabel(const std::string& base);
        // 把 Sema 的 Ty 翻译成 MIR 的 Type
        mir::TypePtr mirType(const sema::TyPtr& ty);
        // 按 StructInfo.fieldOrder/fieldTypes 定义 %struct.Name
        void ensureStructType(const std::string& name);
        // 判断 Ty::Int 且名字以 u 开头（u32/usize），用于选择 UDiv/URem/LShr/ICmpULt...
        bool isUnsigned(const sema::TyPtr& ty);
        // 处理顶层普通函数
        void emitFunction(const ast::FunctionDef& fn);
        // 处理 impl 中的方法
        void emitMethodFunction(const std::string& typeName, const ast::FunctionDef& fn);
        // 函数生成的公共主体，所有普通函数和方法都走这里
        void emitFunctionCommon(const ast::FunctionDef& fn, const std::string& irName, sema::TyPtr fnTy, const std::string& selfType, sema::ReceiverKind receiver);
        // 从 impl Target 中取出类型名
        std::string implTargetName(const ast::Impl& impl);
        // 生成块
        mir::ValueId emitBlock(const ast::Block& block, bool createsScope);
        // 处理两种语句：LetStmt 和 ExprStmt
        void emitStmt(const ast::Stmt& stmt);
        // 表达式总分派，按 AST 节点类型调用对应函数
        mir::ValueId emitExpr(const ast::Expr& expr);
        // 表达式 lowering
        mir::ValueId emitLiteral(const ast::Literal& lit);
        mir::ValueId emitPath(const ast::Path& path);
        mir::ValueId emitUnary(const ast::Unary& unary);
        mir::ValueId emitBinary(const ast::Binary& binary);
        mir::ValueId emitLogical(const ast::Binary& binary);
        mir::ValueId emitCast(const ast::Cast& cast);
        mir::ValueId emitCall(const ast::Call& call);
        // Box 与类型大小
        mir::ValueId emitBoxNew(const ast::Call& call);
        mir::ValueId emitTypeSize(const sema::TyPtr& ty);
        // 求一个表达式的地址
        mir::ValueId emitRefValue(const ast::Expr& expr, bool isMut);
        // Vec 运行时
        mir::ValueId emitVecHeader(const ast::Expr& expr);
        mir::ValueId emitVecNew(const ast::Call& call);
        mir::ValueId vecFieldPtr(mir::ValueId header, int index);
        mir::ValueId emitVecLenHeader(mir::ValueId header);
        mir::ValueId emitVecPushHeader(mir::ValueId header, sema::TyPtr vecTy, mir::ValueId value);
        mir::ValueId emitVecRemoveHeader(mir::ValueId header, sema::TyPtr vecTy, mir::ValueId index);
        mir::ValueId emitMethodCall(const ast::MethodCall& call);
        mir::ValueId coerceValue(mir::ValueId value, sema::TyPtr actual, sema::TyPtr expected);
        mir::ValueId scalarizeValue(mir::ValueId value, sema::TyPtr& ty);
        mir::ValueId emitReturn(const ast::Return& ret);
        mir::ValueId emitAssign(const ast::Assign& assign);
        // emitPlace(field) 拿字段地址后 load
        mir::ValueId emitField(const ast::Field& field);
        mir::ValueId emitStructLit(const ast::StructLit& lit);
        mir::ValueId emitArrayLit(const ast::ArrayLit& lit);
        mir::ValueId emitArrayRepeat(const ast::ArrayRepeat& repeat);
        // emitPlace(index) 拿下标地址后 load
        mir::ValueId emitIndex(const ast::Index& index);
        // Clone / Equality 辅助
        bool isCloneType(const sema::TyPtr& ty);
        bool isCloneTypeImpl(const sema::TyPtr& ty, std::unordered_set<std::string>& visiting);
        void emitCloneEqHelpers();
        void emitStructCloneHelper(const std::string& name);
        void emitStructEqHelper(const std::string& name);
        mir::ValueId emitCloneFromPtr(mir::ValueId ptr, sema::TyPtr ty);
        mir::ValueId emitCloneArrayFromPtr(mir::ValueId ptr, sema::TyPtr arrTy);
        mir::ValueId emitCloneBoxPtr(mir::ValueId boxPtr, sema::TyPtr boxTy);
        mir::ValueId emitCloneVecHeader(mir::ValueId header, sema::TyPtr vecTy);
        mir::ValueId emitEqFromPtr(mir::ValueId a, mir::ValueId b, sema::TyPtr ty);
        mir::ValueId emitEqVecHeaders(mir::ValueId aHeader, mir::ValueId bHeader, sema::TyPtr vecTy);
        mir::ValueId emitCloneMethod(const ast::MethodCall& call);
        mir::ValueId emitEquality(const ast::Binary& binary);
        // 控制流
        mir::ValueId emitIf(const ast::If& node);
        mir::ValueId emitWhile(const ast::While& node);
        mir::ValueId emitLoop(const ast::Loop& node);
        mir::ValueId emitBreak(const ast::Break& node);
        mir::ValueId emitContinue(const ast::Continue& node);
        // 返回“可写位置”的地址与类型
        Place emitPlace(const ast::Expr& expr);
        // 求“字段/下标访问的基地址”
        Place emitBasePlace(const ast::Expr& expr);
        void emitReturnValue(mir::ValueId value);
        // 内建 IO
        mir::ValueId emitRuntimeGetI32();

        Local* lookupLocal(const std::string& name);
    };
} // namespace rx::mirgen
