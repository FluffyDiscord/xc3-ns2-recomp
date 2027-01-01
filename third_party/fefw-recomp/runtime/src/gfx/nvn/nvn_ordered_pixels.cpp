// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_ordered_pixels.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <utility>

namespace nxrt::nvn::be::gpu {
namespace {

enum Op : uint32_t {
    kNoLine = 317, kLine = 8, kExtension = 10, kExtInst = 12, kEntryPoint = 15, kExecutionMode = 16, kCapability = 17, kTypeInt = 21, kTypeFloat = 22, kTypeVector = 23,
    kTypeImage = 25, kTypePointer = 32, kConstant = 43, kFunction = 54, kFunctionEnd = 56, kVariable = 59, kLoad = 61, kStore = 62, kAccessChain = 65,
    kInBoundsAccessChain = 66, kDecorate = 71, kVectorShuffle = 79, kCompositeConstruct = 80, kImageSampleImplicitLod = 87, kImageRead = 98, kImageWrite = 99,
    kConvertFToS = 110, kFNegate = 127, kFAdd = 129, kFSub = 131, kFMul = 133, kFDiv = 136, kLabel = 248, kKill = 252, kReturn = 253,
    kTerminateInvocation = 4416, kDemoteToHelper = 5380, kBeginInterlock = 5364, kEndInterlock = 5365,
};
enum Decoration : uint32_t { kBuiltIn = 11, kCoherent = 23, kLocation = 30, kBinding = 33, kDescriptorSet = 34 };
constexpr uint32_t kStorageUniformConstant = 0;
constexpr uint32_t kFragCoord = 15, kFragDepth = 22, kPosition = 0;
constexpr uint32_t kEarlyFragmentTests = 9, kPixelInterlockOrdered = 5366;
constexpr uint32_t kFma = 50;
constexpr uint32_t kUnknownLocation = UINT32_MAX;

struct Instruction {
    size_t at;
    uint32_t op, length;
};

struct Pointer {
    uint32_t variable = 0;
    std::vector<uint32_t> indices;
};

class Module {
public:
    explicit Module(const std::vector<uint32_t>& words) : words_(words) {
        if (words.size() < 5) return;
        for (size_t i = 5; i < words.size();) {
            const uint32_t length = words[i] >> 16;
            if (length == 0 || i + length > words.size()) return;
            instructions.push_back({i, words[i] & 0xffffu, length});
            i += length;
        }
        is_valid = true;
        for (const Instruction& n : instructions) read(n);
    }

    const uint32_t* words_of(const Instruction& n) const { return &words_[n.at]; }

    Pointer get_pointer(uint32_t id) const {
        const auto found = chains.find(id);
        return found == chains.end() ? Pointer{id, {}} : found->second;
    }

    std::vector<Instruction> instructions;
    std::map<uint32_t, uint32_t> constants, locations, built_ins, sets, bindings, storage, store_counts;
    std::map<uint32_t, Pointer> chains;
    uint32_t main = 0;
    bool is_valid = false;

private:
    void read(const Instruction& n) {
        const uint32_t* w = words_of(n);
        if (n.op == kEntryPoint) main = w[2];
        if (n.op == kConstant && n.length == 4) constants[w[2]] = w[3];
        if (n.op == kVariable) storage[w[2]] = w[3];
        if (n.op == kStore) ++store_counts[w[1]];
        if (n.op == kDecorate && n.length >= 4) {
            if (w[2] == kLocation) locations[w[1]] = w[3];
            if (w[2] == kBuiltIn) built_ins[w[1]] = w[3];
            if (w[2] == kDescriptorSet) sets[w[1]] = w[3];
            if (w[2] == kBinding) bindings[w[1]] = w[3];
        }
        if (n.op == kAccessChain || n.op == kInBoundsAccessChain) {
            Pointer pointer{w[3], {}};
            for (uint32_t k = 4; k < n.length; ++k) {
                const auto index = constants.find(w[k]);
                pointer.indices.push_back(index == constants.end() ? UINT32_MAX : index->second);
            }
            chains[w[2]] = pointer;
        }
    }

