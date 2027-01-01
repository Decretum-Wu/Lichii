// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <limits>

#include "common/alignment.h"
#include "core/file_sys/fssystem/fs_i_storage.h"
#include "core/file_sys/fssystem/fssystem_alignment_matching_storage_impl.h"

namespace FileSys {

inline IStorage::ReadPastEnd DescribeAlignmentReadPastEnd(VirtualFile base_storage, size_t offset,
                                                          size_t length, size_t size,
                                                          size_t data_align) {
    IStorage::ReadPastEnd plan;
    if (length == 0 || data_align == 0) {
        return plan;
    }
    plan.chunkable = base_storage->DescribeReadPastEnd(0, 1).chunkable;
    const size_t aligned_size = Common::AlignDown(size, data_align);
    const size_t rem = offset % data_align;
    const size_t diff = rem == 0 ? 0 : data_align - rem;
    const size_t core_size =
        length <= diff ? 0 : Common::AlignDown(length - diff, data_align);
    const auto mark_core_failure = [&](size_t core_offset) {
        if (core_size != 0 &&
            base_storage->DescribeReadPastEnd(core_offset, core_size).zero_all_on_failure) {
            plan.core_failure_zeroes = true;
            plan.core_failure_begin = diff;
            plan.core_failure_end = diff + core_size;
        }
    };
    if (offset <= aligned_size && length <= aligned_size - offset) {
        if (offset <= std::numeric_limits<size_t>::max() - diff) {
            mark_core_failure(offset + diff);
        }
        return plan;
    }
    if (core_size > 0) {
        if (offset > std::numeric_limits<size_t>::max() - diff) {
            plan.action = IStorage::ReadPastEnd::Action::ZeroRange;
            plan.zero_begin = diff;
            plan.zero_end = diff + core_size;
            plan.count = 0;
            return plan;
        }
        const size_t core_offset = offset + diff;
        if (core_offset > size || core_size > size - core_offset) {
            plan.action = IStorage::ReadPastEnd::Action::ZeroRange;
            plan.zero_begin = diff;
            plan.zero_end = diff + core_size;
            plan.count = 0;
            return plan;
        }
        plan.action = IStorage::ReadPastEnd::Action::ReadThenStop;
        plan.read_size = aligned_size - offset;
        plan.count = 0;
        mark_core_failure(core_offset);
        return plan;
    }
    if (offset < aligned_size) {
        plan.action = IStorage::ReadPastEnd::Action::ReadThenStop;
        plan.read_size = aligned_size - offset;
        plan.count = 0;
        return plan;
    }
    plan.action = IStorage::ReadPastEnd::Action::NoWrite;
    plan.count = 0;
    return plan;
}

template <size_t DataAlign_, size_t BufferAlign_>
class AlignmentMatchingStorage : public IStorage {
    LICHII_NON_COPYABLE(AlignmentMatchingStorage);
    LICHII_NON_MOVEABLE(AlignmentMatchingStorage);

public:
    static constexpr size_t DataAlign = DataAlign_;
    static constexpr size_t BufferAlign = BufferAlign_;

    static constexpr size_t DataAlignMax = 0x200;
    static_assert(DataAlign <= DataAlignMax);
    static_assert(Common::IsPowerOfTwo(DataAlign));
    static_assert(Common::IsPowerOfTwo(BufferAlign));

private:
    VirtualFile m_base_storage;
    s64 m_base_storage_size;

public:
    explicit AlignmentMatchingStorage(VirtualFile bs) : m_base_storage(std::move(bs)) {}

    virtual size_t Read(u8* buffer, size_t size, size_t offset) const override {
        // Allocate a work buffer on stack.
        alignas(DataAlignMax) std::array<char, DataAlign> work_buf;

        // Succeed if zero size.
        if (size == 0) {
            return size;
        }

        // Validate arguments.
        ASSERT(buffer != nullptr);

        s64 bs_size = this->GetSize();
        ASSERT(R_SUCCEEDED(IStorage::CheckAccessRange(offset, size, bs_size)));

        return AlignmentMatchingStorageImpl::Read(m_base_storage, work_buf.data(), work_buf.size(),
                                                  DataAlign, BufferAlign, offset, buffer, size);
    }

