// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <cstring>

#include "common/common.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "system/sm_meta.h"

namespace executor_utils {

inline int compare(const char* lhs, const ColMeta& lhs_col, const char* rhs, const ColMeta& rhs_col) {
    if (lhs_col.type != rhs_col.type) {
        throw IncompatibleTypeError(coltype2str(lhs_col.type), coltype2str(rhs_col.type));
    }
    switch (lhs_col.type) {
        case TYPE_INT: {
            int a, b;
            std::memcpy(&a, lhs, sizeof(a));
            std::memcpy(&b, rhs, sizeof(b));
            return (a > b) - (a < b);
        }
        case TYPE_FLOAT: {
            float a, b;
            std::memcpy(&a, lhs, sizeof(a));
            std::memcpy(&b, rhs, sizeof(b));
            return (a > b) - (a < b);
        }
        case TYPE_STRING: {
            const int common = std::min(lhs_col.len, rhs_col.len);
            const int prefix = std::memcmp(lhs, rhs, static_cast<size_t>(common));
            if (prefix != 0) return prefix;
            if (lhs_col.len == rhs_col.len) return 0;
            const char* longer = lhs_col.len > rhs_col.len ? lhs : rhs;
            const int longer_len = std::max(lhs_col.len, rhs_col.len);
            for (int i = common; i < longer_len; ++i) {
                const unsigned char byte = static_cast<unsigned char>(longer[i]);
                if (byte != 0) return lhs_col.len > rhs_col.len ? byte : -byte;
            }
            return 0;
        }
        default:
            throw InternalError("Unexpected data type in executor comparison");
    }
}

inline bool apply(CompOp op, int cmp) {
    switch (op) {
        case OP_EQ: return cmp == 0;
        case OP_NE: return cmp != 0;
        case OP_LT: return cmp < 0;
        case OP_GT: return cmp > 0;
        case OP_LE: return cmp <= 0;
        case OP_GE: return cmp >= 0;
    }
    throw InternalError("Unexpected comparison operator");
}

inline bool condition(const Condition& cond, const std::vector<ColMeta>& cols, const char* record) {
    const ColMeta& lhs_col = *AbstractExecutor::get_col(cols, cond.lhs_col);
    if (cond.is_rhs_val) {
        if (lhs_col.type != cond.rhs_val.type || cond.rhs_val.raw == nullptr) {
            throw InternalError("Condition literal was not encoded for execution");
        }
        ColMeta rhs_col = lhs_col;
        return apply(cond.op, compare(record + lhs_col.offset, lhs_col, cond.rhs_val.raw->data, rhs_col));
    }
    const ColMeta& rhs_col = *AbstractExecutor::get_col(cols, cond.rhs_col);
    return apply(cond.op, compare(record + lhs_col.offset, lhs_col, record + rhs_col.offset, rhs_col));
}

inline bool conditions(const std::vector<Condition>& conds, const std::vector<ColMeta>& cols, const char* record) {
    return std::ranges::all_of(conds, [&](const Condition& cond) { return condition(cond, cols, record); });
}

}  // namespace executor_utils
