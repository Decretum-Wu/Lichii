// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <map>
#include <unordered_map>
#include <utility>

#define SPV_ENABLE_UTILITY_CODE
#include <spirv/unified1/spirv.hpp11>

#include "video_core/shader_cache_v2/cache_format.h"
#include "video_core/shader_cache_v2/shader_interface.h"

namespace VideoCommon::ShaderCacheV2 {
namespace {

constexpr size_t HeaderWords = 5;
constexpr u32 MaxIds = 1u << 22;
constexpr u32 MaxTypeDepth = 32;
constexpr u64 OtherValue = 0x6f74686572; ///< Operand the comparison doesn't look into

struct Instruction {
    spv::Op op;
    std::span<const u32> operands; ///< Every word after the first
};

u64 HashWords(std::span<const u64> words) {
    return Hash64({reinterpret_cast<const u8*>(words.data()), words.size_bytes()});
}

/// Decorations the host never sees: they change only how the shader runs.
bool IsInternal(spv::Decoration decoration) {
    switch (decoration) {
    case spv::Decoration::RelaxedPrecision:
    case spv::Decoration::Invariant:
    case spv::Decoration::Restrict:
    case spv::Decoration::Aliased:
    case spv::Decoration::Volatile:
    case spv::Decoration::Coherent:
    case spv::Decoration::NonWritable:
    case spv::Decoration::NonReadable:
    case spv::Decoration::NoContraction:
    case spv::Decoration::NonUniform:
        return true;
    default:
        return false;
    }
}

bool IsInterface(spv::StorageClass storage) {
    return storage != spv::StorageClass::Function && storage != spv::StorageClass::Private &&
           storage != spv::StorageClass::Workgroup;
}

/// Instructions whose result is a value computed from their operands alone
bool IsComputation(spv::Op op) {
    const auto between = [op](spv::Op first, spv::Op last) { return op >= first && op <= last; };
    return op == spv::Op::OpExtInst || op == spv::Op::OpCopyObject ||
           op == spv::Op::OpAccessChain || op == spv::Op::OpInBoundsAccessChain ||
           op == spv::Op::OpLoad || op == spv::Op::OpSampledImage || op == spv::Op::OpImage ||
           between(spv::Op::OpVectorExtractDynamic, spv::Op::OpCompositeInsert) ||
           between(spv::Op::OpConvertFToU, spv::Op::OpBitcast) ||
           between(spv::Op::OpSNegate, spv::Op::OpSMulExtended) ||
           between(spv::Op::OpAny, spv::Op::OpFUnordGreaterThanEqual) ||
           between(spv::Op::OpShiftRightLogical, spv::Op::OpBitCount);
}

/// How many operands after the result are ids. The rest are literals.
size_t IdOperands(spv::Op op, std::span<const u32> operands) {
    switch (op) {
    case spv::Op::OpLoad:
    case spv::Op::OpCompositeExtract:
    case spv::Op::OpSwitch:
        return 1;
    case spv::Op::OpStore:
    case spv::Op::OpCompositeInsert:
    case spv::Op::OpVectorShuffle:
    case spv::Op::OpCopyMemory:
    case spv::Op::OpImageSampleImplicitLod:
    case spv::Op::OpImageSampleExplicitLod:
    case spv::Op::OpImageSampleProjImplicitLod:
    case spv::Op::OpImageSampleProjExplicitLod:
    case spv::Op::OpImageFetch:
    case spv::Op::OpImageRead:
    case spv::Op::OpImageSparseFetch:
    case spv::Op::OpImageSparseRead:
    case spv::Op::OpImageSparseSampleImplicitLod:
    case spv::Op::OpImageSparseSampleExplicitLod:
        return 2;
    case spv::Op::OpBranchConditional:
    case spv::Op::OpImageWrite:
    case spv::Op::OpImageGather:
    case spv::Op::OpImageDrefGather:
    case spv::Op::OpImageSparseGather:
    case spv::Op::OpImageSparseDrefGather:
    case spv::Op::OpImageSampleDrefImplicitLod:
    case spv::Op::OpImageSampleDrefExplicitLod:
    case spv::Op::OpImageSampleProjDrefImplicitLod:
    case spv::Op::OpImageSampleProjDrefExplicitLod:
    case spv::Op::OpImageSparseSampleDrefImplicitLod:
    case spv::Op::OpImageSparseSampleDrefExplicitLod:
        return 3;
    default:
        return operands.size();
    }
}

/// The word after the ids is a mask, and more ids follow it.
bool HasImageOperands(spv::Op op) {
    return op >= spv::Op::OpImageSampleImplicitLod && op <= spv::Op::OpImageWrite;
}

class Reader {
public:
    explicit Reader(std::span<const u32> spirv, FollowedValues followed_)
        : words{spirv}, followed{followed_} {}

