// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <memory>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/context.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "index_lock_utils.h"
#include "index/b_plus_tree.h"
#include "index/index_manager.h"
#include "record/rm_defs.h"
#include "record/rm_file_handle.h"
#include "system/sm_manager.h"
#include "system/sm_meta.h"
#include "transaction/concurrency/lock_manager.h"
#include "transaction/txn_defs.h"
#include "transaction/transaction.h"

class UpdateExecutor : public AbstractExecutor {
private:
    TabMeta tab_;
    std::vector<Condition> conds_;
    RmFileHandle* fh_;
    std::vector<Rid> rids_;
    std::string tab_name_;
    std::vector<SetClause> set_clauses_;
    SmManager* sm_manager_;

public:
    UpdateExecutor(SmManager* sm_manager,
                   const std::string& tab_name,
                   std::vector<SetClause> set_clauses,
                   std::vector<Condition> conds,
                   std::vector<Rid> rids,
                   Context* context) {
        sm_manager_ = sm_manager;
        tab_name_ = tab_name;
        set_clauses_ = std::move(set_clauses);
        tab_ = sm_manager_->db_.get_table(tab_name);
        fh_ = sm_manager_->fhs_.at(tab_name).get();
        conds_ = std::move(conds);
        rids_ = std::move(rids);
        context_ = context;
    }
    /**
     * @brief 按 rids_ 逐条更新记录，并维护表上的全部索引。
     * @throws DuplicateKeyError 新值与某个唯一索引中已有的 key 冲突。抛出前，发生冲突的这一行
     *         （记录本身以及它在所有索引中的项）必须恢复原状。
     * @note 把一行的唯一键更新为它原来的值不算冲突。
     */
    std::unique_ptr<RmRecord> next() override {
        for (const Rid& rid : rids_) {
            Transaction* txn = context_ == nullptr ? nullptr : context_->transaction();
            if (txn != nullptr && context_->lock_manager() != nullptr) {
                context_->lock_manager()->lock_IX_on_table(txn, fh_->fd());
                context_->lock_manager()->lock_exclusive_on_record(txn, rid, fh_->fd());
            }
            auto old_record = fh_->get_record(rid, context_);
            RmRecord new_record = *old_record;
            for (const SetClause& clause : set_clauses_) {
                const ColMeta& column = *tab_.get_col(clause.lhs.col_name);
                if (clause.rhs.type != column.type) {
                    throw IncompatibleTypeError(coltype2str(column.type), coltype2str(clause.rhs.type));
                }
                if (clause.rhs.raw == nullptr || clause.rhs.raw->size != column.len) {
                    throw InternalError("Update value was not encoded for its target column");
                }
                std::memcpy(new_record.data + column.offset, clause.rhs.raw->data, static_cast<size_t>(column.len));
            }

            struct IndexChange {
                BPlusTree* tree;
                std::vector<char> old_key;
                std::vector<char> new_key;
            };
            std::vector<IndexChange> changes;
            changes.reserve(tab_.indexes.size());
            for (const IndexMeta& index : tab_.indexes) {
                const std::string name = sm_manager_->get_index_manager()->make_index_name(tab_name_, index.cols);
                changes.push_back({sm_manager_->indexes_.at(name).get(), index.make_key(old_record->data),
                                   index.make_key(new_record.data)});
            }

            for (size_t i = 0; i < changes.size(); ++i) {
                lock_index_key_exclusive(context_, changes[i].tree, tab_.indexes[i], changes[i].old_key);
                lock_index_key_exclusive(context_, changes[i].tree, tab_.indexes[i], changes[i].new_key);
            }

            std::vector<size_t> removed;
            std::vector<size_t> inserted;
            try {
                for (size_t i = 0; i < changes.size(); ++i) {
                    changes[i].tree->delete_entry(changes[i].old_key.data(), rid, txn);
                    removed.push_back(i);
                }
                for (size_t i = 0; i < changes.size(); ++i) {
                    changes[i].tree->insert_entry(changes[i].new_key.data(), rid, txn);
                    inserted.push_back(i);
                }
                fh_->update_record(rid, new_record.data, context_);
                if (txn != nullptr) {
                    txn->append_write_record(WriteRecord(WType::UPDATE_TUPLE, tab_name_, rid, *old_record));
                }
            } catch (...) {
                for (auto it = inserted.rbegin(); it != inserted.rend(); ++it) {
                    changes[*it].tree->delete_entry(changes[*it].new_key.data(), rid, txn);
                }
                for (size_t i : removed) {
                    changes[i].tree->insert_entry(changes[i].old_key.data(), rid, txn);
                }
                throw;
            }
        }
        return nullptr;
    }

    Rid& rid() override { return abstract_rid_; }
};
