// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "rm_file_handle.h"

#include <cstring>
#include <string>

#include "common/context.h"
#include "transaction/concurrency/lock_manager.h"
#include "transaction/transaction.h"

namespace {

/**
 * @brief 解除固定守卫：作用域结束时把页面还回缓冲池。
 *
 * 读操作不会弄脏页面，写操作用 set_dirty(true) 标记脏页。
 * 用守卫兜底，保证异常路径下也能正确 unpin，否则缓冲池的 pin 会泄漏。
 */
class PinReleaser {
public:
    PinReleaser(BufferPoolManager* buffer_pool_manager, const PageId& page_id)
        : buffer_pool_manager_(buffer_pool_manager), page_id_(page_id) {}

    ~PinReleaser() {
        if (buffer_pool_manager_ != nullptr) {
            buffer_pool_manager_->unpin_page(page_id_, dirty_);
        }
    }

    void set_dirty(bool dirty) noexcept { dirty_ = dirty; }

private:
    BufferPoolManager* buffer_pool_manager_;
    PageId page_id_;
    bool dirty_ = false;
};

void lock_record(Context* context, int fd, const Rid& rid, bool exclusive) {
    if (context == nullptr || context->transaction() == nullptr || context->lock_manager() == nullptr) return;
    LockManager* manager = context->lock_manager();
    Transaction* txn = context->transaction();
    if (exclusive) {
        manager->lock_IX_on_table(txn, fd);
        manager->lock_exclusive_on_record(txn, rid, fd);
    } else {
        manager->lock_IS_on_table(txn, fd);
        manager->lock_shared_on_record(txn, rid, fd);
    }
}

void lock_table_write(Context* context, int fd) {
    if (context != nullptr && context->transaction() != nullptr && context->lock_manager() != nullptr) {
        context->lock_manager()->lock_IX_on_table(context->transaction(), fd);
    }
}

}  // namespace

/**
 * @description: 获取当前表中记录号为rid的记录
 * @param {Rid&} rid 记录号，指定记录的位置
 * @param {Context*} context
 * @return {unique_ptr<RmRecord>} rid对应的记录对象指针
 */
std::unique_ptr<RmRecord> RmFileHandle::get_record(const Rid& rid, Context* context) const {
    lock_record(context, fd_, rid, false);
    // 1. 获取指定记录所在的page handle（页面在函数返回前保持固定）
    RmPageHandle page_handle = fetch_page_handle(rid.page_no);
    PinReleaser releaser(buffer_pool_manager_, page_handle.page->get_page_id());

    // 2. 槽位必须已经被占用，否则记录不存在
    if (rid.slot_no < 0 || rid.slot_no >= file_hdr_.num_records_per_page) {
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }
    if (!Bitmap::is_set(page_handle.bitmap, rid.slot_no)) {
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }

    // 3. 把槽位中的数据复制出来，返回给调用方的是独立的一份副本，
    //    页面随后被解除固定，调用方不再持有页面的引用。
    return std::make_unique<RmRecord>(file_hdr_.record_size, page_handle.get_slot(rid.slot_no));
}

/**
 * @description: 在当前表中插入一条记录，不指定插入位置
 * @param {const char*} buf 要插入的记录数据，只读取 record_size 字节
 * @param {Context*} context
 * @return {Rid} 插入的记录的记录号（位置）
 */
Rid RmFileHandle::insert_record(const char* buf, Context* context) {
    lock_table_write(context, fd_);
    // 1. 获取当前未满的page handle
    RmPageHandle page_handle = create_page_handle();
    PinReleaser releaser(buffer_pool_manager_, page_handle.page->get_page_id());

    // 2. 在page handle中找到空闲slot位置
    const int slot_no = Bitmap::first_bit(false, page_handle.bitmap, file_hdr_.num_records_per_page);
    if (slot_no >= file_hdr_.num_records_per_page) {
        throw InternalError("record page has no free slot: " +
                            std::to_string(page_handle.page->get_page_id().page_no));
    }

    // 3. 将buf复制到空闲slot位置
    std::memcpy(page_handle.get_slot(slot_no), buf, file_hdr_.record_size);

    // 4. 更新page_handle.page_hdr中的数据结构
    Bitmap::set(page_handle.bitmap, slot_no);
    page_handle.page_hdr->num_records++;
    releaser.set_dirty(true);

    // 注意考虑插入一条记录后页面已满的情况，需要更新file_hdr_.first_free_page_no。
    // 空闲页链表中存放的正好是未满的页面，因此页面变满时要从链表中摘除；
    // 这里填的页面来自链表头，所以直接摘链表头即可。
    if (page_handle.page_hdr->num_records == file_hdr_.num_records_per_page) {
        file_hdr_.first_free_page_no = page_handle.page_hdr->next_free_page_no;
        page_handle.page_hdr->next_free_page_no = RM_NO_PAGE;
    }

    const Rid rid{.page_no = page_handle.page->get_page_id().page_no, .slot_no = slot_no};
    try {
        lock_record(context, fd_, rid, true);
    } catch (...) {
        // 该 RID 的锁申请失败时撤销刚完成的物理插入，避免留下未登记的记录。
        delete_record(rid, nullptr);
        throw;
    }
    return rid;
}

