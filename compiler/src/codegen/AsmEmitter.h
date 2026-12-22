#pragma once

#include <cstddef>
#include <cstdint>
#include <ostream>
#include <string>
#include <vector>

namespace rx::codegen {
    class AsmEmitter {
    public:
        explicit AsmEmitter(std::ostream& out) : out_(out) {}

        std::ostream& out() { return out_; }

        // 段切换
        // 切到代码段
        void text() {
            directive(".text");
        }
        // 切到已初始化数据段
        void data() {
            directive(".data");
        }
        // 切到只读数据段（字符串常量放这里）
        void rodata() {
            directive(".rodata");
        }
        // 切到未初始化数据段
        void bss() {
            directive(".bss");
        }

        // 通用指示符 / 符号 / 标签 / 指令
        void directive(const std::string& line) {
            out_ << "    " << line << '\n';
        }
        // 声明全局符号
        void globl(const std::string& name) {
            out_ << "    .globl " << name << '\n';
        }
        // 输出标签
        void label(const std::string& name) {
            out_ << name << ":\n";
        }
        // 直接输出一条完整指令文本
        void instruction(const std::string& line) {
            out_ << "    " << line << '\n';
        }
        // 更结构化的指令输出，把助记符和操作数分开传
        void op(const std::string& mnemonic, const std::string& operands) {
            out_ << "    " << mnemonic;
            if (!operands.empty()) {
                out_ << ' ' << operands;
            }
            out_ << '\n';
        }
        // 数据
        // REIMU 的 .p2align/.align 参数是 2 的幂指数（log2(bytes)）
        // 入参用字节数(更直观)，内部转换成指数
        void align(std::size_t bytes);
        // 输出字节序列（全局字符串常量用）
        void byte(const std::vector<std::uint8_t>& values);
        // 输出 .word <数值>，用于 4 字节整数常量/地址表
        void word(std::uint32_t value) {
            out_ << "    .word " << value << '\n';
        }
        // 输出 .zero <个数>，用于 .bss 或零填充
        void zero(std::size_t count) {
            out_ << "    .zero " << count << '\n';
        }
        // 全局字符串/字节常量
        // 把 MIR 里的 LLVM 字符串文本（如 c"%d\0A\00"）解码成字节序列
        static std::vector<std::uint8_t> decodeCString(const std::string& initializer);
        // 常量输出便捷函数
        void emitByteConstant(const std::string& name, const std::vector<std::uint8_t>& bytes);
        // 一步完成"解码 + 输出"
        void emitStringConstant(const std::string& name, const std::string& initializer);

    private:
        std::ostream& out_; // 输出流的引用
    };
}