    const std::vector<uint32_t>& words_;
};

// The varying whose x, y and w the vertex shader sets to the same values as the position's.
uint32_t find_position_varying(const Module& vertex) {
    std::map<uint32_t, uint32_t> loaded_from;
    std::array<uint32_t, 4> position{};
    std::map<uint32_t, std::array<uint32_t, 4>> varyings;
    for (const Instruction& n : vertex.instructions) {
        const uint32_t* w = vertex.words_of(n);
        if (n.op == kLoad) loaded_from[w[2]] = w[3];
        if (n.op != kStore) continue;
        const auto load = loaded_from.find(w[2]);
        const bool is_plain_copy = load != loaded_from.end() && vertex.store_counts.count(load->second) && vertex.store_counts.at(load->second) == 1;
        const uint32_t source = is_plain_copy ? load->second : w[2];
        const Pointer target = vertex.get_pointer(w[1]);
        const size_t depth = target.indices.size();
        if (depth == 0 || target.indices.back() > 3) continue;
        const auto location = vertex.locations.find(target.variable);
        if (location != vertex.locations.end() && depth == 1) varyings[location->second][target.indices[0]] = source;
        const bool is_position = location == vertex.locations.end() && depth == 2 && target.indices[0] == kPosition;
        if (is_position) position[target.indices[1]] = source;
    }
    for (const auto& [location, sources] : varyings) {
        const bool is_same = sources[0] && sources[0] == position[0] && sources[1] && sources[1] == position[1] && sources[3] && sources[3] == position[3];
        if (is_same) return location;
    }
    return kUnknownLocation;
}

constexpr size_t kPoints = 3;
struct Place {
    double x, y, w;
};
constexpr Place kPlaces[kPoints] = {{1.5, -2.25, 4.0}, {-30.0, 11.0, 57.0}, {0.3, 0.7, 0.9}};
using Values = std::array<std::vector<double>, kPoints>;   // one vector of components per place

// Follows the straight arithmetic from the position varying to a texture coordinate, at a few places of the screen.
class CoordinateEvaluator {
public:
    CoordinateEvaluator(const Module& module, uint32_t position_location) : module_(module), position_location_(position_location) {}

    void run(const Instruction& n) {
        const uint32_t* w = module_.words_of(n);
        if (n.op == kStore) {
            const bool is_single = module_.store_counts.at(w[1]) == 1;
            const auto value = values_.find(w[2]);
            if (is_single && value != values_.end()) variables_[w[1]] = value->second;
            return;
        }
        if (n.length < 4) return;
        const uint32_t result = w[2];
        switch (n.op) {
            case kLoad: load(result, w[3]); break;
            case kFNegate: compute(result, {w[3]}, [](const double* v) { return -v[0]; }); break;
            case kFAdd: compute(result, {w[3], w[4]}, [](const double* v) { return v[0] + v[1]; }); break;
            case kFSub: compute(result, {w[3], w[4]}, [](const double* v) { return v[0] - v[1]; }); break;
            case kFMul: compute(result, {w[3], w[4]}, [](const double* v) { return v[0] * v[1]; }); break;
            case kFDiv: compute(result, {w[3], w[4]}, [](const double* v) { return v[0] / v[1]; }); break;
            case kExtInst:
                if (w[4] == kFma && n.length == 8) compute(result, {w[5], w[6], w[7]}, [](const double* v) { return v[0] * v[1] + v[2]; });
                break;
            case kCompositeConstruct: join(result, w + 3, n.length - 3); break;
            default: break;
        }
    }

    bool is_own_pixel(uint32_t coordinate) const {
        const auto found = values_.find(coordinate);
        if (found == values_.end()) return false;
        for (size_t i = 0; i < kPoints; ++i) {
            const std::vector<double>& at = found->second[i];
            if (at.size() != 2) return false;
            const double x = kPlaces[i].x / kPlaces[i].w * 0.5 + 0.5, y = kPlaces[i].y / kPlaces[i].w * -0.5 + 0.5;
            const bool is_same = std::fabs(at[0] - x) < 1e-6 && std::fabs(at[1] - y) < 1e-6;
            if (!is_same) return false;
        }
        return true;
    }

private:
    std::optional<Values> get_value(uint32_t id) const {
        const auto constant = module_.constants.find(id);
        if (constant != module_.constants.end()) {
            float number;
            std::memcpy(&number, &constant->second, 4);
            Values all;
            all.fill({static_cast<double>(number)});
            return all;
        }
        const auto found = values_.find(id);
        if (found == values_.end()) return std::nullopt;
        return found->second;
    }