/**
 * @description: 在当前表中的指定位置插入一条记录
 * @param {Rid&} rid 要插入记录的位置
 * @param {const char*} buf 要插入的记录数据，只读取 record_size 字节
 */
void RmFileHandle::insert_record(const Rid& rid, const char* buf) {
    // 后续恢复/回滚实验使用的扩展接口，不属于 Lab1 评分任务。
    RmPageHandle page_handle = fetch_page_handle(rid.page_no);
    PinReleaser releaser(buffer_pool_manager_, page_handle.page->get_page_id());

    if (rid.slot_no < 0 || rid.slot_no >= file_hdr_.num_records_per_page) {
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }
    std::memcpy(page_handle.get_slot(rid.slot_no), buf, file_hdr_.record_size);
    if (!Bitmap::is_set(page_handle.bitmap, rid.slot_no)) {
        Bitmap::set(page_handle.bitmap, rid.slot_no);
        page_handle.page_hdr->num_records++;
    }
    releaser.set_dirty(true);

    // 恢复出来的记录可能让这个页面变满，把它从空闲页链表中摘除，
    // 保证“链表中只有未满页面且不重复”这一不变量。
    sync_page_in_free_list(page_handle.page->get_page_id().page_no,
                           page_handle.page_hdr->num_records == file_hdr_.num_records_per_page);
}

/**
 * @description: 删除记录文件中记录号为rid的记录
 * @param {Rid&} rid 要删除的记录的记录号（位置）
 * @param {Context*} context
 */
void RmFileHandle::delete_record(const Rid& rid, Context* context) {
    lock_record(context, fd_, rid, true);
    // 1. 获取指定记录所在的page handle
    RmPageHandle page_handle = fetch_page_handle(rid.page_no);
    PinReleaser releaser(buffer_pool_manager_, page_handle.page->get_page_id());

    if (rid.slot_no < 0 || rid.slot_no >= file_hdr_.num_records_per_page) {
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }
    if (!Bitmap::is_set(page_handle.bitmap, rid.slot_no)) {
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }

    // 2. 更新page_handle.page_hdr中的数据结构
    //    先记录删除前页面是否已满：只有“由满变为未满”的页面才需要重新进入空闲页链表，
    //    否则同一个页面会在链表里出现两次。
    const bool was_full = page_handle.page_hdr->num_records == file_hdr_.num_records_per_page;
    Bitmap::reset(page_handle.bitmap, rid.slot_no);
    page_handle.page_hdr->num_records--;
    releaser.set_dirty(true);

    // 注意考虑删除一条记录后页面未满的情况，需要调用release_page_handle()
    if (was_full) {
        release_page_handle(page_handle);
    }
}

/**
 * @description: 更新记录文件中记录号为rid的记录
 * @param {Rid&} rid 要更新的记录的记录号（位置）
 * @param {const char*} buf 新记录的数据，只读取 record_size 字节
 * @param {Context*} context
 */
void RmFileHandle::update_record(const Rid& rid, const char* buf, Context* context) {
    lock_record(context, fd_, rid, true);
    // 1. 获取指定记录所在的page handle
    RmPageHandle page_handle = fetch_page_handle(rid.page_no);
    PinReleaser releaser(buffer_pool_manager_, page_handle.page->get_page_id());

    if (rid.slot_no < 0 || rid.slot_no >= file_hdr_.num_records_per_page) {
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }
    if (!Bitmap::is_set(page_handle.bitmap, rid.slot_no)) {
        throw RecordNotFoundError(rid.page_no, rid.slot_no);
    }

    // 2. 更新记录：直接覆盖槽位中的数据，记录长度固定，槽位位置不变
    std::memcpy(page_handle.get_slot(rid.slot_no), buf, file_hdr_.record_size);
    releaser.set_dirty(true);
}

/**
 * 以下函数为辅助函数，仅提供参考，可以选择完成如下函数，也可以删除如下函数，在单元测试中不涉及如下函数接口的直接调用
 */
/**
 * @description: 获取指定页面的页面句柄
 * @param {int} page_no 页面号
 * @return {RmPageHandle} 指定页面的句柄
 */
RmPageHandle RmFileHandle::fetch_page_handle(int page_no) const {
    // 数据页的合法范围是 [RM_FIRST_RECORD_PAGE, num_pages)，
    // 越界的页号说明调用方拿到了一个不存在的页面。
    if (page_no < RM_FIRST_RECORD_PAGE || page_no >= file_hdr_.num_pages) {
        throw PageNotExistError("record file (fd=" + std::to_string(fd_) + ")", page_no);
    }

    // 使用缓冲池获取指定页面，并生成page_handle返回给上层
    Page* page = buffer_pool_manager_->fetch_page(PageId{.fd = fd_, .page_no = page_no});
    if (page == nullptr) {
        throw InternalError("failed to fetch record page: " + std::to_string(page_no));
    }
    return RmPageHandle(&file_hdr_, page);
}

