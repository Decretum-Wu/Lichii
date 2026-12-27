// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/net/ca_store.h"

#ifdef LICHII_BUNDLED_OPENSSL
#include <chrono>
#include <fstream>
#include <iterator>
#include <string_view>

#include <fmt/format.h>

#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/logging.h"

namespace Common::Net {

std::string BundledCaFile() {
    namespace fs = std::filesystem;
    try {
        const std::string_view contents{kCert, sizeof(kCert) - 1};
        const auto matches = [&contents](const fs::path& file) {
            std::ifstream stream{file, std::ios::binary};
            const std::string on_disk{std::istreambuf_iterator<char>{stream}, {}};
            return stream && on_disk == contents;
        };

        const auto dir = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir);
        const auto path = dir / "ca-bundle.pem";
        if (matches(path)) {
            return Common::FS::PathToUTF8String(path);
        }

        // Written beside it and renamed, so another instance never reads half a file.
        std::error_code ec;
        fs::create_directories(dir, ec);
        const auto temp = fs::path{path}.concat(
            fmt::format(".{}", std::chrono::steady_clock::now().time_since_epoch().count()));
        {
            std::ofstream stream{temp, std::ios::binary | std::ios::trunc};
            stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
            if (!stream) {
                fs::remove(temp, ec);
                return {};
            }
        }
        fs::rename(temp, path, ec);
        if (ec) {
            fs::remove(temp, ec);
        }
        // A failed rename is fine when another instance has just written the same file.
        return matches(path) ? Common::FS::PathToUTF8String(path) : std::string{};
    } catch (const std::exception& e) {
        LOG_WARNING(Common, "Could not write the built-in CA bundle: {}", e.what());
        return {};
    }
}

} // namespace Common::Net
#endif
