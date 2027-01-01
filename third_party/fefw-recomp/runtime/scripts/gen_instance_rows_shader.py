# Compiles the compute shader that writes instance rows (GLSL below) with glslang into src/gfx/nvn/instance_rows_shader.inc (a uint32 array).
# The .inc is committed, so building the runtime does not need a shader compiler. Run: python -I scripts/gen_instance_rows_shader.py
# glslang: the GLSLANG environment variable, else the one of the Vulkan SDK.
import os, struct, subprocess, tempfile

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
glslang = os.environ.get("GLSLANG") or r"C:\VulkanSDK\1.4.363.0\Bin\glslang.exe"

# One invocation writes the rows of one run. The layouts are those of nxrt/instance_rows.h. The rows have to hold the bytes the game's own code
# writes, so nothing may be contracted or reordered, and the square root and the division of a lift are corrected to the processor's rounding.
COMP = r"""#version 450
layout(local_size_x = 64) in;

struct Kind {
    vec3 origin;
    uint flags;
    uint first_address;
    uint pusher_count;
    uint unused[2];
    float sizes[16];
    vec4 pushers[6];
};

struct Span {
    uint start;
    uint step;
    uint kind;
    uint has_alpha;
};

layout(set = 0, binding = 0, std430) readonly buffer RowList {
    vec4 turns[256];   // cos, sin, 1, -sin
    Kind kinds[256];
    Span spans[2048];
    uvec2 runs[];
};
layout(set = 0, binding = 1, std430) readonly buffer Instances { uvec4 instances[]; };   // two for each: position and color, normal
layout(set = 0, binding = 2, std430) writeonly buffer Target { uint target[]; };
layout(set = 0, binding = 3, std430) readonly buffer Points { uvec4 points[]; };

const uint kBillboard = 1u, kHasNormal = 2u, kPoseFromAddress = 4u, kIsListed = 8u;
const uint kNoRun = 0xffffffffu;
const uint kIndexBits = 21u, kIndexMask = 0x1fffffu;
const uint kInstanceBytes = 32u;

// The game's half float: the exponent is clamped to the normal range and the fraction is cut.
uint pack_half(float value) {
    uint bits = floatBitsToUint(value);
    uint exponent = clamp((bits >> 23) & 0xffu, 113u, 142u) - 112u;
    return ((bits >> 16) & 0x8000u) | (exponent << 10) | ((bits >> 13) & 0x3ffu);
}

float divide(float dividend, float divisor) {
    precise float quotient = dividend / divisor;
    precise float rest = fma(-quotient, divisor, dividend);
    precise float corrected = fma(rest, 1.0 / divisor, quotient);
    return corrected;
}

float get_root(float value) {
    precise float root = sqrt(value);
    precise float rest = fma(-root, root, value);
    precise float corrected = fma(rest, 0.5 / root, root);
    return corrected;
}

float get_lift(uint kind, vec3 position) {
    for (uint i = 0u; i < kinds[kind].pusher_count; ++i) {
        precise vec3 offset = kinds[kind].pushers[i].xyz - position;
        precise vec3 squares = offset * offset;
        precise float sum = squares.x + squares.y;
        precise float distance_squared = sum + squares.z;
        if (distance_squared <= 0.16000001) return -0.8;
        if (distance_squared > 1.0) continue;
        precise float reach = get_root(distance_squared) - 0.4;
        precise float pressed = divide(reach, -0.6) + 1.0;
        precise float lift = pressed * -0.8;
        return lift;
    }
    return 0.0;
}

uint pack_normal(vec3 normal) {
    precise vec3 scaled = normal * 127.0;
    uvec3 bytes = uvec3(ivec3(scaled)) & 0xffu;
    return bytes.x | (bytes.y << 8) | (bytes.z << 16);
}

void write_billboard(uint flags, uint index, vec3 position, uint color, uint to) {
    target[to] = floatBitsToUint(position.x);
    target[to + 1u] = floatBitsToUint(position.y);
    target[to + 2u] = floatBitsToUint(position.z);
    target[to + 3u] = color;
    if ((flags & kHasNormal) != 0u) target[to + 4u] = pack_normal(uintBitsToFloat(instances[index * 2u + 1u].xyz));
}

void write_matrix(uint kind, uint turn, uint size_index, vec3 position, uint color, uint to) {
    float size = kinds[kind].sizes[size_index];
    precise vec2 turned = turns[turn].xy * size;
    precise vec3 offset = position - kinds[kind].origin;
    uint cosine = pack_half(turned.x);
    uint sine = pack_half(turned.y);
    const uint zero = 0x400u;
    target[to] = cosine | (zero << 16);
    target[to + 1u] = sine | (pack_half(offset.x) << 16);
    target[to + 2u] = zero | (pack_half(size) << 16);
    target[to + 3u] = zero | (pack_half(offset.y) << 16);
    target[to + 4u] = (sine ^ 0x8000u) | (zero << 16);
    target[to + 5u] = cosine | (pack_half(offset.z) << 16);
    target[to + 6u] = color;
}

void write_row(Span span, uint index, uint alpha, uint to) {
    uint flags = kinds[span.kind].flags;
    uvec4 instance = (flags & kIsListed) != 0u ? points[index] : instances[index * 2u];
    uint color = span.has_alpha != 0u ? (instance.w & 0xffffffu) | (alpha << 24) : instance.w;
    vec3 position = uintBitsToFloat(instance.xyz);
    precise float height = position.y + get_lift(span.kind, position);
    position.y = height;
    if ((flags & kBillboard) != 0u) {
        write_billboard(flags, index, position, color, to);
        return;
    }

    uint turn = instance.w >> 24;
    uint size_index = turn & 15u;
    if ((flags & kPoseFromAddress) != 0u) {
        uint address = kinds[span.kind].first_address + index * kInstanceBytes;
        turn = (address + (address >> 1) + (address >> 2)) & 0xffu;
        size_index = ((address >> 8) + (address >> 16) + (address >> 24)) & 15u;
    }
    write_matrix(span.kind, turn, size_index, position, color, to);
}

void main() {
    uvec2 run = runs[gl_GlobalInvocationID.x];
    if (run.y == kNoRun) return;
    Span span = spans[run.y >> kIndexBits];
    uint first_instance = run.x & kIndexMask;
    uint count = ((run.x >> kIndexBits) & 7u) + 1u;
    uint to = span.start + (run.y & kIndexMask) * span.step;
    for (uint i = 0u; i < count; ++i) write_row(span, first_instance + i, run.x >> 24, to + i * span.step);
}
"""

with tempfile.TemporaryDirectory() as folder:
    source = os.path.join(folder, "instance_rows.comp")
    binary = os.path.join(folder, "instance_rows.spv")
    with open(source, "w", newline="\n") as file:
        file.write(COMP)
    subprocess.run([glslang, "-V", "--target-env", "vulkan1.3", "-Os", "-o", binary, source], check=True)
    with open(binary, "rb") as file:
        code = file.read()

words = struct.unpack("<%dI" % (len(code) // 4), code)
lines = ["// GENERATED by scripts/gen_instance_rows_shader.py from the GLSL in that script: do not edit", "static const uint32_t kInstanceRowsComp[] = {"]
lines += ["    " + ", ".join("0x%08x" % word for word in words[i:i + 8]) + "," for i in range(0, len(words), 8)]
lines.append("};")
with open(os.path.join(root, "src", "gfx", "nvn", "instance_rows_shader.inc"), "w", newline="\n") as file:
    file.write("\n".join(lines) + "\n")
print("wrote instance_rows_shader.inc (%d words)" % len(words))
