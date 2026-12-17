// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <vector>

#include "common/context.h"
#include "index/b_plus_tree.h"
#include "system/sm_meta.h"
#include "transaction/concurrency/lock_manager.h"
#include "transaction/transaction.h"

inline std::vector<ColType> index_column_types(const IndexMeta& index) {
    std::vector<ColType> types;
    types.reserve(index.cols.size());
    for (const ColMeta& column : index.cols) types.push_back(column.type);
    return types;
}

inline std::vector<int> index_column_lengths(const IndexMeta& index) {
    std::vector<int> lengths;
    lengths.reserve(index.cols.size());
    for (const ColMeta& column : index.cols) lengths.push_back(column.len);
    return lengths;
}

inline void lock_index_key_exclusive(Context* context,
                                     BPlusTree* tree,
                                     const IndexMeta& index,
                                     const std::vector<char>& key) {
    if (context == nullptr || context->transaction() == nullptr || context->lock_manager() == nullptr) return;
    context->lock_manager()->lock_exclusive_on_index_key(context->transaction(), tree->file_descriptor(), key,
                                                         index_column_types(index), index_column_lengths(index));
}