    virtual size_t Write(const u8* buffer, size_t size, size_t offset) override {
        // Allocate a work buffer on stack.
        alignas(DataAlignMax) std::array<char, DataAlign> work_buf;

        // Succeed if zero size.
        if (size == 0) {
            return size;
        }

        // Validate arguments.
        ASSERT(buffer != nullptr);

        s64 bs_size = this->GetSize();
        ASSERT(R_SUCCEEDED(IStorage::CheckAccessRange(offset, size, bs_size)));

        return AlignmentMatchingStorageImpl::Write(m_base_storage, work_buf.data(), work_buf.size(),
                                                   DataAlign, BufferAlign, offset, buffer, size);
    }

    virtual size_t GetSize() const override {
        return m_base_storage->GetSize();
    }

    virtual ReadPastEnd DescribeReadPastEnd(size_t offset, size_t length) const override {
        if constexpr (BufferAlign == 1) {
            return DescribeAlignmentReadPastEnd(m_base_storage, offset, length, GetSize(), DataAlign);
        }
        return {};
    }

    virtual size_t GetHeldSizeInRange(size_t offset, size_t length) const override {
        return m_base_storage->GetHeldSizeInRange(offset, length);
    }
};

template <size_t BufferAlign_>
class AlignmentMatchingStoragePooledBuffer : public IStorage {
    LICHII_NON_COPYABLE(AlignmentMatchingStoragePooledBuffer);
    LICHII_NON_MOVEABLE(AlignmentMatchingStoragePooledBuffer);

public:
    static constexpr size_t BufferAlign = BufferAlign_;

    static_assert(Common::IsPowerOfTwo(BufferAlign));

private:
    VirtualFile m_base_storage;
    s64 m_base_storage_size;
    size_t m_data_align;
    mutable std::vector<char> work_buffer;

public:
    explicit AlignmentMatchingStoragePooledBuffer(VirtualFile bs, size_t da)
        : m_base_storage(std::move(bs)), m_data_align(da), work_buffer(da) {
        ASSERT(Common::IsPowerOfTwo(da));
    }

    virtual size_t Read(u8* buffer, size_t size, size_t offset) const override {
        // Succeed if zero size.
        if (size == 0) {
            return size;
        }

        // Validate arguments.
        ASSERT(buffer != nullptr);
        s64 bs_size = this->GetSize();
        ASSERT(R_SUCCEEDED(IStorage::CheckAccessRange(offset, size, bs_size)));
        return AlignmentMatchingStorageImpl::Read(m_base_storage, work_buffer.data(),
                                                  work_buffer.size(), m_data_align,
                                                  BufferAlign, offset, buffer, size);
    }

    virtual size_t Write(const u8* buffer, size_t size, size_t offset) override {
        // Succeed if zero size.
        if (size == 0) {
            return size;
        }

        // Validate arguments.
        ASSERT(buffer != nullptr);
        s64 bs_size = this->GetSize();
        ASSERT(R_SUCCEEDED(IStorage::CheckAccessRange(offset, size, bs_size)));
        return AlignmentMatchingStorageImpl::Write(m_base_storage, work_buffer.data(),
                                                   work_buffer.size(), m_data_align,
                                                   BufferAlign, offset, buffer, size);
    }

    virtual size_t GetSize() const override {
        return m_base_storage->GetSize();
    }

    virtual ReadPastEnd DescribeReadPastEnd(size_t offset, size_t length) const override {
        if constexpr (BufferAlign == 1) {
            return DescribeAlignmentReadPastEnd(m_base_storage, offset, length, GetSize(), m_data_align);
        }
        return {};
    }

    virtual size_t GetHeldSizeInRange(size_t offset, size_t length) const override {
        return m_base_storage->GetHeldSizeInRange(offset, length);
    }
};

} // namespace FileSys
