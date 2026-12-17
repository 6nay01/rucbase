// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "lock_manager.h"

#include <algorithm>
#include <numeric>
#include <vector>

#include "index/b_plus_tree.h"
#include "transaction/transaction.h"

bool LockManager::lock(Transaction* txn, const LockDataId& lock_data_id, LockMode lock_mode) {
    if (txn == nullptr) return true;

    std::unique_lock<std::mutex> guard(latch_);
    const TransactionState state = txn->get_state();
    if (state == TransactionState::SHRINKING) {
        throw TransactionAbortException(txn->get_transaction_id(), AbortReason::LOCK_ON_SHIRINKING);
    }
    if (state == TransactionState::COMMITTED || state == TransactionState::ABORTED) {
        throw TransactionAbortException(txn->get_transaction_id(), AbortReason::DEADLOCK_PREVENTION);
    }

    auto& queue = lock_table_[lock_data_id];
    auto existing = std::find_if(queue.request_queue_.begin(), queue.request_queue_.end(), [&](const LockRequest& r) {
        return r.txn_id_ == txn->get_transaction_id();
    });
    if (existing != queue.request_queue_.end()) {
        if (existing->lock_mode_ == LockMode::EXCLUSIVE || existing->lock_mode_ == lock_mode ||
            (existing->lock_mode_ == LockMode::S_IX && lock_mode != LockMode::EXCLUSIVE) ||
            (existing->lock_mode_ == LockMode::INTENTION_EXCLUSIVE &&
             lock_mode == LockMode::INTENTION_SHARED) ||
            (existing->lock_mode_ == LockMode::SHARED && lock_mode == LockMode::INTENTION_SHARED)) {
            return true;
        }
        if ((existing->lock_mode_ == LockMode::SHARED && lock_mode == LockMode::INTENTION_EXCLUSIVE) ||
            (existing->lock_mode_ == LockMode::INTENTION_EXCLUSIVE && lock_mode == LockMode::SHARED)) {
            lock_mode = LockMode::S_IX;
        } else if (existing->lock_mode_ == LockMode::INTENTION_SHARED && lock_mode == LockMode::SHARED) {
            lock_mode = LockMode::SHARED;
        }
    }

    for (const LockRequest& request : queue.request_queue_) {
        if (request.txn_id_ == txn->get_transaction_id()) continue;
        if (!compatible(lock_mode, request.lock_mode_)) {
            if (existing != queue.request_queue_.end()) {
                throw TransactionAbortException(txn->get_transaction_id(), AbortReason::UPGRADE_CONFLICT);
            }
            throw TransactionAbortException(txn->get_transaction_id(), AbortReason::DEADLOCK_PREVENTION);
        }
    }

    if (existing != queue.request_queue_.end()) {
        existing->lock_mode_ = lock_mode;
        existing->granted_ = true;
    } else {
        queue.request_queue_.emplace_back(txn->get_transaction_id(), lock_mode);
        queue.request_queue_.back().granted_ = true;
    }
    txn->lock_set().insert(lock_data_id);
    txn->set_state(TransactionState::GROWING);
    return true;
}

/**
 * @description: 申请行级共享锁
 * @return {bool} 加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {Rid&} rid 加锁的目标记录ID 记录所在的表的fd
 * @param {int} tab_fd
 */
bool LockManager::lock_shared_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    return lock(txn, LockDataId(tab_fd, rid, LockDataType::RECORD), LockMode::SHARED);
}

/**
 * @description: 申请行级排他锁
 * @return {bool} 加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {Rid&} rid 加锁的目标记录ID
 * @param {int} tab_fd 记录所在的表的fd
 */
bool LockManager::lock_exclusive_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    return lock(txn, LockDataId(tab_fd, rid, LockDataType::RECORD), LockMode::EXCLUSIVE);
}

