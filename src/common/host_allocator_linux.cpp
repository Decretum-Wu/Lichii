// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include <dlfcn.h>
#include <malloc.h>
#include <mimalloc.h>

extern "C" {
void* __libc_malloc(size_t size);
void __libc_free(void* ptr);
void* __libc_calloc(size_t count, size_t size);
void* __libc_realloc(void* ptr, size_t size);
void* __libc_memalign(size_t alignment, size_t size);
void* __libc_valloc(size_t size);
void* __libc_pvalloc(size_t size);
}

namespace {
bool UseMimalloc() {
    static const bool enabled = [] {
        if (const char* const value = std::getenv("MIMALLOC_DISABLE_REDIRECT");
            value != nullptr && value[0] == '1') {
            return false;
        }
        if (const char* const value = std::getenv("LICHII_ALLOCATOR"); value != nullptr) {
            if (std::strcmp(value, "glibc") == 0 || std::strcmp(value, "system") == 0) {
                return false;
            }
        }
        return true;
    }();
    return enabled;
}

using MallocUsableSize = size_t (*)(void*);
MallocUsableSize GlibcMallocUsableSize() {
    static const MallocUsableSize fn =
        reinterpret_cast<MallocUsableSize>(dlsym(RTLD_NEXT, "malloc_usable_size"));
    return fn;
}
} // Anonymous namespace

extern "C" {
void* malloc(size_t size) noexcept {
    return UseMimalloc() ? mi_malloc(size) : __libc_malloc(size);
}
void free(void* ptr) noexcept {
    if (ptr == nullptr) {
        return;
    }
    if (UseMimalloc()) {
        mi_free(ptr);
    } else {
        __libc_free(ptr);
    }
}
void* calloc(size_t count, size_t size) noexcept {
    return UseMimalloc() ? mi_calloc(count, size) : __libc_calloc(count, size);
}
void* realloc(void* ptr, size_t size) noexcept {
    return UseMimalloc() ? mi_realloc(ptr, size) : __libc_realloc(ptr, size);
}
void* memalign(size_t alignment, size_t size) noexcept {
    return UseMimalloc() ? mi_memalign(alignment, size) : __libc_memalign(alignment, size);
}
int posix_memalign(void** result, size_t alignment, size_t size) noexcept {
    if (alignment < sizeof(void*) || (alignment & (alignment - 1)) != 0) {
        return EINVAL;
    }
    void* const ptr = memalign(alignment, size);
    if (ptr == nullptr) {
        return ENOMEM;
    }
    *result = ptr;
    return 0;
}
void* aligned_alloc(size_t alignment, size_t size) noexcept {
    if (alignment < sizeof(void*) || (alignment & (alignment - 1)) != 0) {
        return nullptr;
    }
    return memalign(alignment, size);
}
void* valloc(size_t size) noexcept {
    return UseMimalloc() ? mi_valloc(size) : __libc_valloc(size);
}
void* pvalloc(size_t size) noexcept {
    return UseMimalloc() ? mi_pvalloc(size) : __libc_pvalloc(size);
}
void* reallocarray(void* ptr, size_t count, size_t size) noexcept {
    if (count != 0 && size > SIZE_MAX / count) {
        errno = ENOMEM;
        return nullptr;
    }
    return realloc(ptr, count * size);
}
void cfree(void* ptr) noexcept {
    free(ptr);
}
size_t malloc_usable_size(void* ptr) noexcept {
    if (ptr == nullptr) {
        return 0;
    }
    if (UseMimalloc()) {
        return mi_usable_size(ptr);
    }
    const MallocUsableSize fn = GlibcMallocUsableSize();
    return fn != nullptr ? fn(ptr) : 0;
}
const char* LichiiHostAllocatorName() {
    return UseMimalloc() ? "mimalloc" : "glibc";
}
int LichiiHostAllocatorVersion() {
    return mi_version();
}
}