    void load(uint32_t result, uint32_t pointer_id) {
        const auto variable = variables_.find(pointer_id);
        if (variable != variables_.end()) {
            values_[result] = variable->second;
            return;
        }
        const Pointer pointer = module_.get_pointer(pointer_id);
        if (pointer.indices.size() != 1) return;
        const uint32_t component = pointer.indices[0];
        const auto built_in = module_.built_ins.find(pointer.variable);
        const auto location = module_.locations.find(pointer.variable);
        const bool is_depth = built_in != module_.built_ins.end() && built_in->second == kFragCoord && component == 3;
        const bool is_position = location != module_.locations.end() && location->second == position_location_ && component != 2;
        if (!is_depth && !is_position) return;
        Values all;
        for (size_t i = 0; i < kPoints; ++i) {
            const Place& place = kPlaces[i];
            const double varying = component == 0 ? place.x : component == 1 ? place.y : place.w;
            all[i] = {is_depth ? 1.0 / place.w : varying};
        }
        values_[result] = all;
    }

    template <typename Function>
    void compute(uint32_t result, std::initializer_list<uint32_t> operands, Function function) {
        std::vector<Values> inputs;
        for (const uint32_t id : operands) {
            const std::optional<Values> value = get_value(id);
            if (!value || (*value)[0].size() != 1) return;
            inputs.push_back(*value);
        }
        Values all;
        for (size_t i = 0; i < kPoints; ++i) {
            double numbers[3] = {};
            for (size_t k = 0; k < inputs.size(); ++k) numbers[k] = inputs[k][i][0];
            all[i] = {function(numbers)};
        }
        values_[result] = all;
    }

    void join(uint32_t result, const uint32_t* operands, uint32_t count) {
        Values all;
        for (uint32_t k = 0; k < count; ++k) {
            const std::optional<Values> value = get_value(operands[k]);
            if (!value) return;
            for (size_t i = 0; i < kPoints; ++i) all[i].insert(all[i].end(), (*value)[i].begin(), (*value)[i].end());
        }
        values_[result] = all;
    }

    const Module& module_;
    uint32_t position_location_;
    std::map<uint32_t, Values> values_, variables_;
};

struct Target {
    uint32_t texture = 0, output = 0, image = 0;   // variables: the sampled texture, the shader's output, the new storage image
};

// Finds or adds types and constants: SPIR-V allows one id per type.
class Globals {
public:
    Globals(const Module& module, uint32_t& next_id) : module_(module), next_id_(next_id) {}

    uint32_t get(uint32_t op, std::vector<uint32_t> operands, bool has_result_type = false) {
        const size_t result_at = has_result_type ? 2 : 1;
        for (const Instruction& n : module_.instructions) {
            const uint32_t* w = module_.words_of(n);
            if (n.op != op || n.length != operands.size() + 2) continue;
            std::vector<uint32_t> present(w + 1, w + n.length);
            present.erase(present.begin() + static_cast<std::ptrdiff_t>(result_at - 1));
            if (present == operands) return w[result_at];
        }
        const uint32_t id = next_id_++;
        operands.insert(operands.begin() + static_cast<std::ptrdiff_t>(result_at - 1), id);
        added.push_back(static_cast<uint32_t>((operands.size() + 1) << 16 | op));
        added.insert(added.end(), operands.begin(), operands.end());
        return id;
    }