/**
 * @description: 申请表级读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_shared_on_table(Transaction* txn, int tab_fd) {
    return lock(txn, LockDataId(tab_fd, LockDataType::TABLE), LockMode::SHARED);
}

/**
 * @description: 申请表级写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_exclusive_on_table(Transaction* txn, int tab_fd) {
    return lock(txn, LockDataId(tab_fd, LockDataType::TABLE), LockMode::EXCLUSIVE);
}

/**
 * @description: 申请表级意向读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IS_on_table(Transaction* txn, int tab_fd) {
    return lock(txn, LockDataId(tab_fd, LockDataType::TABLE), LockMode::INTENTION_SHARED);
}

/**
 * @description: 申请表级意向写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IX_on_table(Transaction* txn, int tab_fd) {
    return lock(txn, LockDataId(tab_fd, LockDataType::TABLE), LockMode::INTENTION_EXCLUSIVE);
}

bool LockManager::lock_shared_on_index_range(Transaction* txn,
                                             int index_fd,
                                             std::optional<std::vector<char>> lower_key,
                                             bool lower_inclusive,
                                             std::optional<std::vector<char>> upper_key,
                                             bool upper_inclusive,
                                             const std::vector<ColType>& column_types,
                                             const std::vector<int>& column_lengths) {
    if (txn == nullptr) return true;
    if (column_types.empty() || column_types.size() != column_lengths.size()) {
        throw InternalError("Invalid index predicate lock metadata");
    }
    const size_t key_length = std::accumulate(column_lengths.begin(), column_lengths.end(), size_t{0});
    const auto validate_key = [&](const std::optional<std::vector<char>>& key) {
        if (key.has_value() && key->size() != key_length) {
            throw InternalError("Invalid index predicate lock key length");
        }
    };
    validate_key(lower_key);
    validate_key(upper_key);

    std::unique_lock<std::mutex> guard(latch_);
    const TransactionState state = txn->get_state();
    if (state == TransactionState::SHRINKING) {
        throw TransactionAbortException(txn->get_transaction_id(), AbortReason::LOCK_ON_SHIRINKING);
    }
    if (state == TransactionState::COMMITTED || state == TransactionState::ABORTED) {
        throw TransactionAbortException(txn->get_transaction_id(), AbortReason::DEADLOCK_PREVENTION);
    }

    const txn_id_t txn_id = txn->get_transaction_id();
    if (lower_key.has_value() && upper_key.has_value()) {
        const int cmp = compare_index_key(lower_key->data(), upper_key->data(), column_types, column_lengths);
        if (cmp > 0 || (cmp == 0 && (!lower_inclusive || !upper_inclusive))) {
            txn->set_state(TransactionState::GROWING);
            return true;
        }
    }

    auto& locks = index_predicate_locks_[index_fd];
    const auto is_same_range = [&](const IndexPredicateLock& existing) {
        if (existing.txn_id != txn_id || existing.exclusive_key || existing.lower_inclusive != lower_inclusive ||
            existing.upper_inclusive != upper_inclusive || existing.lower_key.has_value() != lower_key.has_value() ||
            existing.upper_key.has_value() != upper_key.has_value()) {
            return false;
        }
        return (!lower_key.has_value() || *existing.lower_key == *lower_key) &&
               (!upper_key.has_value() || *existing.upper_key == *upper_key);
    };
    if (std::ranges::any_of(locks, is_same_range)) return true;

    const auto contains = [&](const std::vector<char>& key) {
        if (lower_key.has_value()) {
            const int cmp = compare_index_key(key.data(), lower_key->data(), column_types, column_lengths);
            if (cmp < 0 || (cmp == 0 && !lower_inclusive)) return false;
        }
        if (upper_key.has_value()) {
            const int cmp = compare_index_key(key.data(), upper_key->data(), column_types, column_lengths);
            if (cmp > 0 || (cmp == 0 && !upper_inclusive)) return false;
        }
        return true;
    };

    for (const IndexPredicateLock& existing : locks) {
        if (existing.txn_id == txn_id || !existing.exclusive_key) continue;
        if (contains(*existing.lower_key)) {
            throw TransactionAbortException(txn_id, AbortReason::DEADLOCK_PREVENTION);
        }
    }
    locks.push_back({txn_id, std::move(lower_key), lower_inclusive, std::move(upper_key), upper_inclusive, false,
                     column_types, column_lengths});
    txn->set_state(TransactionState::GROWING);
    return true;
}

bool LockManager::lock_exclusive_on_index_key(Transaction* txn,
                                              int index_fd,
                                              const std::vector<char>& key,
                                              const std::vector<ColType>& column_types,
                                              const std::vector<int>& column_lengths) {
    if (txn == nullptr) return true;
    if (column_types.empty() || column_types.size() != column_lengths.size()) {
        throw InternalError("Invalid index key lock metadata");
    }
    const size_t key_length = std::accumulate(column_lengths.begin(), column_lengths.end(), size_t{0});
    if (key.size() != key_length) throw InternalError("Invalid index key lock key length");

    std::unique_lock<std::mutex> guard(latch_);
    const TransactionState state = txn->get_state();
    if (state == TransactionState::SHRINKING) {
        throw TransactionAbortException(txn->get_transaction_id(), AbortReason::LOCK_ON_SHIRINKING);
    }
    if (state == TransactionState::COMMITTED || state == TransactionState::ABORTED) {
        throw TransactionAbortException(txn->get_transaction_id(), AbortReason::DEADLOCK_PREVENTION);
    }

    const txn_id_t txn_id = txn->get_transaction_id();
    auto& locks = index_predicate_locks_[index_fd];
    for (const IndexPredicateLock& existing : locks) {
        if (existing.txn_id == txn_id) continue;
        bool conflicts = false;
        if (existing.exclusive_key) {
            conflicts = compare_index_key(key.data(), existing.lower_key->data(), column_types, column_lengths) == 0;
        } else {
            bool within_range = true;
            if (existing.lower_key.has_value()) {
                const int cmp = compare_index_key(key.data(), existing.lower_key->data(), column_types, column_lengths);
                within_range = cmp > 0 || (cmp == 0 && existing.lower_inclusive);
            }
            if (within_range && existing.upper_key.has_value()) {
                const int cmp = compare_index_key(key.data(), existing.upper_key->data(), column_types, column_lengths);
                within_range = cmp < 0 || (cmp == 0 && existing.upper_inclusive);
            }
            conflicts = within_range;
        }
        if (conflicts) throw TransactionAbortException(txn_id, AbortReason::DEADLOCK_PREVENTION);
    }

    const auto duplicate = std::ranges::find_if(locks, [&](const IndexPredicateLock& existing) {
        return existing.txn_id == txn_id && existing.exclusive_key && *existing.lower_key == key;
    });
    if (duplicate == locks.end()) {
        locks.push_back({txn_id, key, true, key, true, true, column_types, column_lengths});
    }
    txn->set_state(TransactionState::GROWING);
    return true;
}

void LockManager::unlock_index_predicates(Transaction* txn) {
    if (txn == nullptr) return;
    std::unique_lock<std::mutex> guard(latch_);
    for (auto table_it = index_predicate_locks_.begin(); table_it != index_predicate_locks_.end();) {
        auto& locks = table_it->second;
        std::erase_if(locks, [&](const IndexPredicateLock& lock) { return lock.txn_id == txn->get_transaction_id(); });
        if (locks.empty()) {
            table_it = index_predicate_locks_.erase(table_it);
        } else {
            ++table_it;
        }
    }
}

/**
 * @description: 释放锁
 * @return {bool} 返回解锁是否成功
 * @param {Transaction*} txn 要释放锁的事务对象指针
 * @param {LockDataId} lock_data_id 要释放的锁ID
 */
