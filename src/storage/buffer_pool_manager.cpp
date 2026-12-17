// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "buffer_pool_manager.h"

#include <utility>

#include "storage/disk_manager.h"

/**
 * @description: 从free_list或replacer中得到可淘汰帧页的 *frame_id
 * @return {bool} true: 可替换帧查找成功 , false: 可替换帧查找失败
 * @param {frame_id_t*} frame_id 帧页id指针,返回成功找到的可替换帧id
 * @note 调用方必须持有 latch_，保证空闲链表与替换器状态的一致性。
 */
bool BufferPoolManager::find_victim_page(frame_id_t* frame_id) {
    // 1 使用BufferPoolManager::free_list_判断缓冲池是否已满需要淘汰页面
    // 1.1 未满获得frame
    // 1.2 已满使用lru_replacer中的方法选择淘汰页面
    if (!free_list_.empty()) {
        *frame_id = free_list_.front();
        free_list_.pop_front();
        return true;
    }
    return replacer_->victim(frame_id);
}

/**
 * @description: 更新页面数据, 如果为脏页则需写入磁盘，再更新为新页面，更新page元数据(data, is_dirty, page_id)和page
 * table
 * @param {Page*} page 写回页指针
 * @param {PageId} new_page_id 新的page_id
 * @param {frame_id_t} new_frame_id 新的帧frame_id
 * @note 调用方必须持有 latch_；旧页必须按旧身份写回，不能用新的 PageId 写旧脏页。
 */
void BufferPoolManager::update_page(Page* page, PageId new_page_id, frame_id_t new_frame_id) {
    // 1 如果是脏页，按旧身份写回磁盘，并且把dirty置为false
    if (page->is_dirty_) {
        disk_manager_->write_page(page->get_page_id().fd, page->get_page_id().page_no, page->get_data(), PAGE_SIZE);
        page->is_dirty_ = false;
    }
    // 2 更新page table：先移除旧映射，再登记新映射
    page_table_.erase(page->get_page_id());
    // 3 重置page的data，更新page id与pin/dirty状态
    page->reset_memory();
    page->pin_count_ = 0;
    page->is_dirty_ = false;
    page->id_ = new_page_id;
    page_table_[new_page_id] = new_frame_id;
}

/**
 * @description: 从buffer pool获取需要的页。
 *              如果页表中存在page_id（说明该page在缓冲池中），并且pin_count++。
 *              如果页表不存在page_id（说明该page在磁盘中），则找缓冲池victim
 * page，将其替换为磁盘中读取的page，pin_count置1。
 * @return {Page*} 若获得了需要的页则将其返回，否则返回nullptr
 * @param {PageId} page_id 需要获取的页的PageId
 */
Page* BufferPoolManager::fetch_page(PageId page_id) {
    //  0. lock latch：页表、空闲链表与帧内容都在同一把锁下维护，避免多线程下取到同一个帧。
    std::scoped_lock lock{latch_};
    //  1.     从page_table_中搜寻目标页
    //  1.1    若目标页有被page_table_记录，则将其所在frame固定(pin)，并返回目标页。
    //  1.2    否则，尝试调用find_victim_page获得一个可用的frame，若失败则返回nullptr
    //  2.     若获得的可用frame存储的为dirty page，则须调用updata_page将page写回到磁盘
    //  3.     调用disk_manager_的read_page读取目标页到frame
    //  4.     固定目标页，更新pin_count_
    //  5.     返回目标页
    auto iter = page_table_.find(page_id);
    if (iter != page_table_.end()) {
        frame_id_t frame_id = iter->second;
        Page* page = &pages_[frame_id];
        page->pin_count_++;
        replacer_->pin(frame_id);
        return page;
    }

    frame_id_t frame_id = INVALID_FRAME_ID;
    if (!find_victim_page(&frame_id)) {
        return nullptr;
    }
    Page* page = &pages_[frame_id];
    // 先按旧身份处理脏页并重置帧，再读入新页内容。
    update_page(page, page_id, frame_id);
    disk_manager_->read_page(page_id.fd, page_id.page_no, page->get_data(), PAGE_SIZE);
    page->pin_count_++;
    replacer_->pin(frame_id);
    return page;
}

/**
 * @description: 取消固定pin_count>0的在缓冲池中的page
 * @return {bool} 如果目标页的pin_count<=0则返回false，否则返回true
 * @param {PageId} page_id 目标page的page_id
 * @param {bool} is_dirty 若目标page应该被标记为dirty则为true，否则为false
 */
bool BufferPoolManager::unpin_page(PageId page_id, bool is_dirty) {
    // 0. lock latch
    std::scoped_lock lock{latch_};
    // 1. 尝试在page_table_中搜寻page_id对应的页P
    auto iter = page_table_.find(page_id);
    // 1.1 P在页表中不存在 return false
    if (iter == page_table_.end()) {
        return false;
    }
    // 1.2 P在页表中存在，获取其pin_count_
    frame_id_t frame_id = iter->second;
    Page* page = &pages_[frame_id];
    // 2.1 若pin_count_已经等于0，则返回false
    if (page->pin_count_ <= 0) {
        return false;
    }
    // 2.2 若pin_count_大于0，则pin_count_自减一
    page->pin_count_--;
    // 2.2.1 若自减后等于0，则调用replacer_的Unpin
    if (page->pin_count_ == 0) {
        replacer_->unpin(frame_id);
    }
    // 3 根据参数is_dirty，累计脏标记：脏标记只能被flush/淘汰清除，
    //   否则上层修改过页面后一次 unpin(false) 就会把脏标记抹掉，导致数据丢失。
    if (is_dirty) {
        page->is_dirty_ = true;
    }
    return true;
}