    std::optional<ShaderInterface> Read() {
        if (words.size() <= HeaderWords || words[0] != spv::MagicNumber || words[3] > MaxIds) {
            return std::nullopt;
        }
        result.version = words[1];
        definitions.resize(words[3]);
        values.resize(words[3]);
        if (!ReadInstructions()) {
            return std::nullopt;
        }
        DeclareVariables();
        for (const Instruction& inst : body) {
            Follow(inst);
        }
        if (unknown) {
            return std::nullopt;
        }
        result.declared = HashSet(declarations);
        result.host_values = HashSet(uses);
        std::ranges::sort(result.capabilities);
        std::ranges::sort(result.extensions);
        return std::move(result);
    }

private:
    /// A value of the body: what is known of it, and whether it comes from a push constant
    struct Value {
        u64 hash{OtherValue};
        bool from_host{};
    };

    static u64 HashSet(std::vector<u64>& hashes) {
        std::ranges::sort(hashes);
        const auto repeated = std::ranges::unique(hashes);
        hashes.erase(repeated.begin(), repeated.end());
        return HashWords(hashes);
    }

    const Instruction* Definition(u32 id) {
        if (id >= definitions.size() || definitions[id].operands.empty()) {
            unknown = true;
            return nullptr;
        }
        return &definitions[id];
    }

    bool Define(u32 id, const Instruction& inst) {
        if (id >= definitions.size() || !definitions[id].operands.empty()) {
            return false;
        }
        definitions[id] = inst;
        return true;
    }

    bool ReadInstructions() {
        bool in_function{};
        for (size_t index = HeaderWords; index < words.size();) {
            const u32 count = words[index] >> 16;
            const Instruction inst{static_cast<spv::Op>(words[index] & 0xffff),
                                   words.subspan(index + 1, count == 0 || count > words.size() - index
                                                                ? 0
                                                                : count - 1)};
            if (count == 0 || count > words.size() - index || !ReadOne(inst, in_function)) {
                return false;
            }
            index += count;
        }
        return !in_function;
    }

    bool ReadOne(const Instruction& inst, bool& in_function) {
        const auto& operands = inst.operands;
        const size_t size = operands.size();
        switch (inst.op) {
        case spv::Op::OpCapability:
            if (size != 1) {
                return false;
            }
            result.capabilities.push_back(operands[0]);
            return true;
        case spv::Op::OpExtension:
            result.extensions.push_back(
                Hash64({reinterpret_cast<const u8*>(operands.data()), operands.size_bytes()}));
            return true;
        case spv::Op::OpMemoryModel:
            AddDeclaration(inst, operands);
            return true;
        case spv::Op::OpEntryPoint:
            // One entry point a module; its name and variables follow the model.
            if (size < 3 || entry_point) {
                return false;
            }
            entry_point = true;
            AddDeclaration(inst, operands.first(1));
            return true;
        case spv::Op::OpExecutionMode:
            if (size < 2) {
                return false;
            }
            AddDeclaration(inst, operands.subspan(1));
            return true;
        case spv::Op::OpExecutionModeId:
        case spv::Op::OpDecorateId:
        case spv::Op::OpDecorateString:
        case spv::Op::OpMemberDecorateString:
        case spv::Op::OpDecorationGroup:
        case spv::Op::OpGroupDecorate:
        case spv::Op::OpGroupMemberDecorate:
            return false;
        case spv::Op::OpDecorate:
            if (size < 2) {
                return false;
            }
            Decorate({operands[0], ~0U}, operands.subspan(1));
            return true;
        case spv::Op::OpMemberDecorate:
            if (size < 3) {
                return false;
            }
            Decorate({operands[0], operands[1]}, operands.subspan(2));
            return true;
        case spv::Op::OpFunction:
            in_function = true;
            return true;
        case spv::Op::OpFunctionEnd:
            in_function = false;
            return true;
        default:
            break;
        }
        bool has_result{};
        bool has_type{};
        spv::HasResultAndType(inst.op, &has_result, &has_type);
        if (size < size_t{has_result} + size_t{has_type}) {
            return false;
        }
        if (in_function) {
            body.push_back(inst);
            return true;
        }
        return !has_result || Define(operands[has_type ? 1 : 0], inst);
    }

