// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstddef>
#include <list>
#include <mutex>
#include <unordered_map>

#include "common/config.h"
#include "replacer/replacer.h"

/*
LRUReplacer实现了LRU替换策略
*/

/** @brief 调试工具：读取替换器内部状态以校验不变量。不属于 Lab1 评分内容，可删除。 */
class BpmInvariantChecker;

class LRUReplacer : public Replacer {
public:
    /**
     * @description: 创建一个新的LRUReplacer
     * @param {size_t} num_pages LRUReplacer最多需要存储的page数量
     */
    explicit LRUReplacer(size_t num_pages);

    ~LRUReplacer() override;

    bool victim(frame_id_t* frame_id) override;

    void pin(frame_id_t frame_id) override;

    void unpin(frame_id_t frame_id) override;

    size_t Size() override;

private:
    friend class BpmInvariantChecker;

    std::mutex latch_;               // 互斥锁
    std::list<frame_id_t> LRUlist_;  // 按加入的时间顺序存放unpinned pages的frame id，首部表示最近被访问
    std::unordered_map<frame_id_t, std::list<frame_id_t>::iterator> LRUhash_;  // frame_id_t -> unpinned pages的frame id
    // 最大容量（与缓冲池的容量相同）
    size_t max_size_;
};
