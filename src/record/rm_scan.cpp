// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "rm_scan.h"

#include "rm_file_handle.h"

/**
 * @brief 初始化file_handle和rid
 * @param file_handle
 */
RmScan::RmScan(const RmFileHandle* file_handle) : file_handle_(file_handle) {
    // 初始化file_handle和rid（指向第一个存放了记录的位置）
    // 从第一个数据页的第一个槽位开始向后寻找
    rid_ = {.page_no = RM_FIRST_RECORD_PAGE, .slot_no = -1};
    RmScan::next();
}

/**
 * @brief 找到文件中下一个存放了记录的位置
 */
void RmScan::next() {
    // 找到文件中下一个存放了记录的非空闲位置，用rid_来指向这个位置
    const int num_records_per_page = file_handle_->file_hdr_.num_records_per_page;
    while (rid_.page_no < file_handle_->file_hdr_.num_pages) {
        RmPageGuard page = file_handle_->fetch_page_guard(rid_.page_no);
        if (!page.valid()) {
            throw InternalError("failed to fetch record page: " + std::to_string(rid_.page_no));
        }

        // 在当前页中从当前位置之后找下一个被占用的槽位
        const int slot_no = Bitmap::next_bit(true, page->bitmap, num_records_per_page, rid_.slot_no);
        if (slot_no < num_records_per_page) {
            rid_.slot_no = slot_no;
            return;
        }

        // 当前页已经没有记录了，翻到下一页从头开始找
        rid_.page_no++;
        rid_.slot_no = -1;
    }

    // 所有数据页都扫描完了，rid_ 停在文件末尾
    rid_.slot_no = -1;
}

/**
 * @brief  判断是否到达文件末尾
 */
bool RmScan::is_end() const {
    // 修改返回值：扫描指针越过最后一个数据页即到达末尾
    return rid_.page_no >= file_handle_->file_hdr_.num_pages;
}

/**
 * @brief RmScan内部存放的rid
 */
Rid RmScan::rid() const { return rid_; }
