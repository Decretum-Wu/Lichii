// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

#include <boost/container/static_vector.hpp>

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#ifndef _WIN32
#include <pthread.h>
#endif

#include "common/cityhash.h"
#include "common/fs/file.h"
#include "common/fs/path_util.h"
#include "common/large_stack.h"
#include "common/logging.h"
#include "video_core/renderer_metal/metal_host_shims.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/large_stack.h"
#include "common/thread_worker.h"
#include "video_core/async_translate.h"
#include "video_core/dirty_flags.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/memory_manager.h"
#include "video_core/pipeline_cache_policy.h"
#include "video_core/renderer_metal/metal_draw_desc.h"
#include "video_core/renderer_metal/metal_pipeline_cache.h"
#include "video_core/renderer_metal/metal_resources.h"
#include "video_core/renderer_metal/metal_switches.h"
#include "video_core/renderer_metal/metal_work_policy.h"
#include "video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "video_core/shader_environment.h"
#include "video_core/shader_warm/shader_warm_builder.h"
#include "video_core/shader_stage_translation.h"

namespace Metal {

using VideoCommon::ComputeEnvironment;

namespace {

#if defined(__APPLE__) && TARGET_OS_IPHONE
constexpr bool TranslateForIos = true;
#else
constexpr bool TranslateForIos = false;
#endif

constexpr size_t MaxPrograms = 6;

/// The MSL of a built function is not read again (EDEN_NX2_METAL_PIPELINE_FILE=0 keeps it),
/// but for the reducing variant's, until it is built.
void ReleaseSource(StageProgram& program) {
    if (PipelineFiles::Mode() != 0) {
        if (!program.reduction_variants) {
            std::string{}.swap(program.msl);
        }
        std::string{}.swap(program.msl_without_reduction);
    }
}

/// Builds the program's library; where Metal refuses the MSL with the sampler reduction rewrite
/// (a textual rewrite that some expressions defeat), from the MSL without it: the program then
/// samples with Metal's own reduction instead of being skipped. `error` keeps the first error.
/// EDEN_NX2_METAL_DUMP_FAILED=<folder>: the MSL of each program Metal refuses goes there
/// (failed-N.metal, the error at its end), for looking at what the translation produced.
[[nodiscard]] bool DumpRefusedProgramEnabled() {
    static const bool enabled = [] {
        const char* const folder = std::getenv("EDEN_NX2_METAL_DUMP_FAILED");
        return folder != nullptr && folder[0] != '\0';
    }();
    return enabled;
}

void DumpRefusedProgram(const std::string& msl, const std::string& error) {
    if (!DumpRefusedProgramEnabled()) {
        return;
    }
    static const char* const folder = std::getenv("EDEN_NX2_METAL_DUMP_FAILED");
    static std::atomic<u32> count{};
    const u32 index = count.fetch_add(1, std::memory_order_relaxed);
    if (index >= 64) {
        return;
    }
    std::ofstream file(std::filesystem::path{folder} / fmt::format("failed-{}.metal", index));
    file << msl << "\n// Metal refused it: " << error << '\n';
}

struct SharedLibraryEntry {
    std::mutex mutex;
    std::condition_variable done_cv;
    bool done = false;
    Object library;
    std::string error;
};

struct SharedLibraryState {
    std::mutex mutex;
    std::unordered_map<u64, std::shared_ptr<SharedLibraryEntry>> cache;
};

SharedLibraryState& GetSharedLibraryState() {
    static SharedLibraryState state;
    return state;
}

void ClearSharedLibraryCache() {
    SharedLibraryState& state = GetSharedLibraryState();
    std::vector<std::shared_ptr<SharedLibraryEntry>> evicted;
    {
        std::scoped_lock lock{state.mutex};
        evicted.reserve(state.cache.size());
        std::erase_if(state.cache, [&](auto& item) {
            if (!item.second) {
                return true;
            }
            std::scoped_lock entry_lock{item.second->mutex};
            if (!item.second->done) {
                return false;
            }
            evicted.push_back(std::move(item.second));
            return true;
        });
    }
}

[[nodiscard]] u64 SharedLibraryKey(const Device& device, std::string_view source) noexcept {
    const u64 device_bits =
        static_cast<u64>(reinterpret_cast<std::uintptr_t>(DeviceHandle(device)));
    return Common::CityHash64(source.data(), source.size()) ^ (u64{source.size()} << 40) ^
           (device_bits * 0x9E3779B97F4A7C15ULL);
}

void EvictSharedLibrariesLocked(SharedLibraryState& state,
                                std::vector<std::shared_ptr<SharedLibraryEntry>>& evicted) {
    constexpr size_t MaxCachedLibraries = 8192;
    if (state.cache.size() < MaxCachedLibraries) {
        return;
    }
    const size_t target_remove = MaxCachedLibraries / 4;
    evicted.reserve(target_remove);
    for (auto it = state.cache.begin();
         it != state.cache.end() && evicted.size() < target_remove;) {
        if (!it->second) {
            it = state.cache.erase(it);
            continue;
        }
        std::scoped_lock entry_lock{it->second->mutex};
        if (!it->second->done) {
            ++it;
            continue;
        }
        evicted.push_back(std::move(it->second));
        it = state.cache.erase(it);
    }
}

/// Kicks off an asynchronous XPC MTLLibrary build into the shared cache if `source` is not
/// already cached or in flight, so multi-stage pipelines overlap Vertex/Mesh and Fragment compiles.
void PrefetchSharedLibraryAsync(const Device& device, const StageProgram& program,
                                bool plain_first) {
    const std::string& source =
        (plain_first && ReductionVariantsEnabled() && program.reduction_slot != ~0U &&
         !program.msl.empty() && !program.msl_without_reduction.empty())
            ? program.msl_without_reduction
            : program.msl;
    if (source.empty()) {
        return;
    }
    SharedLibraryState& state = GetSharedLibraryState();
    const u64 key = SharedLibraryKey(device, source);
    std::shared_ptr<SharedLibraryEntry> entry;
    std::vector<std::shared_ptr<SharedLibraryEntry>> evicted;
    {
        std::scoped_lock lock{state.mutex};
        if (const auto found = state.cache.find(key); found != state.cache.end() && found->second) {
            return;
        }
        EvictSharedLibrariesLocked(state, evicted);
        entry = std::make_shared<SharedLibraryEntry>();
        state.cache[key] = entry;
    }
    evicted.clear();
    CreateLibraryAsync(device, source, [entry](Object library, std::string build_error) {
        {
            std::scoped_lock lock{entry->mutex};
            entry->library = std::move(library);
            entry->error = std::move(build_error);
            entry->done = true;
        }
        entry->done_cv.notify_all();
    });
}

/// Libraries by MSL text, shared by every pipeline using the same program (a fragment program
/// is often part of dozens of pipelines) so the slow source compile runs once; concurrent
/// builders of the same text wait for the first one.
Object SharedLibrary(const Device& device, const std::string& source, std::string& error) {
    SharedLibraryState& state = GetSharedLibraryState();
    const u64 key = SharedLibraryKey(device, source);
    std::shared_ptr<SharedLibraryEntry> entry;
    std::vector<std::shared_ptr<SharedLibraryEntry>> evicted;
    bool owner = false;
    {
        std::scoped_lock lock{state.mutex};
        const auto found = state.cache.find(key);
        if (found != state.cache.end() && found->second) {
            entry = found->second;
        } else {
            EvictSharedLibrariesLocked(state, evicted);
            entry = std::make_shared<SharedLibraryEntry>();
            state.cache[key] = entry;
            owner = true;
        }
    }
    evicted.clear();
    if (owner) {
        std::string build_error;
        Object library = CreateLibrary(device, source, build_error);
        {
            std::scoped_lock lock{entry->mutex};
            entry->library = std::move(library);
            entry->error = build_error;
            entry->done = true;
        }
        entry->done_cv.notify_all();
    }
    std::unique_lock lock{entry->mutex};
    entry->done_cv.wait(lock, [&] { return entry->done; });
    if (!entry->library) {
        error = entry->error;
        return {};
    }
    return Object{RetainObject(entry->library.Get())};
}

/// `plain_first` (the programs that may take a reducing variant): with
/// EDEN_NX2_METAL_REDUCTION_VARIANTS, a program with the rewrite is built from the MSL without
/// it, and keeps `msl` for its reducing variant.
void BuildProgramLibrary(const Device& device, StageProgram& program, std::string& error,
                         bool plain_first = false) {
    if (plain_first && ReductionVariantsEnabled() && program.reduction_slot != ~0U &&
        !program.msl.empty() && !program.msl_without_reduction.empty()) {
        program.library = SharedLibrary(device, program.msl_without_reduction, error);
        if (program.library) {
            program.reduction_variants = true;
            return;
        }
        // As before: the rewritten text first, then the plain one.
        error.clear();
    }
    program.library = SharedLibrary(device, program.msl, error);
    if (!program.library) {
        DumpRefusedProgram(program.msl, error);
    }
    if (program.library || program.msl_without_reduction.empty()) {
        return;
    }
    std::string retry_error;
    program.library = SharedLibrary(device, program.msl_without_reduction, retry_error);
    if (program.library) {
        program.reduction_slot = ~0U;
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Render_Metal,
                        "Metal: program built without its sampler reduction rewrite ({})", error);
        }
    }
}

