// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <thread>

#include "common/nx2_activity.h"
#include "common/scratch_buffer.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/crypto/ncz_decompressor.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/fssystem/fs_i_storage.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_storage.h"
#include "core/hle/service/filesystem/fsp/fs_read_trace.h"

namespace Service::FileSystem {

IStorage::IStorage(Core::System& system_, FileSys::VirtualFile backend_)
    : ServiceFramework{system_, "IStorage"}, backend(std::move(backend_)) {
    throttle = ReadThrottle::For(Settings::CurrentProgramIsSwitch2(),
                                 FileSys::GetBaseTitleID(system.GetApplicationProcessProgramID()));
    static const FunctionInfo functions[] = {
        {0, D<&IStorage::Read>, "Read"},
        {1, nullptr, "Write"},
        {2, nullptr, "Flush"},
        {3, nullptr, "SetSize"},
        {4, D<&IStorage::GetSize>, "GetSize"},
        {5, nullptr, "OperateRange"},
    };
    RegisterHandlers(functions);
}

Result IStorage::Read(GuestOutBuffer out_bytes, s64 offset, s64 length) {
    LOG_DEBUG(Service_FS, "called, offset={:#x}, length={}", offset, length);

    R_UNLESS(length >= 0, FileSys::ResultInvalidSize);
    R_UNLESS(offset >= 0, FileSys::ResultInvalidOffset);
    R_UNLESS(static_cast<u64>(length) <= out_bytes.size(), FileSys::ResultInvalidSize);

    if (throttle.bytes_per_second > 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now < next_read_tick) {
            std::this_thread::sleep_for(next_read_tick - now);
        }
        next_read_tick = std::chrono::steady_clock::now() +
                         throttle.Delay(std::min(length, static_cast<s64>(out_bytes.size())));
    }

    // Read the data from the Storage backend.
    const ReadTraceScope trace{ReadTraceSource::Storage, length};
    constexpr size_t ChunkSize = 1 << 20;
    const size_t total = static_cast<size_t>(length);
    const size_t start = static_cast<size_t>(offset);

    const auto past_end = backend->DescribeReadPastEnd(start, total);

