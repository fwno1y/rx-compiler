#pragma once

#include <cstddef>
#include <string>
#include <vector>
#include "mir/Mir.h"

namespace rx::codegen {

    struct Target {
        static constexpr int kWordSize = 4; // RV32 i32/指针都是 4 字节
        static constexpr int kStackAlign = 16; // RISC-V psABI 要求栈指针 16 字节对齐
        static constexpr int kArgRegs = 8; // 整数参数寄存器 a0-a7 共 8 个；第 9 个及以后走栈
        // 枚举硬件寄存器编号 x0...x31, 排列对应 RISC-V ABI
        // 每个枚举值都严格等于 xN 的 N。这个顺序与 vendor/REIMU/src/riscv/register.cpp 的 kRegisterMap 完全一致，也和下面的 kRegNames 下标对齐
        enum Reg : int {
            zero = 0,
            ra = 1, // return address，函数返回地址
            sp = 2, // stack pointer，栈指针
            gp = 3, // global pointer，全局数据指针
            tp = 4, // thread pointer，线程局部存储指针
            t0 = 5, // temporary，caller-saved 临时寄存器
            t1 = 6,
            t2 = 7,
            s0 = 8, // saved / frame pointer，callee-saved，可作帧指针
            s1 = 9, // saved，callee-saved
            a0 = 10, // argument，参数/返回值寄存器（kArgRegs=8 即指这个）
            a1 = 11,
            a2 = 12,
            a3 = 13,
            a4 = 14,
            a5 = 15,
            a6 = 16,
            a7 = 17,
            s2 = 18, // saved，callee-saved
            s3 = 19,
            s4 = 20,
            s5 = 21,
            s6 = 22,
            s7 = 23,
            s8 = 24,
            s9 = 25,
            s10 = 26,
            s11 = 27,
            t3 = 28, // temporary，caller-saved
            t4 = 29,
            t5 = 30,
            t6 = 31,
        };
        // 寄存器名表：下标 = 硬件编号 xN，值 = 汇编要打印的 ABI 名
        static constexpr const char* kRegNames[32] = {
            "zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2",
            "s0", "s1", "a0", "a1", "a2", "a3", "a4", "a5",
            "a6", "a7", "s2", "s3", "s4", "s5", "s6", "s7",
            "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6"
        };
        // 调用者保存寄存器：被调用函数可以随意改写它们，所以跨调用还活着的值不能指望它们保留
        static constexpr int kCallerSaved[] = {
            ra, t0, t1, t2, t3, t4, t5, t6,
            a0, a1, a2, a3, a4, a5, a6, a7
        };
        // 被调用者保存寄存器：适合放"跨调用存活"的值
        static constexpr int kCalleeSaved[] = {
            s0, s1, s2, s3, s4, s5, s6, s7, s8, s9, s10, s11
        };
        // 辅助函数
        // 输入编号、输出名字
        static constexpr const char* regName(int r) {
            return kRegNames[r & 31];
        }
        // 取第 index 个参数寄存器编号， 保证 0 <= index < 8
        static constexpr int argReg(int index) {
            return a0 + index;
        }
        // 向上取整对齐函数
        static constexpr std::size_t alignUp(std::size_t value, std::size_t align) {
            return (value + align - 1) / align * align;
        }
        // 返回该类型的对齐字节数
        static std::size_t alignOf(const mir::TypePtr& ty);
        // 返回该类型的占用字节数
        static std::size_t sizeOf(const mir::TypePtr& ty);
        // 判断该类型是否为标量类型
        static bool isScalar(const mir::TypePtr& ty);
        // 一次算出结构体布局后的返回包
        struct StructLayout {
            std::size_t size = 0; // 结构体总大小（含尾部 padding）
            std::size_t align = 1; // 结构体对齐（字段对齐最大值）
            std::vector<std::size_t> offsets; // 每个字段相对结构体起始的字节偏移，下标与 ty->fields 一一对应
        };
        // 返回上面的布局包
        static StructLayout layoutOfStruct(const mir::TypePtr& ty);
        // 字段字节偏移，两个重载，一个按字段序号、一个按字段名
        static std::size_t fieldOffset(const mir::TypePtr& ty, std::size_t index);
        static std::size_t fieldOffset(const mir::TypePtr& ty, const std::string& name);
    };
}