u64 NanosecondsSince(std::chrono::steady_clock::time_point start) {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
}

} // Anonymous namespace

bool ReductionVariantsEnabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_METAL_REDUCTION_VARIANTS");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

u32 AsyncPipelineThreads() {
    static const u32 threads = [] {
        // Vulkan's switches apply too: EDEN_NX2_ASYNC_TRANSLATE other than 1 translates on the
        // draw's thread; EDEN_NX2_ASYNC_TRANSLATE_THREADS sets the count unless the Metal one does.
        if (VideoCommon::AsyncTranslateMode() != 1) {
            return 0U;
        }
        const u32 automatic = (std::max)(std::thread::hardware_concurrency(), 2U) - 1;
        const char* value = std::getenv("EDEN_NX2_METAL_ASYNC_PIPELINES");
        if (value == nullptr || value[0] == '\0') {
            value = std::getenv("EDEN_NX2_ASYNC_TRANSLATE_THREADS");
        }
        if (value == nullptr || value[0] == '\0') {
            return automatic;
        }
        const long parsed = std::strtol(value, nullptr, 10);
        return parsed <= 0 ? 0U : (std::min)(static_cast<u32>(parsed), 16U);
    }();
    return threads;
}

std::string_view PipelineCache::NoteRefusal(u64 key_hash) {
    const auto [it, is_new] = refusal_causes.try_emplace(key_hash);
    if (is_new) {
        const std::string_view cause = translator.Cause();
        it->second = cause.empty() ? "pipeline not made" : cause;
    }
    return it->second;
}

namespace {
bool StageInfoMayWriteMemory(const Shader::Info& info) noexcept {
    if (info.stores_global_memory || info.uses_global_increment || info.uses_global_decrement ||
        info.uses_int64_bit_atomics || info.uses_atomic_f32_add || info.uses_atomic_f16x2_add ||
        info.uses_atomic_f16x2_min || info.uses_atomic_f16x2_max || info.uses_atomic_f32x2_add ||
        info.uses_atomic_f32x2_min || info.uses_atomic_f32x2_max || info.uses_atomic_s32_min ||
        info.uses_atomic_s32_max || info.uses_atomic_image_u32 || info.uses_typeless_image_writes ||
        info.is_task || info.is_mesh) {
        return true;
    }
    for (const auto& desc : info.storage_buffers_descriptors) {
        if (desc.is_written) {
            return true;
        }
    }
    for (const auto& desc : info.image_buffer_descriptors) {
        if (desc.is_written) {
            return true;
        }
    }
    for (const auto& desc : info.image_descriptors) {
        if (desc.is_written) {
            return true;
        }
    }
    return false;
}
} // Anonymous namespace

GraphicsPipeline::GraphicsPipeline(const GraphicsPipelineKey& key_, StageProgram vertex_,
                                   StageProgram fragment_, std::optional<MeshEmulation> mesh_,
                                   std::optional<Tessellation> tessellation_,
                                   std::optional<NativeMesh> native_mesh_,
                                   std::optional<XfbCapture> xfb_,
                                   std::optional<GeometryCompute> geometry_)
    : key{key_}, vertex{std::move(vertex_)}, fragment{std::move(fragment_)},
      mesh{std::move(mesh_)}, tessellation{std::move(tessellation_)},
      native_mesh{std::move(native_mesh_)}, xfb{std::move(xfb_)}, geometry{std::move(geometry_)},
      has_xfb_key{key_.xfb.Active()} {
    const StageProgram& frag =
        !fragment.entry_point.empty()
            ? fragment
            : (native_mesh && !native_mesh->fragment.entry_point.empty() ? native_mesh->fragment
                                                                         : fragment);
    const Shader::Info* const pre_info =
        native_mesh                              ? &native_mesh->mesh.info
        : (tessellation && tessellation->domain) ? &tessellation->domain->evaluate.program.info
        : !vertex.entry_point.empty()            ? &vertex.info
                                                 : nullptr;
    if (!frag.entry_point.empty()) {
        for (size_t index = 0; index < frag.info.interpolation.size(); ++index) {
            if (frag.info.loads.Generic(index) &&
                frag.info.interpolation[index] == Shader::Interpolation::Flat &&
                (pre_info == nullptr || pre_info->stores.Generic(index))) {
                flat_inputs = true;
                if (index < 32) {
                    flat_generic_mask |= 1U << index;
                }
            }
        }
    }
    if (!flat_inputs) {
        flat_always_varies = false;
    } else if (!native_mesh && !mesh && !tessellation && !geometry && !(xfb && xfb->expand) &&
               flat_generic_mask != 0 && !vertex.entry_point.empty() && !vertex.msl.empty()) {
        const VertexOutputInvariance inv =
            AnalyzeVertexOutputInvariance(vertex.msl, vertex.entry_point);
        if ((inv.uses_vertex_id_mask & flat_generic_mask) == 0) {
            flat_always_varies = false;
            u32 mask = flat_generic_mask;
            while (mask != 0) {
                const u32 g = static_cast<u32>(std::countr_zero(mask));
                mask &= mask - 1U;
                flat_attr_deps_mask |= inv.attr_deps[g];
            }
        }
    }

    const auto fill_uniforms = [&](bool use_native,
                                   std::array<u32, VideoCommon::NUM_STAGES>& out_masks,
                                   VideoCommon::UniformBufferSizes& out_sizes) {
        const NativeMesh* const nat = use_native && native_mesh ? &*native_mesh : nullptr;
        const MeshEmulation* const emu = nat != nullptr ? nullptr : (mesh ? &*mesh : nullptr);
        const Tessellation* const tess = tessellation ? &*tessellation : nullptr;
        const GeometryCompute* const geo = geometry ? &*geometry : nullptr;
        const bool nat_task = nat != nullptr && !nat->object.entry_point.empty();
        const bool has_task = (emu != nullptr && emu->has_task) || nat_task;
        const u32 mstage = nat != nullptr ? nat->mesh_stage : emu != nullptr ? emu->mesh_stage : 0U;
        const bool tess_geo = tess != nullptr && geo != nullptr;
        const std::array<size_t, 5> stages{
            0,
            has_task          ? size_t{mstage}
            : tess != nullptr ? size_t{1}
            : geo != nullptr  ? size_t{3}
                              : 0,
            tess != nullptr ? size_t{2} : 0, 3, 4};
        const std::array<const StageProgram*, 5> progs{
            nat != nullptr   ? (nat_task ? &nat->object : &nat->mesh)
            : emu != nullptr ? &emu->first.program
            : tess != nullptr ? &tess->vertex[0]
            : geo != nullptr  ? &geo->capture[0]
                              : &vertex,
            nat_task          ? &nat->mesh
            : has_task        ? &emu->mesh.program
            : tess != nullptr ? &tess->control.program
            : geo != nullptr  ? &geo->kernel.program
                              : nullptr,
            tess != nullptr ? (tess->domain ? &tess->domain->evaluate.program : &vertex) : nullptr,
            tess_geo ? &geo->kernel.program : nullptr,
            nat != nullptr ? &nat->fragment : &fragment};
        for (size_t i = 0; i < stages.size(); ++i) {
            if (progs[i] == nullptr || progs[i]->entry_point.empty()) {
                continue;
            }
            const Shader::Info& sinfo = progs[i]->info;
            out_masks[stages[i]] = sinfo.constant_buffer_mask;
            std::ranges::copy_n(sinfo.constant_buffer_used_sizes.begin(),
                                out_sizes[stages[i]].size(), out_sizes[stages[i]].begin());
        }
    };
    fill_uniforms(false, default_uniform_masks, default_uniform_sizes);
    if (native_mesh) {
        fill_uniforms(true, native_uniform_masks, native_uniform_sizes);
    } else {
        native_uniform_masks = default_uniform_masks;
        native_uniform_sizes = default_uniform_sizes;
    }

    nx2_may_write_memory = [&]() noexcept {
        if (IsMeshPipeline() || xfb.has_value()) {
            return true;
        }
        if (!vertex.entry_point.empty() && StageInfoMayWriteMemory(vertex.info)) {
            return true;
        }
        if (!fragment.entry_point.empty() && StageInfoMayWriteMemory(fragment.info)) {
            return true;
        }
        if (tessellation) {
            for (const StageProgram& v : tessellation->vertex) {
                if (!v.entry_point.empty() && StageInfoMayWriteMemory(v.info)) {
                    return true;
                }
            }
            if (!tessellation->control.program.entry_point.empty() &&
                StageInfoMayWriteMemory(tessellation->control.program.info)) {
                return true;
            }
            if (tessellation->domain &&
                !tessellation->domain->evaluate.program.entry_point.empty() &&
                StageInfoMayWriteMemory(tessellation->domain->evaluate.program.info)) {
                return true;
            }
        }
        if (geometry) {
            for (const StageProgram& c : geometry->capture) {
                if (!c.entry_point.empty() && StageInfoMayWriteMemory(c.info)) {
                    return true;
                }
            }
            if (!geometry->kernel.program.entry_point.empty() &&
                StageInfoMayWriteMemory(geometry->kernel.program.info)) {
                return true;
            }
        }
        return false;
    }();
}

VertexProgramUse GraphicsPipeline::GetVertexUse() noexcept {
    if (!cached_vertex_use) {
        if (vertex.entry_point.empty()) {
            return {};
        }
        const VertexProgramUse computed = VertexUse(vertex);
        if (vertex.function) {
            cached_vertex_use = computed;
        }
        return computed;
    }
    return *cached_vertex_use;
}

