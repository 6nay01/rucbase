// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cassert>
#include <cstddef>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/config.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "executor_utils.h"
#include "index_lock_utils.h"
#include "index/index_manager.h"
#include "index/index_scan.h"
#include "index/b_plus_tree.h"
#include "record/rm_defs.h"
#include "record/rm_file_handle.h"
#include "system/sm_manager.h"
#include "system/sm_meta.h"
#include "transaction/concurrency/lock_manager.h"

class IndexScanExecutor : public AbstractExecutor {
private:
    std::string tab_name_;              // 表名称
    TabMeta tab_;                       // 表的元数据
    std::vector<Condition> conds_;      // 扫描条件
    RmFileHandle* fh_;                  // 表的数据文件句柄
    std::vector<ColMeta> cols_;         // 需要读取的字段
    size_t len_;                        // 选取出来的一条记录的长度
    std::vector<Condition> fed_conds_;  // 扫描条件，和conds_字段相同

    std::vector<std::string> index_col_names_;  // index scan涉及到的索引包含的字段
    IndexMeta index_meta_;                      // index scan涉及到的索引元数据

    Rid rid_{.page_no = INVALID_PAGE_ID, .slot_no = -1};
    std::unique_ptr<RecScan> scan_;

    SmManager* sm_manager_;
    BPlusTree* tree_ = nullptr;

    struct ScanBounds {
        std::optional<std::vector<char>> lower;
        bool lower_inclusive = false;
        std::optional<std::vector<char>> upper;
        bool upper_inclusive = false;
    };

    void advance_to_match() {
        while (scan_ != nullptr && !scan_->is_end()) {
            rid_ = scan_->rid();
            auto record = fh_->get_record(rid_, context_);
            if (executor_utils::conditions(fed_conds_, cols_, record->data)) return;
            scan_->next();
        }
        rid_ = {.page_no = INVALID_PAGE_ID, .slot_no = -1};
    }

    std::vector<char> make_equality_key() const {
        std::vector<char> key(static_cast<size_t>(index_meta_.col_tot_len));
        size_t offset = 0;
        for (const ColMeta& column : index_meta_.cols) {
            const auto condition = std::ranges::find_if(conds_, [&](const Condition& candidate) {
                return candidate.is_rhs_val && candidate.op == OP_EQ && candidate.lhs_col.tab_name == tab_name_ &&
                       candidate.lhs_col.col_name == column.name;
            });
            if (condition == conds_.end()) {
                throw InternalError("Index scan requires equality conditions for every index column");
            }
            if (condition->rhs_val.type != column.type || condition->rhs_val.raw == nullptr ||
                condition->rhs_val.raw->size != column.len) {
                throw InternalError("Index scan equality value is not encoded for its index column");
            }
            std::memcpy(key.data() + offset, condition->rhs_val.raw->data, static_cast<size_t>(column.len));
            offset += static_cast<size_t>(column.len);
        }
        return key;
    }