    std::vector<uint32_t> added;

private:
    const Module& module_;
    uint32_t& next_id_;
};

void emit(std::vector<uint32_t>& out, uint32_t op, std::initializer_list<uint32_t> operands) {
    out.push_back(static_cast<uint32_t>((operands.size() + 1) << 16 | op));
    out.insert(out.end(), operands);
}

void emit_extension(std::vector<uint32_t>& out) {
    constexpr char kName[36] = "SPV_EXT_fragment_shader_interlock";
    uint32_t words[9];
    std::memcpy(words, kName, sizeof words);
    out.push_back(10u << 16 | kExtension);
    out.insert(out.end(), words, words + 9);
}

bool is_annotation_end(uint32_t op) { return op >= 19 && op <= 52; }   // the first type or constant

}  // namespace

bool order_own_pixel_reads(const std::vector<uint32_t>& vertex_words, const std::vector<uint32_t>& fragment_words, const std::vector<OwnTargetRead>& reads,
                           std::vector<uint32_t>& out, std::string& why) {
    const auto fail = [&why](const char* reason) {
        why = reason;
        return false;
    };
    const Module vertex(vertex_words), fragment(fragment_words);
    if (!vertex.is_valid || !fragment.is_valid) return fail("a module is malformed");
    const uint32_t position_location = find_position_varying(vertex);
    if (position_location == kUnknownLocation) return fail("the vertex shader hands no position to the pixel shader");

    uint32_t frag_coord = 0;
    for (const auto& [variable, built_in] : fragment.built_ins) {
        if (built_in == kFragCoord) frag_coord = variable;
        if (built_in == kFragDepth) return fail("the shader sets its depth");
    }
    if (!frag_coord) return fail("the shader doesn't read its pixel's place");

    uint32_t next_id = fragment_words[3];
    std::vector<Target> targets;
    for (const OwnTargetRead& read : reads) {
        Target target;
        for (const auto& [variable, storage] : fragment.storage) {
            const auto set = fragment.sets.find(variable), binding = fragment.bindings.find(variable), location = fragment.locations.find(variable);
            const bool is_texture = storage == kStorageUniformConstant && set != fragment.sets.end() && set->second == read.set && binding->second == read.binding;
            const bool is_output = storage == 3 && location != fragment.locations.end() && location->second == read.attachment;
            if (is_texture) target.texture = variable;
            if (is_output) target.output = variable;
        }
        if (!target.texture || !target.output) return fail("a target is read but not written");
        target.image = next_id++;
        targets.push_back(target);
    }
    const auto find_target = [&targets](uint32_t texture) {
        return std::find_if(targets.begin(), targets.end(), [texture](const Target& t) { return t.texture == texture; });
    };

    // every read of a target must be of the own pixel, and nothing else may use the texture
    CoordinateEvaluator evaluator(fragment, position_location);
    std::map<uint32_t, uint32_t> texture_of_load;
    std::set<size_t> replaced_loads;
    uint32_t function = 0;
    for (const Instruction& n : fragment.instructions) {
        const uint32_t* w = fragment.words_of(n);
        if (n.op == kKill || n.op == kTerminateInvocation || n.op == kDemoteToHelper) return fail("the shader discards pixels");
        if (n.op == kFunction) function = w[2];
        if (function != fragment.main) continue;
        if (n.op == kLoad && find_target(w[3]) != targets.end()) {
            texture_of_load[w[2]] = w[3];
            replaced_loads.insert(n.at);
            continue;
        }
        const bool is_plain_sample = n.op == kImageSampleImplicitLod && (n.length == 5 || (n.length == 6 && w[5] == 0)) && texture_of_load.count(w[3]);
        if (is_plain_sample) {
            if (!evaluator.is_own_pixel(w[4])) return fail("a target is read at another pixel");
            continue;
        }
        for (uint32_t k = 1; k < n.length; ++k)
            if (texture_of_load.count(w[k])) return fail("a target's texture is used in another way");
        evaluator.run(n);
    }
    if (texture_of_load.empty()) return fail("the targets aren't read in the main function");

    Globals globals(fragment, next_id);
    const uint32_t type_float = globals.get(kTypeFloat, {32});
    const uint32_t type_float2 = globals.get(kTypeVector, {type_float, 2}), type_float4 = globals.get(kTypeVector, {type_float, 4});
    const uint32_t type_int = globals.get(kTypeInt, {32, 1});
    const uint32_t type_int2 = globals.get(kTypeVector, {type_int, 2});
    const uint32_t type_image = globals.get(kTypeImage, {type_float, 1, 0, 0, 0, 2, 0});
    const uint32_t type_pointer = globals.get(kTypePointer, {kStorageUniformConstant, type_image});
    const uint32_t pixel = next_id++;

    std::vector<uint32_t> code(fragment_words.begin(), fragment_words.begin() + 5);
    emit(code, kCapability, {5378});   // FragmentShaderPixelInterlockEXT
    emit(code, kCapability, {55});     // StorageImageReadWithoutFormat
    emit(code, kCapability, {56});     // StorageImageWriteWithoutFormat
    bool has_extension = false, has_decorations = false, has_globals = false, starts_main = false, has_begun = false;
    function = 0;
    for (const Instruction& n : fragment.instructions) {
        const uint32_t* w = fragment.words_of(n);
        if (n.op != kCapability && !has_extension) {
            emit_extension(code);
            has_extension = true;
        }
        if (is_annotation_end(n.op) && !has_decorations) {
            for (uint32_t k = 0; k < targets.size(); ++k) {
                emit(code, kDecorate, {targets[k].image, kDescriptorSet, 3});
                emit(code, kDecorate, {targets[k].image, kBinding, k});
                emit(code, kDecorate, {targets[k].image, kCoherent});
            }
            has_decorations = true;
        }
        if (n.op == kFunction && !has_globals) {
            code.insert(code.end(), globals.added.begin(), globals.added.end());
            for (const Target& target : targets) emit(code, kVariable, {type_pointer, target.image, kStorageUniformConstant});
            has_globals = true;
        }
        if (n.op == kFunction) function = w[2];
        const bool is_main = function == fragment.main;
        const bool is_first_command = starts_main && n.op != kVariable && n.op != kLine && n.op != kNoLine;
        if (is_first_command) {
            const uint32_t place = next_id++, place_xy = next_id++;
            emit(code, kLoad, {type_float4, place, frag_coord});
            emit(code, kVectorShuffle, {type_float2, place_xy, place, place, 0, 1});
            emit(code, kConvertFToS, {type_int2, pixel, place_xy});
            emit(code, kBeginInterlock, {});
            starts_main = false;
            has_begun = true;
        }
        if (is_main && n.op == kLabel && !has_begun) starts_main = true;
        if (is_main && n.op == kReturn) {
            for (const Target& target : targets) {
                const uint32_t color = next_id++, image = next_id++;
                emit(code, kLoad, {type_float4, color, target.output});
                emit(code, kLoad, {type_image, image, target.image});
                emit(code, kImageWrite, {image, pixel, color});
            }
            emit(code, kEndInterlock, {});
        }
        if (replaced_loads.count(n.at)) continue;
        const auto texture = n.op == kImageSampleImplicitLod ? texture_of_load.find(w[3]) : texture_of_load.end();
        if (is_main && texture != texture_of_load.end()) {
            const uint32_t image = next_id++;
            emit(code, kLoad, {type_image, image, find_target(texture->second)->image});
            emit(code, kImageRead, {w[1], w[2], image, pixel});
            continue;
        }
        const bool is_old_mode = n.op == kExecutionMode && w[2] == kEarlyFragmentTests;
        if (!is_old_mode) code.insert(code.end(), w, w + n.length);
        if (n.op != kEntryPoint) continue;
        const bool lists_all_globals = fragment_words[1] >= 0x00010400u;
        if (lists_all_globals) {
            for (const Target& target : targets) code.push_back(target.image);
            code[code.size() - targets.size() - n.length] += static_cast<uint32_t>(targets.size()) << 16;
        }
        emit(code, kExecutionMode, {fragment.main, kPixelInterlockOrdered});
        emit(code, kExecutionMode, {fragment.main, kEarlyFragmentTests});
    }
    code[3] = next_id;
    out = std::move(code);
    return true;
}

}  // namespace nxrt::nvn::be::gpu