/**
 * @description: 创建一个新的page handle
 * @return {RmPageHandle} 新的PageHandle
 */
RmPageHandle RmFileHandle::create_new_page_handle() {
    // 1.使用缓冲池来创建一个新page（缓冲池返回的页面已经是固定状态）
    PageId page_id{.fd = fd_, .page_no = INVALID_PAGE_ID};
    Page* page = buffer_pool_manager_->new_page(&page_id);
    if (page == nullptr) {
        throw InternalError("failed to create new record page");
    }
    RmPageHandle page_handle(&file_hdr_, page);

    // 2.更新page handle中的相关信息：页头与 bitmap
    page_handle.page_hdr->next_free_page_no = RM_NO_PAGE;
    page_handle.page_hdr->num_records = 0;
    Bitmap::init(page_handle.bitmap, file_hdr_.bitmap_size);

    // 3.更新file_hdr_：文件多分配了一个数据页
    file_hdr_.num_pages++;

    // 新建页面一定是空的（未满），因此要挂到空闲页链表头部
    release_page_handle(page_handle);

    // 页头与 bitmap 已经被改写，必须标记为脏页，否则页面被淘汰时不会写回磁盘
    BufferPoolManager::mark_dirty(page);
    return page_handle;
}

/**
 * @brief 创建或获取一个空闲的page handle
 *
 * @return RmPageHandle 返回生成的空闲page handle
 * @note pin the page, remember to unpin it outside!
 */
RmPageHandle RmFileHandle::create_page_handle() {
    // 1. 判断file_hdr_中是否还有空闲页
    //     1.1 没有空闲页：使用缓冲池来创建一个新page；可直接调用create_new_page_handle()
    if (file_hdr_.first_free_page_no == RM_NO_PAGE) {
        return create_new_page_handle();
    }

    //     1.2 有空闲页：直接获取空闲页链表头的第一个未满页
    //         链表里的页面都是未满的，填满之后才会被摘除，因此这里拿到的页面一定有空闲槽位
    return fetch_page_handle(file_hdr_.first_free_page_no);
}

/**
 * @description: 当一个页面从没有空闲空间的状态变为有空闲空间状态时，更新文件头和页头中空闲页面相关的元数据
 */
void RmFileHandle::release_page_handle(RmPageHandle& page_handle) {
    // 当page从已满变成未满，考虑如何更新：
    // 1. page_handle.page_hdr->next_free_page_no
    // 2. file_hdr_.first_free_page_no
    const int page_no = page_handle.page->get_page_id().page_no;
    page_handle.page_hdr->next_free_page_no = file_hdr_.first_free_page_no;
    file_hdr_.first_free_page_no = page_no;
}

/**
 * @brief 同步指定页面的空闲页链表成员关系
 *
 * 空闲页链表里保存的正好是未满的数据页：页面变满时必须摘出链表，
 * 页面重新可用时必须挂进链表。链表中的页面不一定是链表头，
 * 因此这里沿链表查找，而不是直接操作链表头。
 */
void RmFileHandle::sync_page_in_free_list(int page_no, bool page_is_full) {
    int prev_page_no = RM_NO_PAGE;
    int cur_page_no = file_hdr_.first_free_page_no;

    // 沿链表查找目标页面
    while (cur_page_no != RM_NO_PAGE) {
        RmPageGuard cur = fetch_page_guard(cur_page_no);
        if (!cur.valid()) {
            throw InternalError("failed to fetch record page: " + std::to_string(cur_page_no));
        }
        const int next_page_no = cur->page_hdr->next_free_page_no;

        if (cur_page_no == page_no) {
            // 页面已经在链表中
            if (!page_is_full) {
                // 未满的页面本来就该留在链表里
                return;
            }
            // 已满的页面必须从链表中摘除
            if (prev_page_no == RM_NO_PAGE) {
                file_hdr_.first_free_page_no = next_page_no;
            } else {
                RmPageGuard prev = fetch_page_guard(prev_page_no);
                if (!prev.valid()) {
                    throw InternalError("failed to fetch record page: " + std::to_string(prev_page_no));
                }
                prev->page_hdr->next_free_page_no = next_page_no;
                prev.mark_dirty();
            }
            cur->page_hdr->next_free_page_no = RM_NO_PAGE;
            cur.mark_dirty();
            return;
        }

        prev_page_no = cur_page_no;
        cur_page_no = next_page_no;
    }

    // 页面不在链表中
    if (page_is_full) {
        // 已满的页面本来就不该在链表里
        return;
    }
    // 未满的页面挂到链表头
    RmPageGuard page = fetch_page_guard(page_no);
    if (!page.valid()) {
        throw InternalError("failed to fetch record page: " + std::to_string(page_no));
    }
    page->page_hdr->next_free_page_no = file_hdr_.first_free_page_no;
    file_hdr_.first_free_page_no = page_no;
    page.mark_dirty();
}