    ScanBounds make_scan_bounds() const {
        if (index_meta_.cols.size() != 1) {
            const std::vector<char> key = make_equality_key();
            return {.lower = key, .lower_inclusive = true, .upper = key, .upper_inclusive = true};
        }

        const ColMeta& indexed_column = index_meta_.cols.front();
        ScanBounds bounds;
        const auto update_lower = [&](const std::vector<char>& key, bool inclusive) {
            if (!bounds.lower.has_value()) {
                bounds.lower = key;
                bounds.lower_inclusive = inclusive;
                return;
            }
            const int cmp = compare_index_key(key.data(), bounds.lower->data(), indexed_column.type,
                                              indexed_column.len);
            if (cmp > 0 || (cmp == 0 && !inclusive)) {
                bounds.lower = key;
                bounds.lower_inclusive = inclusive;
            }
        };
        const auto update_upper = [&](const std::vector<char>& key, bool inclusive) {
            if (!bounds.upper.has_value()) {
                bounds.upper = key;
                bounds.upper_inclusive = inclusive;
                return;
            }
            const int cmp = compare_index_key(key.data(), bounds.upper->data(), indexed_column.type,
                                              indexed_column.len);
            if (cmp < 0 || (cmp == 0 && !inclusive)) {
                bounds.upper = key;
                bounds.upper_inclusive = inclusive;
            }
        };

        for (const Condition& condition : conds_) {
            if (!condition.is_rhs_val || condition.lhs_col.tab_name != tab_name_ ||
                condition.lhs_col.col_name != indexed_column.name) {
                continue;
            }
            if (condition.rhs_val.type != indexed_column.type || condition.rhs_val.raw == nullptr ||
                condition.rhs_val.raw->size != indexed_column.len) {
                throw InternalError("Index scan bound is not encoded for its index column");
            }
            std::vector<char> key(static_cast<size_t>(indexed_column.len));
            std::memcpy(key.data(), condition.rhs_val.raw->data, key.size());
            switch (condition.op) {
                case OP_EQ:
                    update_lower(key, true);
                    update_upper(key, true);
                    break;
                case OP_GT:
                    update_lower(key, false);
                    break;
                case OP_GE:
                    update_lower(key, true);
                    break;
                case OP_LT:
                    update_upper(key, false);
                    break;
                case OP_LE:
                    update_upper(key, true);
                    break;
                case OP_NE:
                    throw InternalError("Index range scan does not support != bounds");
            }
        }
        return bounds;
    }

public:
    IndexScanExecutor(SmManager* sm_manager,
                      std::string tab_name,
                      std::vector<Condition> conds,
                      std::vector<std::string> index_col_names,
                      Context* context) {
        sm_manager_ = sm_manager;
        context_ = context;
        tab_name_ = std::move(tab_name);
        tab_ = sm_manager_->db_.get_table(tab_name_);
        conds_ = std::move(conds);
        // index_no_ = index_no;
        // 按值形参 + move 到成员：避免再拷贝一份 vector。
        index_col_names_ = std::move(index_col_names);
        index_meta_ = *(tab_.get_index_meta(index_col_names_));
        fh_ = sm_manager_->fhs_.at(tab_name_).get();
        const std::string index_name = sm_manager_->get_index_manager()->make_index_name(tab_name_, index_meta_.cols);
        tree_ = sm_manager_->indexes_.at(index_name).get();
        cols_ = tab_.cols;
        len_ = cols_.back().offset + cols_.back().len;
        std::map<CompOp, CompOp> swap_op = {
            {OP_EQ, OP_EQ}, {OP_NE, OP_NE}, {OP_LT, OP_GT}, {OP_GT, OP_LT}, {OP_LE, OP_GE}, {OP_GE, OP_LE},
        };

        for (auto& cond : conds_) {
            if (cond.lhs_col.tab_name != tab_name_) {
                // lhs is on other table, now rhs must be on this table
                assert(!cond.is_rhs_val && cond.rhs_col.tab_name == tab_name_);
                // swap lhs and rhs
                std::swap(cond.lhs_col, cond.rhs_col);
                cond.op = swap_op.at(cond.op);
            }
        }
        fed_conds_ = conds_;
    }

    void begin_tuple() override {
        if (context_ != nullptr && context_->transaction() != nullptr && context_->lock_manager() != nullptr) {
            context_->lock_manager()->lock_IS_on_table(context_->transaction(), fh_->fd());
        }
        ScanBounds bounds = make_scan_bounds();
        if (context_ != nullptr && context_->transaction() != nullptr && context_->lock_manager() != nullptr) {
            context_->lock_manager()->lock_shared_on_index_range(context_->transaction(), tree_->file_descriptor(),
                                                                 bounds.lower, bounds.lower_inclusive, bounds.upper,
                                                                 bounds.upper_inclusive,
                                                                 index_column_types(index_meta_),
                                                                 index_column_lengths(index_meta_));
        }

        if (bounds.lower.has_value() && bounds.upper.has_value()) {
            const int cmp = compare_index_key(bounds.lower->data(), bounds.upper->data(),
                                              index_column_types(index_meta_), index_column_lengths(index_meta_));
            if (cmp > 0 || (cmp == 0 && (!bounds.lower_inclusive || !bounds.upper_inclusive))) {
                const IndexPosition end = tree_->leaf_end();
                scan_ = std::make_unique<IndexScan>(tree_, end, end);
                rid_ = {.page_no = INVALID_PAGE_ID, .slot_no = -1};
                return;
            }
        }

        const IndexPosition begin = !bounds.lower.has_value()
                                        ? tree_->leaf_begin()
                                        : (bounds.lower_inclusive ? tree_->lower_bound(bounds.lower->data())
                                                                  : tree_->upper_bound(bounds.lower->data()));
        const IndexPosition end = !bounds.upper.has_value()
                                      ? tree_->leaf_end()
                                      : (bounds.upper_inclusive ? tree_->upper_bound(bounds.upper->data())
                                                                : tree_->lower_bound(bounds.upper->data()));
        scan_ = std::make_unique<IndexScan>(tree_, begin, end);
        advance_to_match();
    }

    void next_tuple() override {
        if (scan_ == nullptr || scan_->is_end()) return;
        scan_->next();
        advance_to_match();
    }

    std::unique_ptr<RmRecord> next() override {
        if (is_end()) throw InternalError("IndexScanExecutor::next called after end");
        return fh_->get_record(rid_, context_);
    }

    size_t tuple_len() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    ColMeta get_col_offset(const TabCol& target) override { return *get_col(cols_, target); }

    bool is_end() const override { return rid_.page_no == INVALID_PAGE_ID; }

    Rid& rid() override { return rid_; }
};