/**
 * @description: 将目标页写回磁盘，不考虑当前页面是否正在被使用
 * @return {bool} 成功则返回true，否则返回false(只有page_table_中没有目标页时)
 * @param {PageId} page_id 目标页的page_id，不能为INVALID_PAGE_ID
 */
bool BufferPoolManager::flush_page(PageId page_id) {
    // 0. lock latch
    std::scoped_lock lock{latch_};
    // 1. 查找页表,尝试获取目标页P
    auto iter = page_table_.find(page_id);
    // 1.1 目标页P没有被page_table_记录 ，返回false
    if (iter == page_table_.end()) {
        return false;
    }
    // 2. 无论P是否为脏都将其写回磁盘。
    Page* page = &pages_[iter->second];
    disk_manager_->write_page(page_id.fd, page_id.page_no, page->get_data(), PAGE_SIZE);
    // 3. 更新P的is_dirty_
    page->is_dirty_ = false;
    return true;
}

/**
 * @description: 创建一个新的page，即从磁盘中移动一个新建的空page到缓冲池某个位置。
 * @return {Page*} 返回新创建的page，若创建失败则返回nullptr
 * @param {PageId*} page_id 当成功创建一个新的page时存储其page_id
 */
Page* BufferPoolManager::new_page(PageId* page_id) {
    // 0. lock latch：分配页号与写盘必须原子完成，否则其它线程可能读到尚未落盘的页号。
    std::scoped_lock lock{latch_};
    // 1.   获得一个可用的frame，若无法获得则返回nullptr
    frame_id_t frame_id = INVALID_FRAME_ID;
    if (!find_victim_page(&frame_id)) {
        return nullptr;
    }
    Page* page = &pages_[frame_id];
    // 2.   处理被复用帧上的旧页：脏页按旧身份写回磁盘
    if (page->is_dirty_) {
        disk_manager_->write_page(page->get_page_id().fd, page->get_page_id().page_no, page->get_data(), PAGE_SIZE);
        page->is_dirty_ = false;
    }
    page_table_.erase(page->id_);
    // 3.   在fd对应的文件分配一个新的page_id
    page_id_t new_no = disk_manager_->allocate_page(page_id->fd);
    PageId new_pid{page_id->fd, new_no};
    // 4.   清空帧数据，设置新的PageId、初始pin/dirty状态并登记页表
    page->reset_memory();
    page->pin_count_ = 1;
    page->is_dirty_ = false;
    page->id_ = new_pid;
    page_table_[new_pid] = frame_id;
    // 5.   将新页的初始内容写回磁盘，保证磁盘文件覆盖新分配的页号，
    //      否则该页若始终未被置脏，之后读取它会因为文件长度不足而失败。
    disk_manager_->write_page(new_pid.fd, new_pid.page_no, page->get_data(), PAGE_SIZE);
    replacer_->pin(frame_id);
    // 6.   返回获得的page
    page_id->page_no = new_no;
    return page;
}

/**
 * @description: 从buffer_pool删除目标页
 * @return {bool} 如果目标页不存在于buffer_pool或者成功被删除则返回true，若其存在于buffer_pool但无法删除则返回false
 * @param {PageId} page_id 目标页
 */
bool BufferPoolManager::delete_page(PageId page_id) {
    // 0. lock latch
    std::scoped_lock lock{latch_};
    // 1.   在page_table_中查找目标页，若不存在返回true
    auto iter = page_table_.find(page_id);
    if (iter == page_table_.end()) {
        return true;
    }
    // 2.   若目标页的pin_count不为0，则返回false
    frame_id_t frame_id = iter->second;
    Page* page = &pages_[frame_id];
    if (page->pin_count_ != 0) {
        return false;
    }
    // 3.   将目标页数据写回磁盘，从页表中删除目标页，重置其元数据，将其加入free_list_，返回true
    disk_manager_->write_page(page_id.fd, page_id.page_no, page->get_data(), PAGE_SIZE);
    page->is_dirty_ = false;
    page_table_.erase(iter);
    // 该帧回到空闲链表，必须同时从替换器的可淘汰集合中移除，否则同一帧会被重复分配。
    replacer_->pin(frame_id);
    page->reset_memory();
    page->pin_count_ = 0;
    page->id_ = PageId{};
    page->is_dirty_ = false;
    free_list_.push_back(frame_id);
    return true;
}

/**
 * @description: 将buffer_pool中的所有页写回到磁盘
 * @param {int} fd 文件句柄
 */
void BufferPoolManager::flush_all_pages(int fd) {
    // 0. lock latch：遍历页表与写盘在同一把锁下完成。
    std::scoped_lock lock{latch_};
    for (const auto& [page_id, frame_id] : page_table_) {
        if (page_id.fd != fd) {
            continue;
        }
        // 不能调用会再次加锁的 flush_page()，latch_ 不可重入。
        Page* page = &pages_[frame_id];
        disk_manager_->write_page(page_id.fd, page_id.page_no, page->get_data(), PAGE_SIZE);
        page->is_dirty_ = false;
    }
}