void* GraphicsPipeline::StageInKernelState(const Device& device, const StageProgram& program,
                                           u32 kind_tag, size_t variant, u32 index_size,
                                           const RenderPipelineDesc& layout,
                                           std::string_view label) {
    const u64 hash = Common::CityHash64(reinterpret_cast<const char*>(layout.attributes.data()),
                                        sizeof(layout.attributes)) ^
                     Common::CityHash64(reinterpret_cast<const char*>(layout.streams.data()),
                                        sizeof(layout.streams)) ^
                     (u64{variant} << 60) ^ (u64{kind_tag} << 58);
    const auto [it, is_new] = vertex_kernel_states.try_emplace(hash);
    if (is_new) {
        std::string error;
        it->second = CreateStageInComputePipelineState(
            device, program.function.Get(), layout, index_size, program.tessellation_slots.index,
            error, archive);
        if (!it->second) {
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_ERROR(Render_Metal, "Metal: {} of {:016x} refused: {}; {}", label,
                          key.unique_hashes[1], error, Describe(layout));
            }
        }
    }
    return it->second.Get();
}

void* GraphicsPipeline::VertexKernelState(const Device& device, size_t variant,
                                          const RenderPipelineDesc& layout) {
    if (!tessellation || variant >= Tessellation::IndexSizes.size()) {
        return nullptr;
    }
    StageProgram& program = tessellation->vertex[variant];
    if (program.build_failed) {
        return nullptr;
    }
    std::string error;
    if (!program.function) {
        BuildProgramLibrary(device, program, error);
        program.function = program.library
                               ? CreateFunction(program.library.Get(), program.entry_point)
                               : Object{};
        if (!program.function) {
            program.build_failed = true;
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_ERROR(Render_Metal, "Metal: vertex kernel of {:016x} failed to build: {}",
                          key.unique_hashes[1], error);
            }
            return nullptr;
        }
        ReleaseSource(program);
    }
    return StageInKernelState(device, program, 0, variant, Tessellation::IndexSizes[variant],
                              layout, "vertex kernel state");
}

std::pair<void*, void*> GraphicsPipeline::XfbKernelStates(const Device& device, size_t variant,
                                                          const RenderPipelineDesc& layout) {
    if (!xfb || variant >= XfbCapture::IndexSizes.size()) {
        return {};
    }
    StageProgram& program = xfb->capture[variant];
    if (program.build_failed) {
        return {};
    }
    std::string error;
    if (!program.function) {
        BuildProgramLibrary(device, program, error);
        const Object gather =
            program.library ? CreateFunction(program.library.Get(), std::string{Xfb::GatherEntry})
                            : Object{};
        program.function = program.library
                               ? CreateFunction(program.library.Get(), program.entry_point)
                               : Object{};
        if (program.function && gather) {
            xfb->gather[variant] = CreateComputePipelineState(device, gather.Get(), error, archive,
                                                              Xfb::GatherGroupSize);
        }
        if (!program.function || !xfb->gather[variant]) {
            program.build_failed = true;
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_ERROR(Render_Metal, "Metal: transform feedback kernels of {:016x} failed to build: {}",
                          key.unique_hashes[1], error);
            }
            return {};
        }
        ReleaseSource(program);
    }
    return {StageInKernelState(device, program, 1, variant, XfbCapture::IndexSizes[variant], layout,
                               "transform feedback kernel state"),
            xfb->gather[variant].Get()};
}

std::pair<void*, void*> GraphicsPipeline::GeometryKernelStates(const Device& device,
                                                               size_t variant,
                                                               const RenderPipelineDesc& layout) {
    if (!geometry || variant >= GeometryCompute::IndexSizes.size()) {
        return {};
    }
    StageProgram& program = geometry->capture[variant];
    if (program.build_failed) {
        return {};
    }
    std::string error;
    if (!program.function) {
        BuildProgramLibrary(device, program, error);
        const Object records =
            program.library
                ? CreateFunction(program.library.Get(), std::string{Geometry::RecordsEntry})
                : Object{};
        program.function = program.library
                               ? CreateFunction(program.library.Get(), program.entry_point)
                               : Object{};
        if (program.function && records) {
            geometry->records[variant] =
                CreateComputePipelineState(device, records.Get(), error, archive,
                                           Geometry::GroupSize);
        }
        if (!program.function || !geometry->records[variant]) {
            program.build_failed = true;
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_ERROR(Render_Metal, "Metal: geometry capture kernels of {:016x} failed to build: {}",
                          key.unique_hashes[1], error);
            }
            return {};
        }
        ReleaseSource(program);
    }
    return {StageInKernelState(device, program, 2, variant, GeometryCompute::IndexSizes[variant],
                               layout, "geometry capture kernel state"),
            geometry->records[variant].Get()};
}

void* GraphicsPipeline::GeometryXfbState(const Device& device, u32 stream) {
    if (!geometry || !geometry->kernel.program.library || stream >= Geometry::MaxStreams) {
        return nullptr;
    }
    Object& state = geometry->xfb_states[stream];
    if (!state) {
        std::string error;
        const Object function = CreateFunction(geometry->kernel.program.library.Get(),
                                               Geometry::XfbEntryOf(stream));
        if (function) {
            state = CreateComputePipelineState(device, function.Get(), error, archive,
                                               Geometry::GroupSize);
        }
        if (!state) {
            LOG_ERROR(Render_Metal,
                      "Metal: geometry transform feedback kernel of {:016x} stream {} failed: {}",
                      key.unique_hashes[4], stream, error);
        }
    }
    return state.Get();
}

void* GraphicsPipeline::KernelState(const Device& device, MeshKernel& kernel) {
    if (kernel.program.entry_point.empty()) {
        // A tessellation pipeline without a control program.
        return nullptr;
    }
    if (kernel.state || kernel.failed) {
        return kernel.state.Get();
    }
    StageProgram& program = kernel.program;
    std::string error;
    BuildProgramLibrary(device, program, error);
    program.function =
        program.library ? CreateFunction(program.library.Get(), program.entry_point) : Object{};
    if (program.function) {
        const u32 wg_threads =
            kernel.workgroup_size[0] != 0
                ? (std::max)(1U, kernel.workgroup_size[0] * (std::max)(1U, kernel.workgroup_size[1]) *
                                     (std::max)(1U, kernel.workgroup_size[2]))
                : 0U;
        kernel.state = CreateComputePipelineState(device, program.function.Get(), error, archive,
                                                  wg_threads, program.immutable_buffer_mask);
        ReleaseSource(program);
    }
    if (!kernel.state) {
        kernel.failed = true;
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_ERROR(Render_Metal, "Metal: mesh emulation kernel of {:016x} failed to build: {}",
                      key.unique_hashes[1], error);
        }
    }
    return kernel.state.Get();
}

void GraphicsPipeline::FailNative(std::string_view reason) {
    if (!native_mesh || native_mesh->failed) {
        return;
    }
    native_mesh->failed = true;
    functions_built = false;
    cached_render_states = {};
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
        // Warning: the iOS log shows Render.Metal from there.
        LOG_WARNING(Render_Metal, "Metal: mesh pipeline {:016x} not drawn natively: {}; {}",
                    key.Hash(), reason,
                    mesh ? "drawn through the emulation" : "the emulation can't take it either");
    }
}

bool GraphicsPipeline::BuildNativeFunctions(const Device& device) {
    const std::array<StageProgram*, 3> stages{
        &native_mesh->object, &native_mesh->mesh, &native_mesh->fragment};
    bool first_pending = true;
    for (StageProgram* const stage : stages) {
        if (stage->function || stage->entry_point.empty()) {
            continue;
        }
        if (first_pending) {
            first_pending = false;
            continue;
        }
        PrefetchSharedLibraryAsync(device, *stage, stage == &native_mesh->fragment);
    }
    for (StageProgram* const stage : stages) {
        if (stage->function || stage->entry_point.empty()) {
            continue;
        }
        std::string error;
        BuildProgramLibrary(device, *stage, error, stage == &native_mesh->fragment);
        stage->function = stage->library ? CreateFunction(stage->library.Get(), stage->entry_point)
                                         : Object{};
        if (!stage->function) {
            stage->reduction_variants = false;
            FailNative(fmt::format("{} function not built: {}",
                                   stage == &native_mesh->object ? "object"
                                   : stage == &native_mesh->mesh ? "mesh"
                                                                 : "fragment",
                                   error));
            return false;
        }
        ReleaseSource(*stage);
    }
    return true;
}