    void AddDeclaration(const Instruction& inst, std::span<const u32> operands) {
        std::vector<u64> hash{static_cast<u64>(inst.op)};
        hash.insert(hash.end(), operands.begin(), operands.end());
        declarations.push_back(HashWords(hash));
    }

    void Decorate(std::pair<u32, u32> target, std::span<const u32> decoration) {
        if (IsInternal(static_cast<spv::Decoration>(decoration[0]))) {
            return;
        }
        const std::vector<u64> hash(decoration.begin(), decoration.end());
        decorations[target].push_back(HashWords(hash));
    }

    u64 Decorations(u32 id, u32 member = ~0U) {
        const auto it = decorations.find({id, member});
        return it == decorations.end() ? 0 : HashSet(it->second);
    }

    u64 TypeHash(u32 id, u32 depth = 0) {
        const Instruction* const type = Definition(id);
        if (type == nullptr || depth > MaxTypeDepth) {
            unknown = true;
            return 0;
        }
        if (const auto it = types.find(id); it != types.end()) {
            return it->second;
        }
        const auto operands = type->operands.subspan(1);
        std::vector<u64> hash{static_cast<u64>(type->op), Decorations(id)};
        const auto literals = [&](size_t first) {
            for (size_t index = first; index < operands.size(); ++index) {
                hash.push_back(operands[index]);
            }
        };
        switch (type->op) {
        case spv::Op::OpTypeVoid:
        case spv::Op::OpTypeBool:
        case spv::Op::OpTypeSampler:
        case spv::Op::OpTypeInt:
        case spv::Op::OpTypeFloat:
            literals(0);
            break;
        case spv::Op::OpTypeVector:
        case spv::Op::OpTypeMatrix:
        case spv::Op::OpTypeImage:
        case spv::Op::OpTypeSampledImage:
        case spv::Op::OpTypeRuntimeArray:
            if (operands.empty()) {
                unknown = true;
                break;
            }
            hash.push_back(TypeHash(operands[0], depth + 1));
            literals(1);
            break;
        case spv::Op::OpTypeArray:
            if (operands.size() != 2) {
                unknown = true;
                break;
            }
            hash.push_back(TypeHash(operands[0], depth + 1));
            hash.push_back(ConstantHash(operands[1]));
            break;
        case spv::Op::OpTypePointer:
            if (operands.size() != 2) {
                unknown = true;
                break;
            }
            hash.push_back(operands[0]);
            hash.push_back(TypeHash(operands[1], depth + 1));
            break;
        case spv::Op::OpTypeStruct:
            for (size_t member = 0; member < operands.size(); ++member) {
                hash.push_back(TypeHash(operands[member], depth + 1));
                hash.push_back(Decorations(id, static_cast<u32>(member)));
            }
            break;
        default:
            unknown = true;
            break;
        }
        return types.emplace(id, HashWords(hash)).first->second;
    }

    u64 ConstantHash(u32 id) {
        const Instruction* const constant = Definition(id);
        if (constant == nullptr) {
            return 0;
        }
        std::vector<u64> hash{static_cast<u64>(constant->op)};
        switch (constant->op) {
        case spv::Op::OpConstant:
            hash.insert(hash.end(), constant->operands.begin() + 2, constant->operands.end());
            break;
        case spv::Op::OpConstantComposite:
            for (const u32 element : constant->operands.subspan(2)) {
                hash.push_back(ConstantHash(element));
            }
            break;
        case spv::Op::OpConstantTrue:
        case spv::Op::OpConstantFalse:
        case spv::Op::OpConstantNull:
        case spv::Op::OpUndef:
            break;
        default:
            // A specialization constant, which the host could set
            unknown = true;
            break;
        }
        return HashWords(hash);
    }

