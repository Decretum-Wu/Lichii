// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/alignment.h"
#include "core/file_sys/fssystem/fssystem_integrity_verification_storage.h"

namespace FileSys {

constexpr inline u32 ILog2(u32 val) {
    ASSERT(val > 0);
    return static_cast<u32>((sizeof(u32) * 8) - 1 - std::countl_zero<u32>(val));
}

void IntegrityVerificationStorage::Initialize(VirtualFile hs, VirtualFile ds, s64 verif_block_size,
                                              s64 upper_layer_verif_block_size, bool is_real_data) {
    // Validate preconditions.
    ASSERT(verif_block_size >= HashSize);

    // Set storages.
    m_hash_storage = hs;
    m_data_storage = ds;

    // Set verification block sizes.
    m_verification_block_size = verif_block_size;
    m_verification_block_order = ILog2(static_cast<u32>(verif_block_size));
    ASSERT(m_verification_block_size == 1ll << m_verification_block_order);

    // Set upper layer block sizes.
    upper_layer_verif_block_size = (std::max)(upper_layer_verif_block_size, HashSize);
    m_upper_layer_verification_block_size = upper_layer_verif_block_size;
    m_upper_layer_verification_block_order = ILog2(static_cast<u32>(upper_layer_verif_block_size));
    ASSERT(m_upper_layer_verification_block_size == 1ll << m_upper_layer_verification_block_order);

    // Validate sizes.
    {
        s64 hash_size = m_hash_storage->GetSize();
        s64 data_size = m_data_storage->GetSize();
        ASSERT(((hash_size / HashSize) * m_verification_block_size) >= data_size);
    }

    // Set data.
    m_is_real_data = is_real_data;
}

void IntegrityVerificationStorage::Finalize() {
    m_hash_storage = VirtualFile();
    m_data_storage = VirtualFile();
}

size_t IntegrityVerificationStorage::Read(u8* buffer, size_t size, size_t offset) const {
    // Succeed if zero size.
    if (size == 0) {
        return size;
    }

    // Validate arguments.
    ASSERT(buffer != nullptr);

    // Validate the offset.
    const size_t data_size = m_data_storage->GetSize();
    if (offset > data_size) {
        return 0;
    }

    // Validate the access range.
    if (R_FAILED(IStorage::CheckAccessRange(
            offset, size, Common::AlignUp(data_size, static_cast<size_t>(m_verification_block_size))))) {
        return 0;
    }

    // Determine the read extents.
    size_t read_size = size;
    if (offset + read_size > data_size) {
        // Zero the requested bytes past the end of the data.
        const size_t padding_offset = data_size - offset;
        std::memset(buffer + padding_offset, 0, size - padding_offset);

        // Set the new in-bounds size.
        read_size = static_cast<size_t>(data_size - offset);
    }

    // Perform the read.
    return m_data_storage->Read(buffer, read_size, offset);
}

size_t IntegrityVerificationStorage::GetSize() const {
    return m_data_storage->GetSize();
}

IStorage::ReadPastEnd IntegrityVerificationStorage::DescribeReadPastEnd(size_t offset,
                                                                         size_t length) const {
    ReadPastEnd plan;
    if (length == 0) {
        return plan;
    }
    if (!m_data_storage->DescribeReadPastEnd(0, 1).chunkable) {
        plan.chunkable = false;
        return plan;
    }
    const size_t data_size = GetSize();
    const size_t block_size = static_cast<size_t>(GetBlockSize());
    if (offset > data_size || block_size == 0) {
        plan.action = ReadPastEnd::Action::NoWrite;
        plan.count = 0;
        return plan;
    }
    const size_t aligned_size = Common::AlignUp(data_size, block_size);
    if (offset > aligned_size || length > aligned_size - offset) {
        plan.action = ReadPastEnd::Action::NoWrite;
        plan.count = 0;
        return plan;
    }
    const size_t read_size = length > data_size - offset ? data_size - offset : length;
    if (read_size == 0) {
        plan.action = ReadPastEnd::Action::ZeroRange;
        plan.zero_begin = 0;
        plan.zero_end = length;
        plan.count = 0;
        return plan;
    }
    ReadPastEnd child = m_data_storage->DescribeReadPastEnd(offset, read_size);
    if (length == read_size) {
        return child;
    }
    if (!child.chunkable || child.action != ReadPastEnd::Action::Prefix) {
        plan.chunkable = false;
        return plan;
    }
    plan = child;
    plan.action = ReadPastEnd::Action::ReadAndZero;
    plan.read_size = read_size;
    plan.zero_end = length;
    plan.count = 0;
    return plan;
}

} // namespace FileSys