bool GraphicsPipeline::BuildFunctions(const Device& device) {
    if (functions_built) {
        return true;
    }
    if (Native() != nullptr && BuildNativeFunctions(device)) {
        functions_built = true;
        return true;
    }
    if (native_mesh && !mesh) {
        // Refused natively and not emulated.
        return false;
    }
    StageProgram* const expansion = xfb && xfb->expand ? &xfb->render : nullptr;
    const std::array<StageProgram*, 3> stages{&vertex, &fragment, expansion};
    bool first_pending = true;
    for (StageProgram* const stage : stages) {
        if (stage == nullptr || stage->function || stage->entry_point.empty() ||
            stage->build_failed) {
            continue;
        }
        if (first_pending) {
            first_pending = false;
            continue;
        }
        PrefetchSharedLibraryAsync(device, *stage, stage != expansion);
    }
    for (StageProgram* const stage : stages) {
        if (stage == nullptr || stage->function || stage->entry_point.empty()) {
            continue;
        }
        if (stage->build_failed) {
            if (stage == expansion) {
                continue;
            }
            return false;
        }
        std::string error;
        BuildProgramLibrary(device, *stage, error, stage != expansion);
        stage->function = stage->library ? CreateFunction(stage->library.Get(), stage->entry_point)
                                         : Object{};
        if (!stage->function) {
            stage->reduction_variants = false;
            stage->build_failed = true;
            static std::atomic<u32> logged{};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_ERROR(Render_Metal, "Metal: {:016x} stage MSL failed to build: {}",
                          key.unique_hashes[stage == &vertex ? 1 : 5], error);
            }
            if (stage == expansion) {
                // The draws stay plain (lines 1 pixel wide, triangles as they are).
                continue;
            }
            return false;
        }
        ReleaseSource(*stage);
    }
    functions_built = true;
    return true;
}

std::optional<MeshFunctions> GraphicsPipeline::NativeFunctions(u32 reducing) const noexcept {
    if (!native_mesh || native_mesh->failed) {
        return std::nullopt;
    }
    const StageProgram& frag = native_mesh->fragment;
    const void* const fragment_function =
        (reducing & ReducingFragment) != 0 && frag.reducing_function ? frag.reducing_function.Get()
                                                                     : frag.function.Get();
    return MeshFunctions{
        .object_function = native_mesh->object.function.Get(),
        .mesh_function = native_mesh->mesh.function.Get(),
        .fragment_function = fragment_function,
        .payload_bytes = native_mesh->payload_bytes,
        .object_threads = native_mesh->object_threads,
        .mesh_threads = native_mesh->mesh_threads,
        .object_immutable = native_mesh->object.immutable_buffer_mask,
        .mesh_immutable = native_mesh->mesh.immutable_buffer_mask,
        .fragment_immutable = frag.immutable_buffer_mask,
    };
}

u64 GraphicsPipeline::StateHash(RenderPipelineDesc& desc, u32 reducing) const noexcept {
    if (const std::optional<MeshFunctions> native = NativeFunctions(reducing)) {
        desc.vertex_function = native->mesh_function;
        desc.fragment_function = native->fragment_function;
    } else {
        // A reducing function asked for and not built: the plain one.
        const auto pick = [](const StageProgram& program, bool want_reducing) {
            return want_reducing && program.reducing_function ? program.reducing_function.Get()
                                                              : program.function.Get();
        };
        desc.vertex_function = desc.expand != 0 && xfb && xfb->expand
                                   ? xfb->render.function.Get()
                                   : pick(vertex, (reducing & ReducingVertex) != 0);
        desc.fragment_function = pick(fragment, (reducing & ReducingFragment) != 0);
    }
    return Common::CityHash64(reinterpret_cast<const char*>(&desc), sizeof(desc));
}

std::optional<void*> GraphicsPipeline::FindState(u64 hash) const {
    const auto it = render_states.find(hash);
    if (it == render_states.end()) {
        return std::nullopt;
    }
    return it->second.Get();
}

void* GraphicsPipeline::RenderState(const Device& device, RenderPipelineDesc& desc,
                                    u32 reducing) {
    const u64 hash = StateHash(desc, reducing);
    if (const std::optional<void*> found = FindState(hash)) {
        return *found;
    }
    const std::optional<MeshFunctions> native = NativeFunctions(reducing);
    std::string error;
    if (native) {
        Object state = CreateMeshRenderPipelineState(device, desc, *native, error, archive);
        return AdoptState(hash, desc, std::move(state), error, true);
    }
    // The boot trace: what the first pipelines ask of Metal, written before Metal sees it.
    static std::atomic<u32> traced{};
    if (BootTraceEnabled() && traced.fetch_add(1, std::memory_order_relaxed) < 16) {
        LOG_INFO(Render_Metal, "Metal: render pipeline {:016x} fragment {:016x}: {}",
                 key.unique_hashes[1], key.unique_hashes[5], Describe(desc));
    }
    const u32 v_imm = desc.expand != 0 && xfb && xfb->expand ? 0U : vertex.immutable_buffer_mask;
    Object state = CreateRenderPipelineState(device, desc, error, archive, v_imm,
                                             fragment.immutable_buffer_mask);
    return AdoptState(hash, desc, std::move(state), error, false);
}

void* GraphicsPipeline::AdoptState(u64 hash, const RenderPipelineDesc& desc, Object state,
                                   std::string_view error, bool mesh_state) {
    if (mesh_state) {
        // A refused mesh state is not kept: the pipeline's draws go through the emulation.
        if (!state) {
            FailNative(fmt::format("mesh render pipeline refused: {}; {}", error, Describe(desc)));
            return nullptr;
        }
        if (Native() == nullptr) {
            // Refused natively while this state was being built.
            return nullptr;
        }
    }
    if (!state) {
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_WARNING(Render_Metal,
                        "Metal: render pipeline {:016x} refused: {}; fragment {:016x}, {}",
                        key.unique_hashes[1], error, key.unique_hashes[5], Describe(desc));
        }
    } else if (recorder != nullptr) {
        // Only states Metal made are kept: boot never asks for one it has not seen made.
        recorder->RecordState(key, desc);
    }
    Object& slot = render_states[hash];
    slot = std::move(state);
    return slot.Get();
}

ComputePipeline::ComputePipeline(const ComputePipelineKey& key_, StageProgram program_)
    : key{key_}, program{std::move(program_)} {
    std::ranges::copy_n(program.info.constant_buffer_used_sizes.begin(), uniform_sizes.size(),
                        uniform_sizes.begin());
}

void* ComputePipeline::State(const Device& device) {
    if (state || failed) {
        return state.Get();
    }
    std::string error;
    BuildProgramLibrary(device, program, error, true);
    program.function =
        program.library ? CreateFunction(program.library.Get(), program.entry_point) : Object{};
    const u32 wg_threads =
        (std::max)(1U, key.workgroup_size[0] * (std::max)(1U, key.workgroup_size[1]) *
                           (std::max)(1U, key.workgroup_size[2]));
    if (program.function) {
        state = CreateComputePipelineState(device, program.function.Get(), error, archive,
                                           wg_threads, program.immutable_buffer_mask);
        ReleaseSource(program);
    }
    program.function.Reset();
    program.library.Reset();
    if (!state) {
        program.reduction_variants = false;
        failed = true;
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_ERROR(Render_Metal, "Metal: compute {:016x} failed to build: {}", key.unique_hash,
                      error);
        }
    }
    return state.Get();
}

void* ComputePipeline::ReducingState(const Device& device) {
    if (reducing_state || !state || !program.reduction_variants || program.reducing_failed) {
        return reducing_state.Get();
    }
    std::string error;
    program.reducing_library = SharedLibrary(device, program.msl, error);
    program.reducing_function =
        program.reducing_library
            ? CreateFunction(program.reducing_library.Get(), program.entry_point)
            : Object{};
    if (program.reducing_function) {
        const u32 wg_threads =
            (std::max)(1U, key.workgroup_size[0] * (std::max)(1U, key.workgroup_size[1]) *
                               (std::max)(1U, key.workgroup_size[2]));
        reducing_state =
            CreateComputePipelineState(device, program.reducing_function.Get(), error, archive,
                                       wg_threads, program.immutable_buffer_mask);
    }
    program.reducing_function.Reset();
    program.reducing_library.Reset();
    if (!reducing_state) {
        program.reducing_failed = true;
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Render_Metal,
                        "Metal: compute {:016x} with its sampler reduction rewrite refused ({}); "
                        "dispatched without it",
                        key.unique_hash, error);
        }
    }
    if (PipelineFiles::Mode() != 0) {
        std::string{}.swap(program.msl);
    }
    return reducing_state.Get();
}