    const Core::Crypto::NczCacheErrorScope cache_error;
    const u64 delivered = [&]() -> u64 {
        if (!past_end.chunkable) {
            Common::ScratchBuffer<u8> buffer;
            buffer.resize_destructive(out_bytes.size());
            if (out_bytes.size() != 0) {
                out_bytes.Read(0, std::span<u8>{buffer.data(), out_bytes.size()});
            }
            const u64 read = backend->Read(buffer.data(), total, start);
            if (out_bytes.size() != 0) {
                out_bytes.Write(0, std::span<const u8>{buffer.data(), out_bytes.size()});
            }
            return read;
        }

        const auto zero_range = [&](size_t begin, size_t end) {
            const std::array<u8, 4096> zeros{};
            for (size_t at = begin; at < end;) {
                const size_t count = std::min(end - at, zeros.size());
                out_bytes.Write(at, std::span<const u8>{zeros.data(), count});
                at += count;
            }
        };
        const auto read_prefix = [&](size_t size) -> u64 {
            Common::ScratchBuffer<u8> chunk;
            chunk.resize_destructive(std::min(size, ChunkSize));
            std::array<u8, 0x200> saved_head{};
            const size_t head_size =
                past_end.core_failure_zeroes
                    ? std::min(past_end.core_failure_begin, saved_head.size())
                    : 0;
            if (head_size != 0) {
                out_bytes.Read(0, std::span<u8>{saved_head.data(), head_size});
            }
            const auto core_failure = [&]() -> u64 {
                zero_range(past_end.core_failure_begin, past_end.core_failure_end);
                if (head_size != 0) {
                    out_bytes.Write(0, std::span<const u8>{saved_head.data(), head_size});
                }
                return 0;
            };
            u64 done = 0;
            while (done < size) {
                const size_t want = std::min(size - static_cast<size_t>(done), ChunkSize);
                if (past_end.core_failure_zeroes && done < past_end.core_failure_end &&
                    past_end.core_failure_end < done + want) {
                    const size_t core_len = past_end.core_failure_end - done;
                    const size_t tail_len = want - core_len;
                    out_bytes.Read(static_cast<size_t>(done), std::span<u8>{chunk.data(), want});
                    const size_t got_core = backend->Read(chunk.data(), core_len,
                                                          start + static_cast<size_t>(done));
                    if (got_core < core_len) {
                        return core_failure();
                    }
                    const size_t got_tail = backend->Read(chunk.data() + core_len, tail_len,
                                                          start + past_end.core_failure_end);
                    out_bytes.Write(static_cast<size_t>(done),
                                    std::span<const u8>{chunk.data(), want});
                    if (got_tail < tail_len) {
                        return 0;
                    }
                    done += want;
                    continue;
                }
                out_bytes.Read(static_cast<size_t>(done), std::span<u8>{chunk.data(), want});
                const size_t got =
                    backend->Read(chunk.data(), want, start + static_cast<size_t>(done));
                if (got < want && past_end.zero_all_on_failure) {
                    zero_range(
                        0, past_end.failure_zero_end != 0 ? past_end.failure_zero_end : total);
                    return 0;
                }
                if (got < want && past_end.core_failure_zeroes &&
                    done < past_end.core_failure_end) {
                    return core_failure();
                }
                out_bytes.Write(static_cast<size_t>(done), std::span<const u8>{chunk.data(), want});
                if (got < want) {
                    if (past_end.core_failure_zeroes && done >= past_end.core_failure_end) {
                        return 0;
                    }
                    if (past_end.zero_count_on_empty_read && got == 0) {
                        return 0;
                    }
                    done += got;
                    break;
                }
                done += got;
            }
            return done;
        };

        switch (past_end.action) {
        case FileSys::IStorage::ReadPastEnd::Action::NoWrite:
            return past_end.count;
        case FileSys::IStorage::ReadPastEnd::Action::ZeroRange:
            zero_range(past_end.zero_begin, past_end.zero_end);
            return past_end.count;
        case FileSys::IStorage::ReadPastEnd::Action::ReadThenStop: {
            const u64 got = read_prefix(past_end.read_size);
            return past_end.count_read_prefix ? got : past_end.count;
        }
        case FileSys::IStorage::ReadPastEnd::Action::ReadAndZero:
            zero_range(past_end.read_size,
                       past_end.zero_end != 0 ? past_end.zero_end : total);
            return read_prefix(past_end.read_size);
        case FileSys::IStorage::ReadPastEnd::Action::Prefix:
        default:
            if (total == 0) {
                u8 dummy{};
                u8* const pointer = out_bytes.size() > 0 ? &dummy : nullptr;
                return backend->Read(pointer, 0, start);
            }
            return read_prefix(total);
        }
    }();
    Common::Nx2Activity::NoteGuestRead(delivered);
    if (const u64 size = cache_error.FailedCacheSize()) {
        system.GetFileSystemController().NoteNczCacheFailure(size);
        R_THROW(FileSys::ResultDataCorrupted);
    }

    // A storage only counts what it read. Too little from inside it is damaged or missing data; a
    // read that runs past its end is answered as before.
    if (delivered < static_cast<u64>(length)) {
        const u64 size = backend->GetSize();
        if (static_cast<u64>(offset) <= size && static_cast<u64>(length) <= size - offset) {
            LOG_ERROR(Service_FS, "Read {:#x} of {:#x} bytes at {:#x}: the game's data is damaged",
                      delivered, length, offset);
            R_THROW(FileSys::ResultDataCorrupted);
        }
    }

    R_SUCCEED();
}

Result IStorage::GetSize(Out<u64> out_size) {
    *out_size = backend->GetSize();

    LOG_DEBUG(Service_FS, "called, size={}", *out_size);

    R_SUCCEED();
}

} // namespace Service::FileSystem
