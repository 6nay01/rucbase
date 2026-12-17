// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "executor_utils.h"
#include "record/rm_defs.h"
#include "system/sm_meta.h"

class NestedLoopJoinExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> left_;   // 左儿子节点（需要join的表）
    std::unique_ptr<AbstractExecutor> right_;  // 右儿子节点（需要join的表）
    size_t len_;                               // join后获得的每条记录的长度
    std::vector<ColMeta> cols_;                // join后获得的记录的字段

    std::vector<Condition> fed_conds_;  // join条件
    bool is_end_;

    void seek_match() {
        while (!left_->is_end() && !right_->is_end()) {
            auto left_record = left_->next();
            auto right_record = right_->next();
            RmRecord joined(static_cast<int>(len_));
            std::memcpy(joined.data, left_record->data, left_record->size);
            std::memcpy(joined.data + left_->tuple_len(), right_record->data, right_record->size);
            if (executor_utils::conditions(fed_conds_, cols_, joined.data)) {
                is_end_ = false;
                return;
            }
            advance_candidate();
        }
        is_end_ = true;
    }

    void advance_candidate() {
        right_->next_tuple();
        if (right_->is_end()) {
            left_->next_tuple();
            if (!left_->is_end()) right_->begin_tuple();
        }
    }

public:
    NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left,
                           std::unique_ptr<AbstractExecutor> right,
                           std::vector<Condition> conds) {
        left_ = std::move(left);
        right_ = std::move(right);
        len_ = left_->tuple_len() + right_->tuple_len();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto& col : right_cols) {
            col.offset += static_cast<int>(left_->tuple_len());
        }

        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());
        is_end_ = false;
        fed_conds_ = std::move(conds);
    }

    void begin_tuple() override {
        left_->begin_tuple();
        right_->begin_tuple();
        seek_match();
    }

    void next_tuple() override {
        if (is_end_) return;
        advance_candidate();
        seek_match();
    }

    std::unique_ptr<RmRecord> next() override {
        if (is_end_) throw InternalError("NestedLoopJoinExecutor::next called after end");
        auto left_record = left_->next();
        auto right_record = right_->next();
        auto joined = std::make_unique<RmRecord>(static_cast<int>(len_));
        std::memcpy(joined->data, left_record->data, left_record->size);
        std::memcpy(joined->data + left_->tuple_len(), right_record->data, right_record->size);
        return joined;
    }

    size_t tuple_len() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    bool is_end() const override { return is_end_; }

    ColMeta get_col_offset(const TabCol& target) override { return *get_col(cols_, target); }

    Rid& rid() override { return abstract_rid_; }
};