PipelineCache::PipelineCache(Tegra::MaxwellDeviceMemoryManager& device_memory_,
                             const Device& device_)
    : VideoCommon::ShaderCache{device_memory_}, device{device_},
      translator{TranslateForIos, DeviceAppleFamily(device_), DeviceSupportsMeshShaders(device_),
                 &stage_cache, &msl_cache} {
    // A suspended app may be killed without notice (iOS): the archive is written when it leaves
    // the foreground, and the used list at the GPU thread's next frame.
    background_listener = Common::PlatformEvents::AddBackgroundListener([this] {
        save_requested.store(true, std::memory_order_relaxed);
        if (frame_count.load(std::memory_order_relaxed) != 0) {
            for (int wait = 0; wait < 25 && save_requested.load(std::memory_order_relaxed);
                 ++wait) {
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
        }
        std::scoped_lock lock{lifecycle_mutex};
        if (files.IsOpen()) {
            files.Wait();
        }
        msl_cache.Save();
        if (archive.IsOpen()) {
            archive.Save();
        }
    });
    if (const u32 threads = AsyncPipelineThreads(); threads != 0) {
        // Background QoS: a draw that waits for a build runs it itself or lends it its own.
        const u32 apple_family = DeviceAppleFamily(device);
        const bool supports_mesh_shaders = DeviceSupportsMeshShaders(device);
        VideoCommon::StageCache* const shared_stage_cache = &stage_cache;
        StageMslCache* const shared_msl_cache = &msl_cache;
        builders = std::make_unique<Common::StatefulThreadWorker<PipelineTranslator>>(
            threads, "MetalPipelineBuilder",
            [apple_family, supports_mesh_shaders, shared_stage_cache, shared_msl_cache] {
                return PipelineTranslator{TranslateForIos, apple_family, supports_mesh_shaders,
                                          shared_stage_cache, shared_msl_cache};
            },
            Common::ThreadPlacement::Background);
        LOG_INFO(Render_Metal, "Metal: pipelines first seen in a run are built on {} threads "
                               "(EDEN_NX2_METAL_ASYNC_PIPELINES)",
                 threads);
    }
}

PipelineCache::~PipelineCache() {
    Common::PlatformEvents::RemoveBackgroundListener(background_listener);
    builders.reset();
    ClearSharedLibraryCache();
    files.SaveUsed();
    msl_cache.Save();
    archive.Save();
}

namespace {
/// Sharded MTLBinaryArchive (<= 128 PSOs per shard) for actual gameplay & boot pipelines:
/// enabled by default so compiled GPU machine code persists across runs and OS reboots.
[[nodiscard]] bool GameplayArchiveEnabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_METAL_ARCHIVE");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}
} // Anonymous namespace

void PipelineCache::OpenArchive(u64 title_id) {
    if (title_id == 0) {
        return;
    }
    const auto shader_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir);
    const auto title_dir = shader_dir / fmt::format("{:016x}", title_id);
    std::scoped_lock lock{lifecycle_mutex};
    msl_cache.Open(title_dir / "metal_stages.v2.bin", VideoCommon::ShaderWarm::EmissionStamp());
    const auto archive_path = title_dir / "metal_pipelines.bin";
    if (GameplayArchiveEnabled()) {
        archive.Open(device, archive_path, false);
    }
}

void PipelineCache::TickFrame() {
    // 0: with the archive, once a minute.
    static const std::chrono::seconds interval = [] {
        const char* const value = std::getenv("EDEN_NX2_USED_PIPELINES_SAVE_S");
        const long long seconds = value != nullptr ? (std::max)(0LL, std::atoll(value)) : 10LL;
        return std::chrono::seconds{seconds != 0 ? seconds : 60LL};
    }();
    const auto now = std::chrono::steady_clock::now();
    const bool requested = save_requested.load(std::memory_order_relaxed);
    if (requested || (files.Dirty() && now - used_saved >= interval)) {
        files.SaveUsed();
        used_saved = now;
        save_requested.store(false, std::memory_order_relaxed);
    }
    if (now - archive_saved > std::chrono::minutes{1}) {
        archive_saved = now;
        msl_cache.Save();
        archive.Save();
    }
    frame_count.fetch_add(1, std::memory_order_relaxed);
    EvictUnusedPipelines();
}

void PipelineCache::EvictUnusedPipelines() {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_METAL_PIPELINE_EVICT");
        return value == nullptr || value[0] != '0';
    }();
    if (!enabled) {
        return;
    }
    // As Vulkan on Apple: building a pipeline again is a Metal compile mid-game, so none go
    // unless the OS reports memory pressure, ahead of a jetsam kill.
    const u32 pressure = Common::PlatformEvents::MemoryPressureGeneration();
    if (pressure == evict_pressure_generation) {
        return;
    }
    evict_pressure_generation = pressure;
    // Vulkan's EDEN_NX2_PIPELINE_EVICT_LEFT_MIB (the iOS device profile sets it) and _MAX, read
    // under EDEN_NX2_METAL_VULKAN_SWITCHES: only near the limit, fewer, older ones.
    static const u64 left_limit = [] {
        const char* const value = VulkanSwitch("EDEN_NX2_PIPELINE_EVICT_LEFT_MIB");
        return value != nullptr ? u64{std::strtoull(value, nullptr, 10)} << 20 : u64{0};
    }();
    static const size_t evict_max = [] {
        const char* const value = VulkanSwitch("EDEN_NX2_PIPELINE_EVICT_MAX");
        return value != nullptr ? static_cast<size_t>(std::strtoull(value, nullptr, 10))
                                : size_t{256};
    }();
    bool critical = false;
    if (left_limit != 0) {
        const u64 left = Common::PlatformEvents::AvailableProcessMemory();
        if (left != 0 && left >= left_limit) {
            ++pressure_evictions_skipped;
            return;
        }
        critical = true;
    }
    std::vector<WorkPolicy::PipelineUse> uses;
    std::vector<GraphicsPipelineKey> keys;
    uses.reserve(graphics_cache.size());
    keys.reserve(graphics_cache.size());
    // A pipeline whose render state is still building stays: the build is kept by its address.
    std::unordered_set<const GraphicsPipeline*> building_states;
    for (const auto& [state_key, build] : state_builds) {
        building_states.insert(state_key.first);
    }
    for (const auto& [program, build] : reducing_builds) {
        building_states.insert(build->pipeline);
    }
    for (const auto& [key, pipeline] : graphics_cache) {
        if (pipeline == nullptr) {
            continue;
        }
        uses.push_back({.last_use = pipeline->LastUse(),
                        .used = pipeline->WasUsed(),
                        .current = pipeline.get() == current_pipeline ||
                                   building_states.contains(pipeline.get())});
        keys.push_back(key);
    }
    const std::vector<size_t> evicted = WorkPolicy::PressureEvictions(
        uses, frame_count.load(std::memory_order_relaxed), critical, evict_max);
    if (evicted.empty()) {
        return;
    }
    for (const size_t index : evicted) {
        if (!keys[index].xfb.Active()) {
            FastGraphicsKey fk;
            std::memcpy(fk.words.data(), &keys[index], sizeof(fk));
            fast_graphics_cache.erase(fk);
        }
        graphics_cache.erase(keys[index]);
    }
    LOG_INFO(Render_Metal,
             "Metal: evicted {} graphics pipelines on memory pressure, {} left{}", evicted.size(),
             graphics_cache.size(),
             critical ? fmt::format(" ({} MiB left to the process; {} pressure signals before "
                                    "passed with more than {} MiB left)",
                                    Common::PlatformEvents::AvailableProcessMemory() >> 20,
                                    pressure_evictions_skipped, left_limit >> 20)
                      : std::string{});
}