    void DeclareVariables() {
        for (u32 id = 0; id < definitions.size(); ++id) {
            const Instruction& inst = definitions[id];
            if (inst.operands.empty()) {
                continue;
            }
            if (inst.op != spv::Op::OpVariable) {
                if (inst.op >= spv::Op::OpConstantTrue && inst.op <= spv::Op::OpConstantNull) {
                    values[id].hash = ConstantHash(id);
                }
                continue;
            }
            if (inst.operands.size() < 3) {
                unknown = true;
                return;
            }
            const auto storage = static_cast<spv::StorageClass>(inst.operands[2]);
            if (!IsInterface(storage)) {
                continue;
            }
            const u64 hash = HashWords(std::array<u64, 3>{static_cast<u64>(storage),
                                                          TypeHash(inst.operands[0]),
                                                          Decorations(id)});
            declarations.push_back(hash);
            values[id] = {.hash = hash,
                          .from_host = storage == spv::StorageClass::PushConstant ||
                                       (followed == FollowedValues::EveryInput &&
                                        storage != spv::StorageClass::Output)};
        }
    }

    /// Notes an instruction that takes a value of the host's, and what becomes of it
    void Follow(const Instruction& inst) {
        bool has_result{};
        bool has_type{};
        spv::HasResultAndType(inst.op, &has_result, &has_type);
        const size_t skipped = size_t{has_result} + size_t{has_type};
        const auto operands = inst.operands.subspan(skipped);
        const size_t num_ids = std::min(IdOperands(inst.op, operands), operands.size());
        bool from_host{};
        bool known{true};
        std::vector<u64> hash{static_cast<u64>(inst.op)};
        const auto add_id = [&](u32 id) {
            const Value value = id < values.size() ? values[id] : Value{};
            hash.push_back(value.hash);
            from_host |= value.from_host;
            known &= value.hash != OtherValue;
        };
        // A switch's literals are followed by labels, which say nothing of the value.
        const size_t compared = inst.op == spv::Op::OpSwitch ? num_ids : operands.size();
        for (size_t index = 0; index < compared; ++index) {
            // OpExtInst: the set's id, then which instruction of it
            const bool literal = inst.op == spv::Op::OpExtInst ? index == 1 : index >= num_ids;
            if (!literal) {
                add_id(operands[index]);
            } else if (index > num_ids && HasImageOperands(inst.op)) {
                add_id(operands[index]);
            } else {
                hash.push_back(operands[index]);
            }
        }
        const u32 result_id = has_result ? inst.operands[has_type ? 1 : 0] : 0;
        if (has_result && result_id >= values.size()) {
            unknown = true;
            return;
        }
        if (from_host) {
            uses.push_back(HashWords(hash));
            // What a function does with it, or a variable passes on, isn't followed.
            unknown |= followed == FollowedValues::PushConstants &&
                       (inst.op == spv::Op::OpFunctionCall ||
                        (inst.op == spv::Op::OpStore && operands[0] < values.size() &&
                         values[operands[0]].hash == OtherValue));
        }
        if (has_result && IsComputation(inst.op) && (from_host || known)) {
            values[result_id] = {.hash = HashWords(hash), .from_host = from_host};
        }
    }

    const std::span<const u32> words;
    const FollowedValues followed;
    ShaderInterface result;
    bool entry_point{};
    bool unknown{};
    std::vector<Instruction> definitions; ///< By id: types, constants and module variables
    std::vector<Instruction> body;        ///< The instructions of every function
    std::vector<Value> values;            ///< By id
    std::map<std::pair<u32, u32>, std::vector<u64>> decorations; ///< By id and member (or ~0)
    std::unordered_map<u32, u64> types;
    std::vector<u64> declarations;
    std::vector<u64> uses;
};

} // Anonymous namespace

std::optional<ShaderInterface> ReadShaderInterface(std::span<const u32> spirv,
                                                   FollowedValues followed) {
    return Reader{spirv, followed}.Read();
}

bool CanStandIn(const ShaderInterface& older, const ShaderInterface& now) {
    return older.version <= now.version && older.declared == now.declared &&
           older.host_values == now.host_values &&
           std::ranges::includes(now.capabilities, older.capabilities) &&
           std::ranges::includes(now.extensions, older.extensions);
}

} // namespace VideoCommon::ShaderCacheV2
