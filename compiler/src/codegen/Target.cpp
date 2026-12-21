#include <cassert>
#include "codegen/Target.h"

namespace rx::codegen {
    std::size_t Target::alignOf(const mir::TypePtr& ty) {
        if (!ty) {
            return 1;
        }
        using mir::TypeKind;
        switch (ty->kind) {
            case TypeKind::Void:
            case TypeKind::I1:
            case TypeKind::I8:
                return 1;
            case TypeKind::I32:
            case TypeKind::Ptr:
                return 4;
            case TypeKind::Array:
                return alignOf(ty->element);
            case TypeKind::Struct: {
                std::size_t align = 1;
                for (const auto& field : ty->fields) {
                    std::size_t fieldAlign = alignOf(field.second);
                    if (fieldAlign > align) {
                        align = fieldAlign;
                    }
                }
                return align;
            }
        }
        return 1;
    }

    std::size_t Target::sizeOf(const mir::TypePtr& ty) {
        if (!ty) {
            return 0;
        }
        using mir::TypeKind;
        switch (ty->kind) {
            case TypeKind::Void:
                return 0;
            case TypeKind::I1:
            case TypeKind::I8:
                return 1;
            case TypeKind::I32:
            case TypeKind::Ptr:
                return 4;
            case TypeKind::Array:
                return alignUp(sizeOf(ty->element) * ty->count, alignOf(ty->element));
            case TypeKind::Struct: {
                std::size_t offset = 0;
                for (const auto& field : ty->fields) {
                    offset = alignUp(offset, alignOf(field.second));
                    offset += sizeOf(field.second);
                }
                return alignUp(offset, alignOf(ty));
            }
        }
        return 0;
    }

    bool Target::isScalar(const mir::TypePtr& ty) {
        if (!ty) {
            return false;
        }
        using mir::TypeKind;
        return ty->kind == TypeKind::I1 || ty->kind == TypeKind::I8 || ty->kind == TypeKind::I32 || ty->kind == TypeKind::Ptr;
    }

     Target::StructLayout Target::layoutOfStruct(const mir::TypePtr& ty) {
        StructLayout layout;
        if (!ty || ty->kind != mir::TypeKind::Struct) {
            return layout;
        }
        layout.align = alignOf(ty);
        layout.offsets.reserve(ty->fields.size());
        std::size_t offset = 0;
        for (const auto& field : ty->fields) {
            offset = alignUp(offset, alignOf(field.second));
            layout.offsets.push_back(offset);
            offset += sizeOf(field.second);
        }
        layout.size = alignUp(offset, layout.align);
        return layout;
    }

    std::size_t Target::fieldOffset(const mir::TypePtr& ty, std::size_t index) {
        assert(ty && ty->kind == mir::TypeKind::Struct); // 断言是结构体
        assert(index < ty->fields.size()); // 断言 index 不越界
        return layoutOfStruct(ty).offsets[index];
    }

    std::size_t Target::fieldOffset(const mir::TypePtr& ty, const std::string& name) {
        assert(ty && ty->kind == mir::TypeKind::Struct); // 断言是结构体
        StructLayout layout = layoutOfStruct(ty);
        for (std::size_t i = 0; i < ty->fields.size(); ++i) {
            if (ty->fields[i].first == name) {
                return layout.offsets[i];
            }
        }
        assert(false && "field not found");
        return 0;
    }
}