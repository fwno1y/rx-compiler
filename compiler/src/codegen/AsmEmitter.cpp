#include "codegen/AsmEmitter.h"
#include <cctype>

namespace rx::codegen {
    void AsmEmitter::align(std::size_t bytes) {
        std::size_t power = 0;
        for (std::size_t aligned = 1; aligned < bytes; aligned <<= 1) {
            ++power;
        }
        directive(".p2align " + std::to_string(power));
    }
    void AsmEmitter::byte(const std::vector<std::uint8_t>& values) {
        if (values.empty()) {
            return;
        }
        out_ << "    .byte ";
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (i != 0) {
                out_ << ", ";
            }
            out_ << static_cast<unsigned>(values[i]);
        }
        out_ << '\n';
    }
    // 全局字符串/字节常量
    // 把 MIR 里的 LLVM 字符串文本（如 c"%d\0A\00"）解码成字节序列
    std::vector<std::uint8_t> AsmEmitter::decodeCString(const std::string& initializer) {
        std::vector<std::uint8_t> bytes; // 结果容器
        std::size_t i = 0;
        // 跳过开头空白
        while (i < initializer.size() && std::isspace(static_cast<unsigned char>(initializer[i]))) {
            ++i;
        }
        // 如果开头是 c 或 C（LLVM 的 c"..." 前缀），跳过它
        if (i < initializer.size() && (initializer[i] == 'c' || initializer[i] == 'C')) {
            ++i;
        }
        // 如果当前是起始双引号 "，跳过
        if (i < initializer.size() && initializer[i] == '"') {
            ++i;
        }
        // 把十六进制字符转 0–15
        auto hexDigit = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        while (i < initializer.size() && initializer[i] != '"') {
            // 取当前字符并后移游标
            char ch = initializer[i++];
            // 不是反斜杠 → 普通字符，直接作为字节压入，continue 处理下一个
            if (ch != '\\') {
                bytes.push_back(static_cast<std::uint8_t>(ch));
                continue;
            }
            // 如果反斜杠后面没有字符（文本坏了），直接 break 防止越界
            if (i >= initializer.size()) {
                break;
            }
            // 取出转义首字符并后移
            char esc = initializer[i++];
            // LLVM 十六进制转义：反斜杠后跟两个十六进制字符，如 \0A、\00
            if (i < initializer.size()) {
                int hi = hexDigit(esc);
                int lo = hexDigit(initializer[i]);
                // 如果两者都是合法十六进制
                if (hi >= 0 && lo >= 0) {
                    bytes.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
                    ++i;
                    continue;
                }
            }
            // 若任意一个不是十六进制,不消耗第二个字符
            switch (esc) {
                case 'n': bytes.push_back(static_cast<std::uint8_t>('\n')); break;
                case 't': bytes.push_back(static_cast<std::uint8_t>('\t')); break;
                case 'r': bytes.push_back(static_cast<std::uint8_t>('\r')); break;
                case '0': bytes.push_back(0); break;
                case '\\': bytes.push_back(static_cast<std::uint8_t>('\\')); break;
                case '"': bytes.push_back(static_cast<std::uint8_t>('"')); break;
                default: bytes.push_back(static_cast<std::uint8_t>(esc)); break;
            }
        }
        return bytes;
    }
    void AsmEmitter::emitByteConstant(const std::string& name, const std::vector<std::uint8_t>& bytes) {
        label(name);
        byte(bytes);
    }
    void AsmEmitter::emitStringConstant(const std::string& name, const std::string& initializer) {
        emitByteConstant(name, decodeCString(initializer));
    }
}
