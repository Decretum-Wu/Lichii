// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The SPIR-V an earlier build finished, and when it can stand in for this build's.

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/shader_cache_v2/cache_format.h"
#include "video_core/shader_cache_v2/finished_shaders.h"
#include "video_core/shader_cache_v2/shader_interface.h"

namespace {

using namespace std::chrono_literals;
using namespace Shader;
namespace V2 = VideoCommon::ShaderCacheV2;
using V2::FinishedShaders;
using Match = FinishedShaders::Match;

struct Emitted {
    std::vector<u32> spirv;
    Info info;
};

/// How a fragment shader differs from the plain one
struct Variant {
    bool other_math{};           ///< The color is computed in another way
    bool inverted_factor{};      ///< The host's down factor is divided by
    bool swapped_scale_bits{};   ///< Asks for the image's scale where it asked for the texture's
    bool other_format{};         ///< The storage image has another format
    bool other_binding{};        ///< Bindings begin one later
    bool second_texture{};
    bool demotes{};              ///< Needs another capability
};

Profile TestProfile() {
    Profile profile{};
    profile.supported_spirv = 0x00010400;
    profile.unified_descriptor_binding = true;
    profile.support_typeless_image_loads = true;
    profile.support_demote_to_helper_invocation = true;
    return profile;
}

Emitted Emit(IR::Program& program, u32 first_binding = 0) {
    Backend::Bindings bindings;
    bindings.unified = first_binding;
    Emitted emitted;
    emitted.spirv =
        Backend::SPIRV::EmitSPIRV(TestProfile(), RuntimeInfo{}, program, bindings);
    emitted.info = program.info;
    return emitted;
}

void SetBlocks(IR::Program& program, IR::Block& block) {
    program.blocks.push_back(&block);
    program.post_order_blocks.push_back(&block);
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
}

/// Takes the value the pass that binds textures would give the instruction just added
IR::Value Bound(IR::Block& block, IR::Opcode opcode) {
    block.back().ReplaceOpcode(opcode);
    return IR::Value{&block.back()};
}

/// Samples a texture at the pixel's position, scaled as the host says, and adds an image's texel
Emitted Fragment(const Variant& variant = {}) {
    ObjectPool<IR::Inst> pool{256};
    IR::Block block{pool};
    IR::Program program{};
    program.stage = Stage::Fragment;
    Info& info = program.info;
    info.loads.Set(IR::Attribute::PositionX);
    info.loads.Set(IR::Attribute::PositionY);
    info.stores_frag_color[0] = true;
    info.frag_color_components[0] = 0xf;
    info.uses_rescaling_uniform = true;
    info.uses_demote_to_helper_invocation = variant.demotes;
    const u32 textures = variant.second_texture ? 2 : 1;
    for (u32 index = 0; index < textures; ++index) {
        info.texture_descriptors.push_back({.type = TextureType::Color2D,
                                            .is_depth = false,
                                            .is_multisample = false,
                                            .is_integer = false,
                                            .has_secondary = false,
                                            .cbuf_index = 0,
                                            .cbuf_offset = 8 + index * 4,
                                            .shift_left = 0,
                                            .secondary_cbuf_index = 0,
                                            .secondary_cbuf_offset = 0,
                                            .secondary_shift_left = 0,
                                            .count = 1,
                                            .size_shift = 2});
    }
    const ImageFormat format = variant.other_format ? ImageFormat::R16_UINT : ImageFormat::R32_UINT;
    info.image_descriptors.push_back({.type = TextureType::Color2D,
                                      .format = format,
                                      .is_written = false,
                                      .is_read = true,
                                      .is_integer = true,
                                      .cbuf_index = 0,
                                      .cbuf_offset = 32,
                                      .count = 1,
                                      .size_shift = 2});
    SetBlocks(program, block);

    IR::IREmitter ir{block};
    const IR::F32 x{ir.GetAttribute(IR::Attribute::PositionX)};
    const IR::F32 y{ir.GetAttribute(IR::Attribute::PositionY)};
    const IR::U1 scaled{variant.swapped_scale_bits ? ir.IsImageScaled(ir.Imm32(0U))
                                                   : ir.IsTextureScaled(ir.Imm32(0U))};
    IR::F32 factor{ir.ResolutionDownFactor()};
    if (variant.inverted_factor) {
        factor = ir.FPRecip(factor);
    }
    const IR::F32 scale{ir.Select(scaled, ir.Imm32(1.0f), factor)};
    const IR::Value coords{ir.CompositeConstruct(ir.FPMul(x, scale), ir.FPMul(y, scale))};
    IR::TextureInstInfo texture{};
    texture.type.Assign(TextureType::Color2D);
    (void)ir.ImageSampleImplicitLod(ir.Imm32(0U), coords, IR::F32{}, IR::Value{}, IR::F32{},
                                    texture);
    const IR::Value color{Bound(block, IR::Opcode::ImageSampleImplicitLod)};
    IR::TextureInstInfo image{};
    image.type.Assign(TextureType::Color2D);
    image.image_format.Assign(format);
    (void)ir.ImageRead(ir.Imm32(0U),
                       ir.CompositeConstruct(ir.ConvertFToU(32, x), ir.ConvertFToU(32, y)), image);
    const IR::Value texel{Bound(block, IR::Opcode::ImageRead)};
    const IR::F32 added{ir.ConvertUToF(32, 32, IR::U32{ir.CompositeExtract(texel, 0)})};
    for (u32 component = 0; component < 4; ++component) {
        const IR::F32 sampled{ir.CompositeExtract(color, component)};
        ir.SetFragColor(0, component,
                        variant.other_math ? IR::F32{ir.FPMax(sampled, added)}
                                           : IR::F32{ir.FPAdd(sampled, added)});
    }
    return Emit(program, variant.other_binding ? 1 : 0);
}

/// Passes an attribute on, divided by the render area the host gives
Emitted Vertex() {
    ObjectPool<IR::Inst> pool{256};
    IR::Block block{pool};
    IR::Program program{};
    program.stage = Stage::VertexB;
    Info& info = program.info;
    for (u32 component = 0; component < 4; ++component) {
        info.loads.Set(IR::Attribute::Generic0X + component);
        info.stores.Set(IR::Attribute::PositionX + component);
    }
    info.uses_render_area = true;
    SetBlocks(program, block);
    IR::IREmitter ir{block};
    const std::array divisors{ir.RenderAreaWidth(), ir.RenderAreaHeight(), ir.Imm32(1.0f),
                              ir.Imm32(1.0f)};
    for (u32 component = 0; component < 4; ++component) {
        const IR::F32 value{ir.GetAttribute(IR::Attribute::Generic0X + component)};
        ir.SetAttribute(IR::Attribute::PositionX + component,
                        ir.FPMul(value, ir.FPRecip(divisors[component])), ir.Imm32(0U));
    }
    return Emit(program);
}

/// Copies a constant buffer word to a storage buffer, and a texel to an image
Emitted Compute() {
    ObjectPool<IR::Inst> pool{256};
    IR::Block block{pool};
    IR::Program program{};
    program.stage = Stage::Compute;
    program.workgroup_size = {8, 8, 1};
    Info& info = program.info;
    info.uses_workgroup_id = true;
    info.constant_buffer_mask = 1;
    info.constant_buffer_used_sizes[0] = 64;
    info.constant_buffer_descriptors.push_back({.index = 0, .count = 1});
    info.used_constant_buffer_types = IR::Type::U32;
    info.used_storage_buffer_types = IR::Type::U32;
    info.storage_buffers_descriptors.push_back(
        {.cbuf_index = 0, .cbuf_offset = 16, .count = 1, .is_written = true});
    info.image_descriptors.push_back({.type = TextureType::Color2D,
                                      .format = ImageFormat::R32_UINT,
                                      .is_written = true,
                                      .is_read = false,
                                      .is_integer = true,
                                      .cbuf_index = 0,
                                      .cbuf_offset = 32,
                                      .count = 1,
                                      .size_shift = 2});
    SetBlocks(program, block);
    IR::IREmitter ir{block};
    const IR::U32 word{ir.GetCbuf(ir.Imm32(0U), ir.Imm32(4U))};
    const IR::U32 group{ir.WorkgroupIdX()};
    block.AppendNewInst(IR::Opcode::WriteStorage32,
                        {ir.Imm32(0U), ir.ShiftLeftLogical(group, ir.Imm32(2U)), word});
    IR::TextureInstInfo image{};
    image.type.Assign(TextureType::Color2D);
    image.image_format.Assign(ImageFormat::R32_UINT);
    ir.ImageWrite(ir.Imm32(0U), ir.CompositeConstruct(group, group),
                  ir.CompositeConstruct(word, word, word, word), image);
    (void)Bound(block, IR::Opcode::ImageWrite);
    return Emit(program);
}

bool StandsIn(const Emitted& older, const Emitted& now) {
    const auto old_interface = V2::ReadShaderInterface(older.spirv);
    const auto new_interface = V2::ReadShaderInterface(now.spirv);
    REQUIRE(old_interface.has_value());
    REQUIRE(new_interface.has_value());
    return V2::CanStandIn(*old_interface, *new_interface);
}

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("lichii-finished-shaders-" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

V2::DriverBlobOptions TestOptions() {
    V2::DriverBlobOptions options = FinishedShaders::DefaultOptions();
    options.writer = {.idle = 1ms, .interval = 5ms, .lock_wait = 5ms, .retry = 5ms};
    return options;
}

constexpr V2::DeviceIdentity Device{.vendor_id = 0x10de, .device_id = 1, .driver_id = 4,
                                    .driver_version = 7};
constexpr u64 TestSettings = 0x1234;
constexpr u64 Pipeline = 0xabc;
const V2::FinishedKey Key = V2::MakeFinishedKey(false, Pipeline, 5);

/// One session of the emulator over the file
struct Session {
    explicit Session(const TempDir& dir, u64 settings = TestSettings,
                     const V2::DeviceIdentity& device = Device)
        : store{dir.path / V2::FinishedFileName, device, settings, TestOptions()} {}

    FinishedShaders::Found Find(const Emitted& vertex, const Emitted& fragment,
                                V2::FinishedKey key = Key) {
        return store.Find(key, Stages(vertex, fragment));
    }
    void Store(const Emitted& vertex, const Emitted& fragment, V2::FinishedKey key = Key) {
        store.Store(key, Stages(vertex, fragment));
    }
    static std::array<V2::FinishedStage, 2> Stages(const Emitted& vertex,
                                                   const Emitted& fragment) {
        return {V2::FinishedStage{0, vertex.spirv, &vertex.info},
                V2::FinishedStage{4, fragment.spirv, &fragment.info}};
    }

    FinishedShaders store;
};

} // Anonymous namespace

TEST_CASE("Finished shaders: a changed shader keeps its interface", "[video_core][finished]") {
    const Emitted plain = Fragment();
    const Emitted changed = Fragment({.other_math = true});
    REQUIRE(plain.spirv != changed.spirv);
    CHECK(StandsIn(plain, plain));
    CHECK(StandsIn(plain, changed));
    CHECK(StandsIn(changed, plain));
}

TEST_CASE("Finished shaders: a shader that asks something else of the host doesn't stand in",
          "[video_core][finished]") {
    const Emitted plain = Fragment();
    CHECK_FALSE(StandsIn(plain, Fragment({.inverted_factor = true})));
    CHECK_FALSE(StandsIn(plain, Fragment({.swapped_scale_bits = true})));
    CHECK_FALSE(StandsIn(plain, Fragment({.other_format = true})));
    CHECK_FALSE(StandsIn(plain, Fragment({.other_binding = true})));
    CHECK_FALSE(StandsIn(plain, Fragment({.second_texture = true})));
    CHECK_FALSE(StandsIn(plain, Vertex()));
}

TEST_CASE("Finished shaders: a shader needs no feature the new one lacks",
          "[video_core][finished]") {
    const Emitted plain = Fragment();
    const Emitted demotes = Fragment({.demotes = true});
    CHECK(StandsIn(plain, demotes));
    CHECK_FALSE(StandsIn(demotes, plain));
}

TEST_CASE("Finished shaders: damaged SPIR-V has no interface", "[video_core][finished]") {
    const Emitted plain = Fragment();
    CHECK_FALSE(V2::ReadShaderInterface({}).has_value());
    for (size_t size = 0; size < plain.spirv.size(); ++size) {
        (void)V2::ReadShaderInterface(std::span{plain.spirv}.first(size));
    }
    // Any word changed in any way: never a crash
    for (size_t index = 0; index < plain.spirv.size(); ++index) {
        for (const u32 word : {0U, ~0U, plain.spirv[index] + 1, plain.spirv[index] ^ 0x10000}) {
            std::vector<u32> damaged = plain.spirv;
            damaged[index] = word;
            (void)V2::ReadShaderInterface(damaged);
        }
    }
}

TEST_CASE("Finished shaders: the description leaves out what isn't set",
          "[video_core][finished]") {
    Info info = Fragment().info;
    const u64 hash = V2::DescriptionHash(info);
    CHECK(V2::DescriptionHash(Fragment().info) == hash);
    info.uses_cooperative_matrix = true; // Set by the backend after the host read it
    CHECK(V2::DescriptionHash(info) == hash);
    Info handle = info;
    handle.texture_descriptors[0].cbuf_offset += 4;
    CHECK(V2::DescriptionHash(handle) != hash);
    Info legacy = info;
    legacy.legacy_stores_mapping[IR::Attribute::FogCoordinate] = IR::Attribute::Generic1X;
    CHECK(V2::DescriptionHash(legacy) != hash);
    Info reads = info;
    reads.image_descriptors[0].read_format = TexturePixelFormat::A8B8G8R8_UNORM;
    CHECK(V2::DescriptionHash(reads) != hash);
    Info loads = info;
    loads.loads.Set(IR::Attribute::Generic3X);
    CHECK(V2::DescriptionHash(loads) != hash);
}

TEST_CASE("Finished shaders: the same shader is found again", "[video_core][finished]") {
    const TempDir dir;
    const Emitted vertex = Vertex();
    const Emitted fragment = Fragment();
    {
        Session session{dir};
        CHECK(session.Find(vertex, fragment).match == Match::None);
        session.Store(vertex, fragment);
    }
    const auto size = std::filesystem::file_size(dir.path / V2::FinishedFileName);
    {
        Session session{dir};
        CHECK(session.Find(vertex, fragment).match == Match::Same);
        session.Store(vertex, fragment); // Nothing new to write
        CHECK(session.store.GetCounts().stored == 0);
    }
    CHECK(std::filesystem::file_size(dir.path / V2::FinishedFileName) == size);
    // Another capture, other settings, another driver
    CHECK(Session{dir}.Find(vertex, fragment, V2::MakeFinishedKey(false, Pipeline, 6)).match ==
          Match::None);
    CHECK(Session{dir, TestSettings + 1}.Find(vertex, fragment).match == Match::None);
    V2::DeviceIdentity driver = Device;
    ++driver.driver_version;
    CHECK(Session{dir, TestSettings, driver}.Find(vertex, fragment).match == Match::None);
}

TEST_CASE("Finished shaders: an update starts with the older shader until the new one is done",
          "[video_core][finished]") {
    const TempDir dir;
    const Emitted vertex = Vertex();
    const Emitted before = Fragment();
    const Emitted after = Fragment({.other_math = true});
    {
        Session session{dir};
        session.Store(vertex, before);
    }
    // However often the game closes before the driver finished the new one
    for (int boot = 0; boot < 3; ++boot) {
        Session session{dir};
        const auto found = session.Find(vertex, after);
        REQUIRE(found.match == Match::Older);
        REQUIRE(found.older.size() == 2);
        CHECK(found.older[0] == vertex.spirv);
        CHECK(found.older[1] == before.spirv);
    }
    {
        Session session{dir};
        REQUIRE(session.Find(vertex, after).match == Match::Older);
        session.Store(vertex, after);
    }
    Session session{dir};
    CHECK(session.Find(vertex, after).match == Match::Same);
}

TEST_CASE("Finished shaders: the older shader stays until the driver's cache is saved",
          "[video_core][finished]") {
    const TempDir dir;
    const Emitted vertex = Vertex();
    const Emitted before = Fragment();
    const Emitted after = Fragment({.other_math = true});
    const V2::FinishedKey other = V2::MakeFinishedKey(false, Pipeline + 1, 5);
    {
        Session session{dir};
        session.Store(vertex, before);
        session.Store(vertex, before, other);
    }
    {
        Session session{dir};
        REQUIRE(session.Find(vertex, after).match == Match::Older);
        REQUIRE(session.Find(vertex, after, other).match == Match::Older);
        CHECK(session.store.GetCounts().Left() == 2);
        session.store.StoreReplacement(Key, Session::Stages(vertex, after), true);
        const size_t saved = session.store.WaitingForSave();
        CHECK(saved == 1);
        session.store.StoreReplacement(other, Session::Stages(vertex, after), true);
        CHECK(session.store.GetCounts().Left() == 0);
        session.store.StoreSaved(saved); // What was finished after the save began isn't in it
        CHECK(session.store.WaitingForSave() == 1);
    }
    Session session{dir};
    CHECK(session.Find(vertex, after).match == Match::Same);
    CHECK(session.Find(vertex, after, other).match == Match::Older);
}

TEST_CASE("Finished shaders: no older shader where the driver would compile it again too",
          "[video_core][finished]") {
    const TempDir dir;
    const Emitted vertex = Vertex();
    const Emitted before = Fragment();
    {
        Session session{dir};
        session.Store(vertex, before);
    }
    Session session{dir};
    session.store.DriverLostResults();
    CHECK(session.Find(vertex, before).match == Match::Same);
    CHECK(session.Find(vertex, Fragment({.other_math = true})).match == Match::None);
}

TEST_CASE("Finished shaders: an unsafe older shader is never given", "[video_core][finished]") {
    const TempDir dir;
    const Emitted vertex = Vertex();
    {
        Session session{dir};
        session.Store(vertex, Fragment());
    }
    Session session{dir};
    CHECK(session.Find(vertex, Fragment({.inverted_factor = true})).match == Match::None);
    CHECK(session.Find(vertex, Fragment({.other_format = true})).match == Match::None);
    // The SPIR-V agrees, but the host would look for the texture's handle elsewhere
    Emitted moved = Fragment({.other_math = true});
    CHECK(session.Find(vertex, moved).match == Match::Older);
    moved.info.texture_descriptors[0].cbuf_offset += 4;
    CHECK(session.Find(vertex, moved).match == Match::None);
    CHECK(session.store.GetCounts().unsafe == 3);
}

TEST_CASE("Finished shaders: a damaged file gives nothing wrong", "[video_core][finished]") {
    const TempDir dir;
    const auto file = dir.path / V2::FinishedFileName;
    const Emitted vertex = Vertex();
    const Emitted before = Fragment();
    const Emitted after = Fragment({.other_math = true});
    {
        Session session{dir};
        session.Store(vertex, before);
    }
    std::vector<char> bytes;
    {
        std::ifstream stream{file, std::ios::binary};
        bytes.assign(std::istreambuf_iterator<char>{stream}, {});
    }
    for (size_t at = 0; at < bytes.size(); at += 37) {
        for (const bool cut : {false, true}) {
            std::vector<char> damaged = bytes;
            if (cut) {
                damaged.resize(at);
            } else {
                damaged[at] = static_cast<char>(damaged[at] ^ 0x5a);
            }
            std::ofstream{file, std::ios::binary | std::ios::trunc}.write(
                damaged.data(), static_cast<std::streamsize>(damaged.size()));
            Session session{dir};
            const auto found = session.Find(vertex, after);
            if (found.match == Match::Older) {
                CHECK(found.older[1] == before.spirv);
            } else {
                CHECK(found.match == Match::None);
            }
        }
    }
}

TEST_CASE("Finished shaders: a pipeline moved to another key keeps its shaders",
          "[video_core][finished]") {
    const TempDir dir;
    const Emitted vertex = Vertex();
    const Emitted before = Fragment();
    const Emitted after = Fragment({.other_math = true});
    const V2::FinishedKey moved = V2::MakeFinishedKey(false, 0xdef, 5);
    {
        Session session{dir};
        session.Store(vertex, before);
    }
    {
        Session session{dir};
        session.store.Move(Key, moved);
        CHECK(session.Find(vertex, after, moved).match == Match::Older);
    }
    {
        Session session{dir};
        CHECK(session.Find(vertex, after, moved).match == Match::Older);
        session.store.Move(Key, moved);
        session.Store(vertex, after, moved);
    }
    Session session{dir};
    CHECK(session.Find(vertex, after, moved).match == Match::Same);
}

// What the host puts into push constants, buffers, images and vertex inputs, as the shaders read
// it. When this fails, a shader reads something of the host's in another way. If a shader of the
// build before would misread what this build gives it, raise HostValueMeanings. Then put the new
// hash here.
TEST_CASE("Finished shaders: what the host gives a shader", "[video_core][finished]") {
    std::vector<u64> hashes;
    for (const Emitted& shader : {Vertex(), Fragment(), Compute()}) {
        const auto interface_ =
            V2::ReadShaderInterface(shader.spirv, V2::FollowedValues::EveryInput);
        REQUIRE(interface_.has_value());
        hashes.push_back(interface_->declared);
        hashes.push_back(interface_->host_values);
    }
    const u64 hash = V2::Hash64(
        {reinterpret_cast<const u8*>(hashes.data()), hashes.size() * sizeof(u64)});
    CHECK(V2::HostValueMeanings == 1);
    CHECK(hash == 0x10aa3b541aa7d9d0);
}