bool LockManager::unlock(Transaction* txn, LockDataId lock_data_id) {
    if (txn == nullptr) return false;
    std::unique_lock<std::mutex> guard(latch_);
    auto table_it = lock_table_.find(lock_data_id);
    if (table_it == lock_table_.end()) return false;
    auto& requests = table_it->second.request_queue_;
    auto request = std::find_if(requests.begin(), requests.end(), [&](const LockRequest& r) {
        return r.txn_id_ == txn->get_transaction_id() && r.granted_;
    });
    if (request == requests.end()) return false;
    requests.erase(request);
    txn->lock_set().erase(lock_data_id);
    if (txn->get_state() != TransactionState::COMMITTED && txn->get_state() != TransactionState::ABORTED) {
        txn->set_state(TransactionState::SHRINKING);
    }
    if (requests.empty()) lock_table_.erase(table_it);
    return true;
}

bool LockManager::compatible(LockMode left, LockMode right) {
    using Mode = LockMode;
    switch (left) {
        case Mode::INTENTION_SHARED:
            return right != Mode::EXCLUSIVE;
        case Mode::INTENTION_EXCLUSIVE:
            return right == Mode::INTENTION_SHARED || right == Mode::INTENTION_EXCLUSIVE;
        case Mode::SHARED:
            return right == Mode::INTENTION_SHARED || right == Mode::SHARED;
        case Mode::EXCLUSIVE:
            return false;
        case Mode::S_IX:
            return right == Mode::INTENTION_SHARED;
    }
    return false;
}