void PipelineCache::LoadDiskResources(u64 title_id, std::stop_token stop_loading,
                                      const VideoCore::DiskResourceLoadCallback& callback) {
    OpenArchive(title_id);
    if (title_id == 0 || PipelineFiles::Mode() == 0) {
        return;
    }
    const auto shader_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir);
    {
        std::scoped_lock lock{lifecycle_mutex};
        files.Open(shader_dir / fmt::format("{:016x}", title_id));
        if (!files.IsOpen()) {
            return;
        }
    }
    // A boot build that never finished (Metal killed the process in it) is not tried again at
    // once: this run reads the records only, the next one builds again.
    const bool build = files.BeginBoot();
    if (!build) {
        LOG_WARNING(Render_Metal, "Metal: the last boot build of pipelines did not finish; "
                                  "nothing is built ahead in this run");
    }
    std::unordered_map<GraphicsPipelineKey, std::vector<RenderPipelineDesc>> states;
    if (build) {
        for (const PipelineFiles::StateRecord& record : files.LoadStates()) {
            states[record.key].push_back(record.desc);
        }
    }
    struct {
        std::mutex mutex;
        size_t total{};
        size_t built{};
        size_t graphics{};
        size_t compute{};
        size_t render_states{};
        size_t refused{};
        bool has_loaded{};
    } state;
    size_t unlisted = 0;
    const size_t num_workers = (std::max)(std::thread::hardware_concurrency(), 2U) - 1;
    const u32 apple_family = DeviceAppleFamily(device);
    const bool mesh_shaders = DeviceSupportsMeshShaders(device);
    const auto start = std::chrono::steady_clock::now();
    {
        VideoCommon::StageCache* const shared_stage_cache = &stage_cache;
        StageMslCache* const shared_msl_cache = &msl_cache;
        Common::StatefulThreadWorker<PipelineTranslator> workers{
            build ? num_workers : 0, "MetalPipelines",
            [apple_family, mesh_shaders, shared_stage_cache, shared_msl_cache] {
                return PipelineTranslator{TranslateForIos, apple_family, mesh_shaders,
                                          shared_stage_cache, shared_msl_cache};
            }};
        const auto finish = [&state, &callback] {
            ++state.built;
            if (state.has_loaded && callback) {
                callback(VideoCore::LoadCallbackStage::Build, state.built, state.total);
            }
        };
        const auto queue_compute = [&](const ComputePipelineKey& key,
                                       VideoCommon::FileEnvironment env) {
            {
                std::scoped_lock lock{state.mutex};
                ++state.total;
            }
            workers.QueueWork([this, key, env_ = std::move(env), &state, &finish,
                               &stop_loading](PipelineTranslator* worker) mutable {
                if (stop_loading.stop_requested()) {
                    return;
                }
                std::unique_ptr<ComputePipeline> pipeline;
                Common::RunOnLargeStack([&] { InAutoreleasePool([&] {
                    std::optional<StageProgram> program = worker->Compute(key.unique_hash, env_);
                    if (!program) {
                        return;
                    }
                    pipeline = std::make_unique<ComputePipeline>(key, std::move(*program));
                    pipeline->SetArchive(&archive);
                    static_cast<void>(pipeline->State(device));
                }); });
                std::scoped_lock lock{state.mutex};
                if (pipeline) {
                    compute_cache.insert_or_assign(key, std::move(pipeline));
                    ++state.compute;
                } else {
                    ++state.refused;
                }
                finish();
            });
        };
        static const bool boot_used_only = [] {
            const char* const value = std::getenv("EDEN_NX2_METAL_BOOT_USED_ONLY");
            return value != nullptr && value[0] == '1';
        }();
        const auto mask_disk_key = [](GraphicsPipelineKey& key,
                                      std::span<const VideoCommon::FileEnvironment> envs) {
            std::array<u64, MaxPrograms> masks;
            masks.fill(~u64{0});
            size_t env_idx = 0;
            for (size_t stage = 0; stage < MaxPrograms; ++stage) {
                if (key.unique_hashes[stage] != 0 && env_idx < envs.size()) {
                    masks[stage] = VideoCommon::VertexAttributeMaskOf(envs[env_idx++]);
                }
            }
            key.attribute_types =
                VideoCommon::KeyedAttributeTypes(key.attribute_types, key.unique_hashes, masks);
        };
        const auto load_compute = [&](std::istream& file, VideoCommon::FileEnvironment env) {
            ComputePipelineKey key;
            file.read(reinterpret_cast<char*>(&key), sizeof(key));
            if (!disk_compute.insert(key).second || !build) {
                return;
            }
            if (boot_used_only && !files.BuildAtBoot(key.Hash())) {
                ++unlisted;
                return;
            }
            queue_compute(key, std::move(env));
        };
        const auto load_graphics = [&](std::istream& file,
                                       std::vector<VideoCommon::FileEnvironment> envs) {
            GraphicsPipelineKey orig_key;
            file.read(reinterpret_cast<char*>(&orig_key), sizeof(orig_key));
            GraphicsPipelineKey key = orig_key;
            mask_disk_key(key, envs);
            if (!disk_graphics.insert(key).second || !build || envs.size() > MaxPrograms) {
                return;
            }
            if (boot_used_only && !files.BuildAtBoot(key.Hash()) &&
                !files.BuildAtBoot(orig_key.Hash())) {
                ++unlisted;
                return;
            }
            auto found = states.find(key);
            if (found == states.end() && !(key == orig_key)) {
                found = states.find(orig_key);
            }
            const std::vector<RenderPipelineDesc>* const descs =
                found != states.end() ? &found->second : nullptr;
            {
                std::scoped_lock lock{state.mutex};
                ++state.total;
            }
            workers.QueueWork([this, key, envs_ = std::move(envs), descs, &state, &finish,
                               &stop_loading](PipelineTranslator* worker) mutable {
                if (stop_loading.stop_requested()) {
                    return;
                }
                std::unique_ptr<GraphicsPipeline> pipeline;
                size_t made = 0;
                Common::RunOnLargeStack([&] { InAutoreleasePool([&] {
                    boost::container::static_vector<Shader::Environment*, MaxPrograms> env_ptrs;
                    for (VideoCommon::FileEnvironment& env : envs_) {
                        env_ptrs.push_back(&env);
                    }
                    std::optional<TranslatedPipeline> translated =
                        worker->Graphics(key, {env_ptrs.data(), env_ptrs.size()});
                    if (!translated) {
                        return;
                    }
                    pipeline = std::make_unique<GraphicsPipeline>(
                        key, std::move(translated->vertex), std::move(translated->fragment),
                        std::move(translated->mesh), std::move(translated->tessellation),
                        std::move(translated->native_mesh), std::move(translated->xfb),
                        std::move(translated->geometry));
                    pipeline->SetArchive(&archive);
                    if (!pipeline->BuildFunctions(device)) {
                        return;
                    }
                    MeshEmulation* const mesh = pipeline->Mesh();
                    if (mesh != nullptr && pipeline->Native() == nullptr) {
                        static_cast<void>(pipeline->KernelState(device, mesh->first));
                        if (mesh->has_task) {
                            static_cast<void>(pipeline->KernelState(device, mesh->mesh));
                            static_cast<void>(pipeline->KernelState(device, mesh->distribution));
                        }
                    }
                    if (Tessellation* const tess = pipeline->Tess()) {
                        static_cast<void>(pipeline->KernelState(device, tess->control));
                    }
                    if (descs == nullptr) {
                        return;
                    }
                    for (RenderPipelineDesc desc : *descs) {
                        made += pipeline->RenderState(device, desc) != nullptr ? 1 : 0;
                    }
                }); });
                std::scoped_lock lock{state.mutex};
                if (pipeline) {
                    // The states made from here on are new ones: they go to the states file.
                    pipeline->SetRecorder(&files);
                    GraphicsPipeline* const raw_pipe = pipeline.get();
                    graphics_cache.insert_or_assign(key, std::move(pipeline));
                    if (!key.xfb.Active()) {
                        FastGraphicsKey fk;
                        std::memcpy(fk.words.data(), &key, sizeof(fk));
                        fast_graphics_cache.insert_or_assign(fk, raw_pipe);
                    }
                    ++state.graphics;
                    state.render_states += made;
                } else {
                    ++state.refused;
                }
                finish();
            });
        };
        VideoCommon::LoadPipelines(stop_loading, files.Records(), PipelineFiles::RecordsVersion,
                                   load_compute, load_graphics);
        {
            std::scoped_lock lock{state.mutex};
            if (callback) {
                callback(VideoCore::LoadCallbackStage::Build, 0, state.total);
            }
            state.has_loaded = true;
        }
        workers.WaitForRequests(stop_loading);
    }
    if (!build) {
        return;
    }
    msl_cache.Save();
    archive.Save();
    files.EndBoot();
    const PipelineArchive::Counts counts = archive.Totals();
    LOG_INFO(Render_Metal,
             "Metal: boot pipelines: {} of {} built ({} graphics with {} render states, {} "
             "compute, {} not made) in {:.1f} s on {} threads; {} recorded but not on the used "
             "list; archive {} hits, {} misses",
             state.graphics + state.compute, state.total, state.graphics, state.render_states,
             state.compute, state.refused,
             std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
             num_workers, unlisted, counts.hits, counts.misses);
}

size_t PipelineCache::FastGraphicsKeyHash::operator()(const FastGraphicsKey& k) const noexcept {
    return static_cast<size_t>(
        Common::CityHash64(reinterpret_cast<const char*>(k.words.data()), sizeof(k.words)));
}

bool PipelineCache::IsIndirectResetShader() const {
    constexpr size_t vertex_b =
        static_cast<size_t>(Tegra::Engines::Maxwell3D::Regs::ShaderType::VertexB);
    constexpr u64 reset_key = 0x72fd62555e7196cdULL;
    const auto& info = shader_infos[vertex_b];
    return maxwell3d->regs.IsShaderConfigEnabled(vertex_b) && info != nullptr &&
           info->lowered_native && info->lowered_native->source_size == 128 + 11 * 16 &&
           info->lowered_native->native_program_key == reset_key;
}

std::array<u64, 3> PipelineCache::TakeCounts() noexcept {
    return {std::exchange(graphics_made, 0), std::exchange(compute_made, 0),
            std::exchange(refused, 0)};
}

GraphicsPipeline* PipelineCache::CurrentGraphicsPipeline() {
    building = false;
    if (maxwell3d != last_rasterize_channel ||
        maxwell3d->regs.rasterize_enable != last_rasterize_enable) {
        maxwell3d->dirty.flags[VideoCommon::Dirty::Shaders] = true;
        last_rasterize_channel = maxwell3d;
        last_rasterize_enable = maxwell3d->regs.rasterize_enable;
    }
    if (!RefreshStages(graphics_key.unique_hashes)) {
        current_pipeline = nullptr;
        refusal = "shader programs not in guest memory";
        return nullptr;
    }
    PipelineTranslator::RefreshKey(graphics_key, maxwell3d->regs, DrawTopology(*maxwell3d),
                                   &graphics_key_has_xfb);
    std::array<u64, MaxPrograms> vertex_attribute_masks;
    for (size_t stage = 0; stage < MaxPrograms; ++stage) {
        vertex_attribute_masks[stage] =
            shader_infos[stage] ? shader_infos[stage]->vertex_attribute_mask : ~u64{0};
    }
    graphics_key.attribute_types = VideoCommon::KeyedAttributeTypes(
        graphics_key.attribute_types, graphics_key.unique_hashes, vertex_attribute_masks);
    const u64 current_frame = frame_count.load(std::memory_order_relaxed);
    if (!graphics_key_has_xfb) {
        if (current_pipeline != nullptr && !current_pipeline->HasXfbKey() &&
            std::memcmp(&current_pipeline->Key(), &graphics_key, sizeof(FastGraphicsKey)) == 0) {
            current_pipeline->SetLastUse(current_frame);
            return current_pipeline;
        }
        FastGraphicsKey fast_key;
        std::memcpy(fast_key.words.data(), &graphics_key, sizeof(fast_key));
        if (const auto fast_it = fast_graphics_cache.find(fast_key);
            fast_it != fast_graphics_cache.end()) {
            current_pipeline = fast_it->second;
            if (current_pipeline == nullptr) {
                refusal = NoteRefusal(graphics_key.Hash());
            } else {
                current_pipeline->SetLastUse(current_frame);
                if (!current_pipeline->MarkUsed()) {
                    files.NoteUsed(graphics_key.Hash());
                }
            }
            return current_pipeline;
        }
    } else if (current_pipeline != nullptr && current_pipeline->Key() == graphics_key) {
        current_pipeline->SetLastUse(current_frame);
        return current_pipeline;
    }
    auto it = graphics_cache.find(graphics_key);
    if (it == graphics_cache.end()) {
        std::unique_ptr<GraphicsPipeline> made;
        if (builders) {
            bool pending = false;
            made = BuildInBackground(pending);
            if (pending) {
                current_pipeline = nullptr;
                building = true;
                refusal = "pipeline still building";
                return nullptr;
            }
        } else {
            made = CreateGraphicsPipeline();
        }
        made ? ++graphics_made : ++refused;
        if (made) {
            made->SetArchive(&archive);
            made->SetRecorder(&files);
        }
        it = graphics_cache.emplace(graphics_key, std::move(made)).first;
    }
    current_pipeline = it->second.get();
    if (!graphics_key_has_xfb) {
        FastGraphicsKey fast_key;
        std::memcpy(fast_key.words.data(), &graphics_key, sizeof(fast_key));
        fast_graphics_cache.insert_or_assign(fast_key, current_pipeline);
    }
    if (current_pipeline == nullptr) {
        refusal = NoteRefusal(graphics_key.Hash());
    } else {
        current_pipeline->SetLastUse(current_frame);
        if (!current_pipeline->MarkUsed()) {
            files.NoteUsed(graphics_key.Hash());
        }
    }
    return current_pipeline;
}

