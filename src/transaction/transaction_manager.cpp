// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "transaction_manager.h"

#include <exception>
#include <vector>

#include "common/context.h"
#include "index/index_manager.h"
#include "record/rm_file_handle.h"
#include "system/sm_manager.h"
#include "transaction/concurrency/lock_manager.h"

namespace {

void apply_index_change(SmManager* sm_manager,
                        const std::string& table_name,
                        const RmRecord& record,
                        const Rid& rid,
                        bool insert) {
    if (sm_manager == nullptr || !sm_manager->db_.is_table(table_name)) return;
    const TabMeta& table = sm_manager->db_.get_table(table_name);
    for (const IndexMeta& index : table.indexes) {
        const std::string name = sm_manager->get_index_manager()->make_index_name(table_name, index.cols);
        auto tree = sm_manager->indexes_.find(name);
        if (tree == sm_manager->indexes_.end()) continue;
        const std::vector<char> key = index.make_key(record.data);
        if (insert) {
            tree->second->insert_entry(key.data(), rid, nullptr);
        } else {
            tree->second->delete_entry(key.data(), rid, nullptr);
        }
    }
}

}  // namespace

/**
 * @brief 创建新事务并由 *this 独占。
 * @note 不要从外部传入 Transaction*。所有事务都必须由本函数 make_unique 后放入 txn_map_。
 */
Transaction* TransactionManager::begin(LogManager* log_manager) {
    (void)log_manager;
    const txn_id_t txn_id = next_txn_id_.fetch_add(1, std::memory_order_relaxed);
    auto txn = std::make_unique<Transaction>(txn_id);
    txn->set_start_ts(next_timestamp_.fetch_add(1, std::memory_order_relaxed));
    Transaction* result = txn.get();
    std::lock_guard<std::mutex> guard(latch_);
    txn_map_.emplace(txn_id, std::move(txn));
    return result;
}

/**
 * @brief 事务的提交方法。
 */
void TransactionManager::commit(Transaction* txn, LogManager* log_manager) {
    (void)log_manager;
    if (txn == nullptr) return;
    txn->set_state(TransactionState::COMMITTED);
    std::vector<LockDataId> locks(txn->lock_set().begin(), txn->lock_set().end());
    for (const LockDataId& lock : locks) lock_manager_->unlock(txn, lock);
    lock_manager_->unlock_index_predicates(txn);
    txn->write_set().clear();
    std::lock_guard<std::mutex> guard(latch_);
    auto it = txn_map_.find(txn->get_transaction_id());
    if (it != txn_map_.end() && it->second.get() == txn) txn_map_.erase(it);
}

/**
 * @brief 事务的终止（回滚）方法。
 */
void TransactionManager::abort(Transaction* txn, LogManager* log_manager) {
    (void)log_manager;
    if (txn == nullptr) return;
    std::exception_ptr rollback_error;
    try {
        auto& writes = txn->write_set();
        while (!writes.empty()) {
            const WriteRecord& write = writes.back();
            auto file = sm_manager_->fhs_.find(write.table_name());
            if (file == sm_manager_->fhs_.end()) {
                writes.pop_back();
                continue;
            }
            switch (write.write_type()) {
                case WType::INSERT_TUPLE: {
                    auto current = file->second->get_record(write.rid(), nullptr);
                    apply_index_change(sm_manager_, write.table_name(), *current, write.rid(), false);
                    file->second->delete_record(write.rid(), nullptr);
                    break;
                }
                case WType::DELETE_TUPLE: {
                    file->second->insert_record(write.rid(), write.record().data);
                    apply_index_change(sm_manager_, write.table_name(), write.record(), write.rid(), true);
                    break;
                }
                case WType::UPDATE_TUPLE: {
                    auto current = file->second->get_record(write.rid(), nullptr);
                    apply_index_change(sm_manager_, write.table_name(), *current, write.rid(), false);
                    file->second->update_record(write.rid(), write.record().data, nullptr);
                    apply_index_change(sm_manager_, write.table_name(), write.record(), write.rid(), true);
                    break;
                }
            }
            writes.pop_back();
        }
    } catch (...) {
        rollback_error = std::current_exception();
    }

    txn->set_state(TransactionState::ABORTED);
    std::vector<LockDataId> locks(txn->lock_set().begin(), txn->lock_set().end());
    for (const LockDataId& lock : locks) lock_manager_->unlock(txn, lock);
    lock_manager_->unlock_index_predicates(txn);
    {
        std::lock_guard<std::mutex> guard(latch_);
        auto it = txn_map_.find(txn->get_transaction_id());
        if (it != txn_map_.end() && it->second.get() == txn) txn_map_.erase(it);
    }
    if (rollback_error) std::rethrow_exception(rollback_error);
}