ComputePipeline* PipelineCache::CurrentComputePipeline(u64* out_native_key) {
    if (out_native_key != nullptr) {
        *out_native_key = 0;
    }
    const std::shared_ptr<const VideoCommon::ShaderInfo> shader = ComputeShader();
    if (shader == nullptr) {
        current_compute_pipeline = nullptr;
        refusal = "shader programs not in guest memory";
        return nullptr;
    }
    if (out_native_key != nullptr && shader->lowered_native) {
        *out_native_key = shader->lowered_native->native_program_key;
    }
    const auto& qmd = kepler_compute->launch_description;
    const ComputePipelineKey key{
        .unique_hash = shader->unique_hash,
        .shared_memory_size = qmd.shared_alloc,
        .workgroup_size{qmd.block_dim_x, qmd.block_dim_y, qmd.block_dim_z},
    };
    if (current_compute_pipeline != nullptr && current_compute_pipeline->Key() == key) {
        return current_compute_pipeline;
    }
    const auto [it, is_new] = compute_cache.try_emplace(key);
    if (is_new) {
        it->second = CreateComputePipeline(key, shader.get());
        it->second ? ++compute_made : ++refused;
        if (it->second) {
            it->second->SetArchive(&archive);
        }
    }
    current_compute_pipeline = it->second.get();
    if (current_compute_pipeline == nullptr) {
        refusal = NoteRefusal(key.Hash());
    } else if (!current_compute_pipeline->MarkUsed()) {
        files.NoteUsed(key.Hash());
    }
    return current_compute_pipeline;
}

void PipelineCache::StoreRecord(const GraphicsPipelineKey& key,
                                const std::array<VideoCommon::GraphicsEnvironment, 6>& envs) {
    if (!files.IsOpen() || !disk_graphics.insert(key).second) {
        return;
    }
    files.Queue([this, key, envs] {
        boost::container::static_vector<const VideoCommon::GenericEnvironment*, MaxPrograms>
            env_ptrs;
        for (size_t index = 0; index < MaxPrograms; ++index) {
            if (key.unique_hashes[index] != 0) {
                env_ptrs.push_back(&envs[index]);
            }
        }
        VideoCommon::SerializePipeline(key, env_ptrs, files.Records(),
                                       PipelineFiles::RecordsVersion,
                                       translator.ReadProperties());
    });
}

void PipelineCache::Hold(PipelineBuildJob& job) {
    const auto begin = std::chrono::steady_clock::now();
    bool boosted = false;
    const bool here = job.Wait(translator, boosted);
    const u64 waited = NanosecondsSince(begin);
    ++build_stats.held;
    build_stats.held_here += here ? 1 : 0;
    build_stats.boosted += boosted ? 1 : 0;
    build_stats.held_ns += waited;
    build_stats.held_max_ns = (std::max)(build_stats.held_max_ns, waited);
}

std::shared_ptr<const std::vector<u8>> PipelineCache::SnapshotTexturePool() {
    static_assert(sizeof(Tegra::Texture::TICEntry) == VideoCommon::TextureDescriptorBytes);
    const auto& tex_header = maxwell3d->regs.tex_header;
    const std::optional<u64> pool_last =
        VideoCommon::TexturePoolLastAddress(tex_header.Address(), tex_header.limit);
    if (!VideoCommon::CanFlushTexturePool(tex_header.limit) || !pool_last ||
        !gpu_memory->IsWithinGPUAddressRange(*pool_last)) {
        return nullptr;
    }
    const u64 pool_bytes = VideoCommon::TexturePoolBytes(tex_header.limit);
    gpu_memory->FlushRegion(tex_header.Address(), pool_bytes);
    tex_pool_scratch.resize(pool_bytes);
    gpu_memory->ReadBlockUnsafe(tex_header.Address(), tex_pool_scratch.data(), pool_bytes);
    if (!tex_pool_snapshot || *tex_pool_snapshot != tex_pool_scratch) {
        tex_pool_snapshot = std::make_shared<const std::vector<u8>>(tex_pool_scratch);
    }
    return tex_pool_snapshot;
}

std::shared_ptr<PipelineCache::GraphicsBuild> PipelineCache::QueueGraphicsBuild() {
    auto build = std::make_shared<GraphicsBuild>();
    build->key = graphics_key;
    build->queued = std::chrono::steady_clock::now();
    {
        // Snapshots: what the translation reads of the engine and the constant buffers is
        // copied now, as EDEN_NX2_ASYNC_TRANSLATE does on Vulkan.
        GraphicsEnvironments environments;
        GetGraphicsEnvironments(environments, graphics_key.unique_hashes);
        const std::shared_ptr<const std::vector<u8>> tex_pool = SnapshotTexturePool();
        if (!tex_pool) {
            return nullptr;
        }
        for (size_t index = 0; index < MaxPrograms; ++index) {
            if (graphics_key.unique_hashes[index] != 0 &&
                !environments.envs[index].DetachFromLiveState(tex_pool)) {
                return nullptr;
            }
        }
        build->envs = std::move(environments.envs);
    }
    GraphicsBuild* const raw = build.get();
    build->job = std::make_shared<PipelineBuildJob>([this, raw](PipelineTranslator& worker) {
        InAutoreleasePool([&] {
            boost::container::static_vector<Shader::Environment*, MaxPrograms> env_ptrs;
            for (size_t index = 0; index < MaxPrograms; ++index) {
                if (raw->key.unique_hashes[index] != 0) {
                    env_ptrs.push_back(&raw->envs[index]);
                }
            }
            std::optional<TranslatedPipeline> translated;
            try {
                translated = worker.Graphics(raw->key, {env_ptrs.data(), env_ptrs.size()});
            } catch (const VideoCommon::DetachedShaderStateRequired&) {
                raw->needs_live_state = true;
                return;
            }
            if (!translated) {
                raw->cause = worker.Cause();
                return;
            }
            auto pipeline = std::make_unique<GraphicsPipeline>(
                raw->key, std::move(translated->vertex), std::move(translated->fragment),
                std::move(translated->mesh), std::move(translated->tessellation),
                std::move(translated->native_mesh), std::move(translated->xfb),
                std::move(translated->geometry));
            pipeline->SetArchive(&archive);
            if (pipeline->BuildFunctions(device)) {
                MeshEmulation* const mesh = pipeline->Mesh();
                if (mesh != nullptr && pipeline->Native() == nullptr) {
                    static_cast<void>(pipeline->KernelState(device, mesh->first));
                    if (mesh->has_task) {
                        static_cast<void>(pipeline->KernelState(device, mesh->mesh));
                        static_cast<void>(pipeline->KernelState(device, mesh->distribution));
                    }
                }
                if (Tessellation* const tess = pipeline->Tess()) {
                    static_cast<void>(pipeline->KernelState(device, tess->control));
                }
            }
            raw->pipeline = std::move(pipeline);
        });
    });
    builders->QueueWork([build](PipelineTranslator* worker) { build->job->Run(*worker); });
    graphics_builds.insert_or_assign(graphics_key, build);
    ++build_stats.queued;
    return build;
}

std::unique_ptr<GraphicsPipeline> PipelineCache::AdoptBuild(GraphicsBuild& build, bool& retry) {
    retry = false;
    if (build.needs_live_state) {
        retry = true;
        return nullptr;
    }
    ++build_stats.adopted;
    const u64 ready = NanosecondsSince(build.queued);
    build_stats.ready_ns += ready;
    build_stats.ready_max_ns = (std::max)(build_stats.ready_max_ns, ready);
    if (!build.pipeline) {
        refusal_causes.try_emplace(build.key.Hash(),
                                   build.cause.empty() ? "pipeline not made" : build.cause);
        return nullptr;
    }
    for (VideoCommon::GraphicsEnvironment& env : build.envs) {
        env.ReleaseDetachedSnapshots();
    }
    StoreRecord(build.key, build.envs);
    return std::move(build.pipeline);
}

std::unique_ptr<GraphicsPipeline> PipelineCache::BuildInBackground(bool& pending) {
    pending = false;
    std::shared_ptr<GraphicsBuild> build;
    if (const auto found = graphics_builds.find(graphics_key); found != graphics_builds.end()) {
        build = found->second;
    } else {
        build = QueueGraphicsBuild();
        if (!build) {
            return CreateGraphicsPipeline();
        }
    }
    if (!build->job->IsDone()) {
        if (MayBeSkipped()) {
            ++build_stats.skipped;
            pending = true;
            return nullptr;
        }
        Hold(*build->job);
    }
    graphics_builds.erase(graphics_key);
    bool retry = false;
    std::unique_ptr<GraphicsPipeline> pipeline = AdoptBuild(*build, retry);
    if (!retry) {
        return pipeline;
    }
    ++build_stats.stale;
    return CreateGraphicsPipeline();
}

void* PipelineCache::RenderState(GraphicsPipeline& pipeline, RenderPipelineDesc& desc,
                                 bool& building_state, u32 reducing) {
    building_state = false;
    static const bool async_states = [] {
        const char* const value = std::getenv("EDEN_NX2_METAL_ASYNC_STATES");
        return value != nullptr && value[0] == '1';
    }();
    if (!builders) {
        return pipeline.RenderState(device, desc, reducing);
    }
    const u64 hash = pipeline.StateHash(desc, reducing);
    if (const std::optional<void*> found = pipeline.FindState(hash)) {
        return *found;
    }
    const std::pair<const GraphicsPipeline*, u64> state_key{&pipeline, hash};
    auto it = state_builds.find(state_key);
    if (it == state_builds.end()) {
        if (!async_states || !MayBeSkipped()) {
            // Nothing queued and the draw waits: built here as before.
            return pipeline.RenderState(device, desc, reducing);
        }
        auto build = std::make_shared<StateBuild>();
        build->desc = desc;
        build->native = pipeline.NativeFunctions(reducing);
        build->vertex_immutable =
            desc.expand != 0 && pipeline.Xfb() && pipeline.Xfb()->expand
                ? 0U
                : pipeline.Vertex().immutable_buffer_mask;
        build->fragment_immutable = pipeline.Fragment().immutable_buffer_mask;
        StateBuild* const raw = build.get();
        build->job = std::make_shared<PipelineBuildJob>([this, raw](PipelineTranslator&) {
            InAutoreleasePool([&] {
                raw->state = raw->native ? CreateMeshRenderPipelineState(device, raw->desc,
                                                                         *raw->native, raw->error,
                                                                         &archive)
                                         : CreateRenderPipelineState(device, raw->desc,
                                                                     raw->error, &archive,
                                                                     raw->vertex_immutable,
                                                                     raw->fragment_immutable);
            });
        });
        builders->QueueWork([build](PipelineTranslator* worker) { build->job->Run(*worker); });
        it = state_builds.emplace(state_key, std::move(build)).first;
        ++build_stats.states_queued;
    }
    if (!it->second->job->IsDone()) {
        if (MayBeSkipped()) {
            ++build_stats.skipped;
            building_state = true;
            return nullptr;
        }
        Hold(*it->second->job);
    }
    const std::shared_ptr<StateBuild> build = std::move(it->second);
    state_builds.erase(it);
    return pipeline.AdoptState(hash, build->desc, std::move(build->state), build->error,
                               build->native.has_value());
}

void PipelineCache::RunReducingBuild(ReducingBuild& build) const {
    build.library = SharedLibrary(device, build.msl, build.error);
    build.function = build.library ? CreateFunction(build.library.Get(), build.entry_point)
                                   : Object{};
    if (!build.library) {
        DumpRefusedProgram(build.msl, build.error);
    }
    std::string{}.swap(build.msl);
}

void* PipelineCache::AdoptReducing(StageProgram& program, ReducingBuild& build) {
    if (build.function) {
        program.reducing_library = std::move(build.library);
        program.reducing_function = std::move(build.function);
        ++reducing_built;
        return program.reducing_function.Get();
    }
    program.reducing_failed = true;
    ++reducing_refused;
    static std::atomic<u32> logged{};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        LOG_WARNING(Render_Metal,
                    "Metal: {:016x} with its sampler reduction rewrite refused ({}); drawn "
                    "without it",
                    build.program_hash, build.error);
    }
    return nullptr;
}

void* PipelineCache::ReducingFunction(GraphicsPipeline& pipeline, StageProgram& program,
                                      bool& building_variant) {
    building_variant = false;
    if (program.reducing_function) {
        return program.reducing_function.Get();
    }
    if (!program.reduction_variants || program.reducing_failed) {
        return nullptr;
    }
    const auto make_build = [&] {
        auto build = std::make_shared<ReducingBuild>();
        build->pipeline = &pipeline;
        // The plain function was built: the rewritten MSL is not read again but here.
        build->msl = PipelineFiles::Mode() != 0 ? std::move(program.msl) : program.msl;
        build->entry_point = program.entry_point;
        build->program_hash =
            pipeline.Key().unique_hashes[&program == &pipeline.Vertex() ? 1 : 5];
        return build;
    };
    auto it = reducing_builds.find(&program);
    if (it == reducing_builds.end()) {
        if (!builders || !MayBeSkipped()) {
            // Nothing queued and the draw waits: built here.
            const std::shared_ptr<ReducingBuild> build = make_build();
            InAutoreleasePool([&] { RunReducingBuild(*build); });
            return AdoptReducing(program, *build);
        }
        std::shared_ptr<ReducingBuild> build = make_build();
        ReducingBuild* const raw = build.get();
        build->job = std::make_shared<PipelineBuildJob>([this, raw](PipelineTranslator&) {
            InAutoreleasePool([&] { RunReducingBuild(*raw); });
        });
        builders->QueueWork([build](PipelineTranslator* worker) { build->job->Run(*worker); });
        it = reducing_builds.emplace(&program, std::move(build)).first;
        ++reducing_queued;
    }
    if (!it->second->job->IsDone()) {
        if (MayBeSkipped()) {
            ++build_stats.skipped;
            building_variant = true;
            return nullptr;
        }
        Hold(*it->second->job);
    }
    const std::shared_ptr<ReducingBuild> build = std::move(it->second);
    reducing_builds.erase(it);
    return AdoptReducing(program, *build);
}

std::string PipelineCache::TakeBuildLine() {
    const BuildStats stats = std::exchange(build_stats, BuildStats{});
    if (stats.queued + stats.states_queued + stats.held + stats.skipped == 0) {
        return {};
    }
    const auto ms = [](u64 ns) { return static_cast<f64>(ns) / 1e6; };
    return fmt::format(
        "{} pipelines and {} render states queued, {} adopted (ready after {:.0f} ms on average, "
        "{:.0f} max), {} stale; draws skipped {}, held {} for {:.0f} ms, max {:.0f} ({} built by "
        "the waiting thread, {} builders lent its QoS); {} building",
        stats.queued, stats.states_queued, stats.adopted,
        stats.adopted != 0 ? ms(stats.ready_ns) / static_cast<f64>(stats.adopted) : 0.0,
        ms(stats.ready_max_ns), stats.stale, stats.skipped, stats.held, ms(stats.held_ns),
        ms(stats.held_max_ns), stats.held_here, stats.boosted,
        graphics_builds.size() + state_builds.size());
}

std::unique_ptr<GraphicsPipeline> PipelineCache::CreateGraphicsPipeline() {
    GraphicsEnvironments environments;
    GetGraphicsEnvironments(environments, graphics_key.unique_hashes);
    std::optional<TranslatedPipeline> translated =
        translator.Graphics(graphics_key, environments.Span());
    if (!translated) {
        return nullptr;
    }
    StoreRecord(graphics_key, environments.envs);
    return std::make_unique<GraphicsPipeline>(
        graphics_key, std::move(translated->vertex), std::move(translated->fragment),
        std::move(translated->mesh), std::move(translated->tessellation),
        std::move(translated->native_mesh), std::move(translated->xfb),
                std::move(translated->geometry));
}

std::unique_ptr<ComputePipeline> PipelineCache::CreateComputePipeline(
    const ComputePipelineKey& key, const VideoCommon::ShaderInfo* shader) {
    const GPUVAddr program_base = kepler_compute->regs.code_loc.Address();
    const auto& qmd = kepler_compute->launch_description;
    ComputeEnvironment env{*kepler_compute, *gpu_memory, program_base, qmd.program_start,
                           shader->lowered_native};
    env.SetCachedSize(shader->size_bytes);
    std::optional<StageProgram> program = translator.Compute(key.unique_hash, env);
    if (!program) {
        return nullptr;
    }
    if (files.IsOpen() && disk_compute.insert(key).second) {
        files.Queue([this, key, stored = std::move(env)] {
            VideoCommon::SerializePipeline(
                key, std::array<const VideoCommon::GenericEnvironment*, 1>{&stored},
                files.Records(), PipelineFiles::RecordsVersion, translator.ReadProperties());
        });
    }
    return std::make_unique<ComputePipeline>(key, std::move(*program));
}

} // namespace Metal
