#include "GpuGlsl.hpp"

#include "GpuDraw.hpp"
#include "GpuRegs.hpp"
#include "Ir3Glsl.hpp"
#include "Surface.hpp"

#include <set>
#include <vector>

static const char* const COMMON = R"GLSL(
struct DmTriangle { dvec4 edge1; dvec4 edge2; dvec4 inverseW; vec4 depth; vec4 windowZ; ivec4 corners01; ivec2 corner2; uint flags; uint reserved; };
layout(std430, binding = 0) readonly buffer DmTriangles { DmTriangle dmTriangles[]; };
layout(std140, binding = 1) uniform DmParams
{
    ivec2 dmOffset; uint dmPlaneStride; uint dmBoolean;
    vec2 dmSize; vec2 dmShift;
    vec2 dmDepthRange; uint dmDepthClamp; uint dmReserved;
    uvec4 dmUbos[16];
    uvec4 dmTextures[64];
    uvec4 dmSamplers[32];
};
)GLSL";

static const char* const VERTEX = R"GLSL(
void main()
{
    DmTriangle t = dmTriangles[gl_VertexID / 3];
    int corner = gl_VertexID % 3;
    ivec2 at = corner == 0 ? t.corners01.xy : (corner == 1 ? t.corners01.zw : t.corner2);
    vec2 pixel = vec2(at) / 256.0 - vec2(dmOffset) + dmShift;
    gl_Position = vec4(pixel / dmSize * 2.0 - 1.0, 0.5, 1.0);
}
)GLSL";

static const char* const SAMPLING = R"GLSL(
float dmLinear(float v) { return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); }
int dmRepeat(int at, int size) { return at >= 0 ? at % size : size - 1 - ((-1 - at) % size); }
int dmMirror(int at, int size)
{
    int wrapped = dmRepeat(at, 2 * size);
    return wrapped < size ? wrapped : 2 * size - 1 - wrapped;
}
int dmArrayLayer(uint layers, float r) { return isnan(r) || isinf(r) ? 0 : int(clamp(floor(r + 0.5), 0.0, float(layers - 1u))); }
int dmCube(inout float s, inout float t, float r, float a, uint layers)
{
    vec3 size = abs(vec3(s, t, r));
    int face;
    float major;
    vec2 at;
    if (size.x >= size.y && size.x >= size.z) { face = s >= 0.0 ? 0 : 1; major = size.x; at = vec2(s >= 0.0 ? -r : r, -t); }
    else if (size.y >= size.z) { face = t >= 0.0 ? 2 : 3; major = size.y; at = vec2(s, t >= 0.0 ? r : -r); }
    else { face = r >= 0.0 ? 4 : 5; major = size.z; at = vec2(r >= 0.0 ? s : -s, -t); }
    float scale = major > 0.0 ? 0.5 / major : 0.0;
    s = at.x * scale + 0.5;
    t = at.y * scale + 0.5;
    uint cubes = max(layers / 6u, 1u);
    return face + (isnan(a) || isinf(a) ? 0 : int(clamp(floor(a + 0.5), 0.0, float(cubes - 1u)))) * 6;
}
float dmCoordinate(float v) { return isnan(v) ? 0.0 : clamp(v, -65536.0, 65536.0); }
float dmLod(int slot, float s, float t)
{
    vec2 size = vec2(dmTextures[slot * 2].xy);
    vec2 across = vec2(dFdxCoarse(s), dFdxCoarse(t)) * size;
    vec2 down = vec2(dFdyCoarse(s), dFdyCoarse(t)) * size;
    float rho = max(sqrt(across.x * across.x + across.y * across.y), sqrt(down.x * down.x + down.y * down.y));
    return rho > 0.0 ? log2(rho) : -128.0;
}
)GLSL";

static std::string Number(Types::U32 value)
{
    return std::to_string(value);
}

Types::U64 GpuGlsl::Key(const GpuGlsl::Variant& variant)
{
    const Types::U32* words = reinterpret_cast<const Types::U32*>(&variant);
    Types::U64 hash = 0xCBF29CE484222325ull;

    for (std::size_t index = 0; index < sizeof(variant) / sizeof(Types::U32); ++index) hash = (hash ^ words[index]) * 0x100000001B3ull;

    return hash;
}

const char* GpuGlsl::VertexSource()
{
    static const std::string source = std::string("#version 460 core\n") + COMMON + VERTEX;

    return source.c_str();
}

static std::string OutputComponent(const Ir3Glsl::Registers& registers, const GpuGlsl::Target& target, Types::U32 component)
{
    const Types::U32 regid = target.regid + component;
    const std::string value = target.half != 0u ? "dmH2F(" + registers.Half(regid) + ")" : "dmF(" + registers.Full(regid) + ")";

    return target.clamped != 0u ? "dmSat(" + value + ")" : value;
}

// A textura guarda os bytes como o guest os vê, então a troca de canais (swap) é feita aqui.
static std::string StoredColor(const std::string components[4], Types::U32 swap)
{
    std::string stored[4];

    for (Types::U32 component = 0; component < 4u; ++component) stored[Surface::SwapSource(swap, component)] = components[component];

    return "vec4(" + stored[0] + ", " + stored[1] + ", " + stored[2] + ", " + stored[3] + ")";
}

static std::string Wrapped(Types::U32 mode, const std::string& at, const std::string& size)
{
    switch (mode)
    {
        case 0u: return "dmRepeat(" + at + ", " + size + ")";
        case 2u: return "dmMirror(" + at + ", " + size + ")";
        case 4u: return "min(" + at + " < 0 ? -1 - " + at + " : " + at + ", " + size + " - 1)";
        default: return "clamp(" + at + ", 0, " + size + " - 1)";
    }
}

static std::string Swizzled(Types::U32 shape, const std::string& value)
{
    if ((shape & 0xFFFu) == GpuGlsl::SWIZZLE_IDENTITY) return value;

    std::string text = "vec4(";

    for (Types::U32 component = 0; component < 4u; ++component)
    {
        const Types::U32 from = (shape >> (3u * component)) & 7u;

        text += (component != 0u ? ", " : "") + (from < 4u ? value + "." + "xyzw"[from] : std::string(from == 5u ? "1.0" : "0.0"));
    }

    return text + ")";
}

// O texel guardado em (x, y), já dentro da imagem.
static void AppendStored(std::string& source, Types::U32 slot, Types::U32 shape)
{
    const std::string name = Number(slot);

    source += "vec4 dmStored" + name + "(int level, int layer, ivec2 at)\n{\n";

    if ((shape & GpuGlsl::TEXTURE_WINDOW) != 0u)
    {
        source += "at -= ivec2(dmTextures[" + Number(slot * 2u + 1u) + "].xy);\n";
        source += "if (any(lessThan(at, ivec2(0))) || any(greaterThanEqual(at, textureSize(dmImage" + name + ", 0).xy))) return vec4(0.0);\n";
    }

    source += "vec4 v = texelFetch(dmImage" + name + ", ivec3(at, layer), level);\n";
    if ((shape & GpuGlsl::TEXTURE_SRGB) != 0u) source += "v = vec4(dmLinear(v.x), dmLinear(v.y), dmLinear(v.z), v.w);\n";
    source += "return v;\n}\n";
}

static void AppendFetch(std::string& source, Types::U32 slot, Types::U32 shape)
{
    const std::string name = Number(slot);
    const std::string info = "dmTextures[" + Number(slot * 2u) + "]";

    source += "vec4 dmFetch" + name + "(int x, int y, int z, int level)\n{\n";
    source += "if (level < 0 || level >= int(" + info + ".w)) return vec4(0.0);\nivec2 size = max(ivec2(" + info + ".xy) >> level, ivec2(1));\n";
    source += "if (x < 0 || y < 0 || z < 0 || x >= size.x || y >= size.y || z >= int(" + info + ".z)) return vec4(0.0);\n";
    source += "vec4 v = dmStored" + name + "(level, z, ivec2(x, y));\nreturn " + Swizzled(shape, "v") + ";\n}\n";
}

// Uma fatia: os 1 ou 4 texels do filtro, com as dobras do amostrador.
static void AppendSlice(std::string& source, const std::string& name, Types::U32 slot, Types::U32 state)
{
    const std::string stored = "dmStored" + Number(slot) + "(level, layer, ";
    const bool borderX = (state & 7u) == 3u;
    const bool borderY = ((state >> 3) & 7u) == 3u;
    const bool dynamic = ((state & GpuGlsl::SAMPLER_MAG_LINEAR) != 0u) != ((state & GpuGlsl::SAMPLER_MIN_LINEAR) != 0u);
    const bool linear = (state & GpuGlsl::SAMPLER_MAG_LINEAR) != 0u;
    const auto texel = [&](const std::string& x, const std::string& y) {
        std::string outside;

        if (borderX) outside = "p" + x + " < 0 || p" + x + " >= size.x";
        if (borderY) outside += (outside.empty() ? "" : " || ") + ("p" + y + " < 0 || p" + y) + " >= size.y";

        const std::string value = stored + "ivec2(" + x + ", " + y + "))";

        return outside.empty() ? value : "(" + outside + " ? vec4(0.0) : " + value + ")";
    };

    source += "vec4 dmSlice" + name + "(int level, int layer, float s, float t, bool linear)\n{\n";
    source += "ivec2 size = max(ivec2(dmTextures[" + Number(slot * 2u) + "].xy) >> level, ivec2(1));\n";
    source += (state & GpuGlsl::SAMPLER_UNNORMALIZED) != 0u ? "vec2 at = vec2(s, t);\n" : "vec2 at = vec2(s, t) * vec2(size);\n";

    if (dynamic || !linear)
    {
        if (dynamic) source += "if (!linear)\n{\n";

        source += "int px0 = int(floor(at.x)), py0 = int(floor(at.y));\n";
        source += "int x0 = " + Wrapped(state & 7u, "px0", "size.x") + ", y0 = " + Wrapped((state >> 3) & 7u, "py0", "size.y") + ";\n";
        source += "return " + texel("x0", "y0") + ";\n";

        if (dynamic) source += "}\n";
    }

    if (dynamic || linear)
    {
        source += "vec2 corner = floor(at - 0.5);\nvec2 weight = at - 0.5 - corner;\n";
        source += "int px0 = int(corner.x), py0 = int(corner.y), px1 = px0 + 1, py1 = py0 + 1;\n";
        source += "int x0 = " + Wrapped(state & 7u, "px0", "size.x") + ", x1 = " + Wrapped(state & 7u, "px1", "size.x") + ";\n";
        source += "int y0 = " + Wrapped((state >> 3) & 7u, "py0", "size.y") + ", y1 = " + Wrapped((state >> 3) & 7u, "py1", "size.y") + ";\n";
        source += "vec4 v00 = " + texel("x0", "y0") + ", v10 = " + texel("x1", "y0") + ", v01 = " + texel("x0", "y1") + ", v11 = " + texel("x1", "y1") + ";\n";
        source += "vec4 top = v00 + (v10 - v00) * weight.x, bottom = v01 + (v11 - v01) * weight.x;\nreturn top + (bottom - top) * weight.y;\n";
    }

    source += "}\n";
}

static void AppendLevel(std::string& source, const std::string& name, Types::U32 slot, Types::U32 shape, Types::U32 state)
{
    const std::string layers = "dmTextures[" + Number(slot * 2u) + "].z";

    source += "vec4 dmLevel" + name + "(int level, float s, float t, float r, float a, bool linear)\n{\n";

    if ((shape & GpuGlsl::TEXTURE_CUBE) != 0u)
    {
        source += "int face = dmCube(s, t, r, a, " + layers + ");\nreturn dmSlice" + name + "(level, face, s, t, linear);\n}\n";

        return;
    }

    if ((shape & GpuGlsl::TEXTURE_LAYERS) == 0u)
    {
        source += "return dmSlice" + name + "(level, 0, s, t, linear);\n}\n";

        return;
    }

    if ((shape & GpuGlsl::TEXTURE_VOLUME) == 0u)
    {
        source += "return dmSlice" + name + "(level, dmArrayLayer(" + layers + ", r), s, t, linear);\n}\n";

        return;
    }

    const Types::U32 wrap = (state >> 6) & 7u;
    const auto slice = [&](const std::string& at, const char* linear) {
        const std::string value = "dmSlice" + name + "(level, " + Wrapped(wrap, at, "depth") + ", s, t, " + linear + ")";

        return wrap == 3u ? "(" + at + " < 0 || " + at + " >= depth ? vec4(0.0) : " + value + ")" : value;
    };

    source += "int depth = int(" + layers + ");\n";
    source += (state & GpuGlsl::SAMPLER_UNNORMALIZED) != 0u ? "float z = r;\n" : "float z = r * float(depth);\n";
    source += "if (!linear) { int nearest = int(floor(z)); return " + slice("nearest", "false") + "; }\n";
    source += "float lower = floor(z - 0.5);\nint near = int(lower), far = near + 1;\n";
    source += "vec4 first = " + slice("near", "true") + ", second = " + slice("far", "true") + ";\n";
    source += "return first + (second - first) * (z - 0.5 - lower);\n}\n";
}

static void AppendSample(std::string& source, const std::string& name, Types::U32 slot, Types::U32 sampler, Types::U32 shape, Types::U32 state)
{
    const bool magnified = (state & GpuGlsl::SAMPLER_MAG_LINEAR) != 0u;
    const bool minified = (state & GpuGlsl::SAMPLER_MIN_LINEAR) != 0u;
    const bool levels = (shape & GpuGlsl::TEXTURE_LEVELS) != 0u && (state & GpuGlsl::SAMPLER_UNNORMALIZED) == 0u;
    const std::string filtering = "dmSamplers[" + Number(sampler) + "]";

    source += "vec4 dmSample" + name + "(float s, float t, float r, float a, float lod)\n{\n";
    source += "s = dmCoordinate(s);\nt = dmCoordinate(t);\nr = dmCoordinate(r);\n";

    if (levels || magnified != minified) source += "float biased = lod + uintBitsToFloat(" + filtering + ".x);\n";

    if (magnified == minified) source += std::string("const bool linear = ") + (magnified ? "true" : "false") + ";\n";
    else source += std::string("bool linear = biased > 0.0 ? ") + (minified ? "true : false" : "false : true") + ";\n";

    if (!levels) source += "vec4 value = dmLevel" + name + "(0, s, t, r, a, linear);\n";
    else
    {
        source += "int last = int(dmTextures[" + Number(slot * 2u) + "].w) - 1;\n";
        source += "float highest = min(uintBitsToFloat(" + filtering + ".z), float(last));\n";
        source += "float level = biased > 0.0 ? max(min(biased, highest), min(uintBitsToFloat(" + filtering + ".y), highest)) : 0.0;\n";

        if ((state & GpuGlsl::SAMPLER_MIP_LINEAR) == 0u)
        {
            source += "vec4 value = dmLevel" + name + "(min(int(floor(level + 0.5)), last), s, t, r, a, linear);\n";
        }
        else
        {
            source += "int lower = min(int(floor(level)), last);\nvec4 value = dmLevel" + name + "(lower, s, t, r, a, linear);\n";
            source += "float fraction = level - floor(level);\n";
            source += "if (fraction != 0.0) value += (dmLevel" + name + "(min(lower + 1, last), s, t, r, a, linear) - value) * fraction;\n";
        }
    }

    source += "return " + Swizzled(shape, "value") + ";\n}\n";
}

static void AppendGather(std::string& source, const std::string& name, Types::U32 slot, Types::U32 shape, Types::U32 state)
{
    static const char* const CORNERS[4][2] = { { "0", "1" }, { "1", "1" }, { "1", "0" }, { "0", "0" } };
    const std::string info = "dmTextures[" + Number(slot * 2u) + "]";

    source += "vec4 dmGather" + name + "(float s, float t, float r, float a, int component)\n{\n";
    source += "s = dmCoordinate(s);\nt = dmCoordinate(t);\nr = dmCoordinate(r);\nint layer = 0;\n";

    if ((shape & GpuGlsl::TEXTURE_CUBE) != 0u) source += "layer = dmCube(s, t, r, a, " + info + ".z);\n";
    else if ((shape & (GpuGlsl::TEXTURE_LAYERS | GpuGlsl::TEXTURE_VOLUME)) == GpuGlsl::TEXTURE_LAYERS) source += "layer = dmArrayLayer(" + info + ".z, r);\n";

    source += "ivec2 size = ivec2(" + info + ".xy);\n";
    source += (state & GpuGlsl::SAMPLER_UNNORMALIZED) != 0u ? "vec2 at = vec2(s, t);\n" : "vec2 at = vec2(s, t) * vec2(size);\n";
    source += "ivec2 first = ivec2(floor(at - 0.5));\nvec4 result, v;\nint x, y;\n";

    for (Types::U32 corner = 0; corner < 4u; ++corner)
    {
        source += std::string("x = first.x + ") + CORNERS[corner][0] + "; y = first.y + " + CORNERS[corner][1] + ";\n";
        source += "v = dmStored" + Number(slot) + "(0, layer, ivec2(" + Wrapped(state & 7u, "x", "size.x") + ", " + Wrapped((state >> 3) & 7u, "y", "size.y") + "));\n";

        if ((state & 7u) == 3u) source += "if (x < 0 || x >= size.x) v = vec4(0.0);\n";
        if (((state >> 3) & 7u) == 3u) source += "if (y < 0 || y >= size.y) v = vec4(0.0);\n";

        source += "v = " + Swizzled(shape, "v") + ";\nresult[" + Number(corner) + "] = v[component];\n";
    }

    source += "return result;\n}\n";
}

static void AppendSamplings(std::string& source, const GpuGlsl::Variant& variant, const std::vector<Ir3Glsl::Sampling>& samplings)
{
    std::set<Types::U32> images;
    std::set<std::string> written;

    if (!samplings.empty()) source += SAMPLING;

    for (const Ir3Glsl::Sampling& sampling : samplings)
    {
        const Types::U32 shape = variant.textures[sampling.texture];
        const Types::U32 state = variant.samplers[sampling.sampler];
        const std::string name = Number(sampling.texture) + "_" + Number(sampling.sampler);

        if (images.insert(sampling.texture).second)
        {
            source += "layout(binding = " + Number(sampling.texture) + ") uniform sampler2DArray dmImage" + Number(sampling.texture) + ";\n";
            AppendStored(source, sampling.texture, shape);
        }

        if (sampling.fetch)
        {
            if (written.insert("fetch" + Number(sampling.texture)).second) AppendFetch(source, sampling.texture, shape);

            continue;
        }

        if (sampling.gather)
        {
            if (written.insert("gather" + name).second) AppendGather(source, name, sampling.texture, shape, state);

            continue;
        }

        if (!written.insert("sample" + name).second) continue;

        AppendSlice(source, name, sampling.texture, state);
        AppendLevel(source, name, sampling.texture, shape, state);
        AppendSample(source, name, sampling.texture, sampling.sampler, shape, state);
    }
}

static void AppendPrefetch(std::string& source, const GpuGlsl::Variant& variant, const Ir3Glsl::Registers& registers, Types::U32 index)
{
    const GpuGlsl::Prefetch& prefetch = variant.prefetches[index];
    const std::string slot = Number(prefetch.texture);

    source += "{\nvec3 ps = dmPlane(" + Number(prefetch.source) + "u), pt = dmPlane(" + Number(prefetch.source + 1u) + "u);\n";
    source += "float s = ps.x + perspectiveI * ps.y + perspectiveJ * ps.z, t = pt.x + perspectiveI * pt.y + perspectiveJ * pt.z;\n";
    source += "vec4 texel = dmSample" + slot + "_" + Number(prefetch.sampler) + "(s, t, 0.0, 0.0, dmLod(" + slot + ", s, t));\n";

    for (Types::U32 component = 0; component < 4u; ++component)
    {
        if (((prefetch.mask >> component) & 1u) == 0u) continue;

        std::string value = std::string("texel.") + "xyzw"[component];

        if (prefetch.modulated != 0u) value += " * dmF(dmConst(" + Number(variant.modulate * 4u + component) + "))";

        const Types::U32 destination = prefetch.destination + component;

        source += (prefetch.half != 0u ? registers.StoreHalf(destination, "dmF2HZ(" + value + ")") : registers.StoreFull(destination, "dmU(" + value + ")")) + "\n";
    }

    source += "}\n";
}

bool GpuGlsl::FragmentSource(const GpuGlsl::Variant& variant, const Ir3::Program* program, std::string& source, const char*& reason, Types::U32& reasonPc)
{
    Ir3Glsl::Output translated = {};
    std::vector<Ir3Glsl::Interface> interfaces;
    const Types::U32 none = GpuRegs::REGID_NONE;
    bool colors = false;

    for (Types::U32 kind = 0; kind < 6u; ++kind)
    {
        if (variant.ij[kind] != none) interfaces.push_back({ variant.ij[kind], 2u, false });
    }

    if (variant.fragCoord != none) interfaces.push_back({ variant.fragCoord, 2u, false });
    if (variant.fragDepth != none) interfaces.push_back({ variant.fragDepth, 2u, false });
    if (variant.face != none) interfaces.push_back({ variant.face, 1u, true });
    if (variant.depthOutput != none) interfaces.push_back({ variant.depthOutput, 1u, false });

    for (Types::U32 index = 0; index < variant.prefetchCount; ++index)
    {
        interfaces.push_back({ variant.prefetches[index].destination, 4u, variant.prefetches[index].half != 0u });
    }

    for (const GpuGlsl::Target& target : variant.targets)
    {
        if (target.enabled == 0u) continue;

        interfaces.push_back({ target.regid, 4u, target.half != 0u });
        colors = true;
    }

    if (variant.second.enabled != 0u) interfaces.push_back({ variant.second.regid, 4u, variant.second.half != 0u });

    Ir3Msl::Bindings bindings = {};

    reason = nullptr;
    reasonPc = 0u;
    translated.registers.Reset(program != nullptr && program->mergedRegs);

    if (program != nullptr)
    {
        if (!Ir3Msl::AssignBindings(*program, bindings))
        {
            reason = "too many bindings";

            return false;
        }

        const Ir3Glsl::Options options = { variant.skipPreamble != 0u, interfaces.data(), static_cast<Types::U32>(interfaces.size()) };

        if (!Ir3Glsl::Translate(*program, bindings, options, translated))
        {
            reason = translated.reason != nullptr ? translated.reason : "empty program";
            reasonPc = translated.failedPc;

            return false;
        }
    }

    std::vector<Ir3Glsl::Sampling> samplings = translated.samplings;

    for (Types::U32 index = 0; index < variant.prefetchCount; ++index)
    {
        samplings.push_back({ variant.prefetches[index].texture, variant.prefetches[index].sampler, false, false });
    }

    source = "#version 460 core\n";
    source += COMMON;
    source += "layout(std140, binding = 0) uniform DmConsts { uvec4 dmConsts[" + Number(variant.constVectors) + "]; };\n";
    source += "layout(std430, binding = 1) readonly buffer DmPlanes { uint dmPlanes[]; };\n";
    source += "layout(std430, binding = 2) readonly buffer DmUboData { uint dmUboData[]; };\n";
    source += "uint dmPlaneBase;\nbool dmKilled = false;\n";
    source += "uint dmConst(int i) { return dmConsts[i >> 2][i & 3]; }\n";
    source += "vec3 dmPlane(uint i) { uint at = dmPlaneBase + i * 3u; return uintBitsToFloat(uvec3(dmPlanes[at], dmPlanes[at + 1u], dmPlanes[at + 2u])); }\n";
    source += "uint dmUbo(int slot, uint at) { return at + 4u > dmUbos[slot].y ? 0u : dmUboData[dmUbos[slot].x + (at >> 2)]; }\n";
    source += Ir3Glsl::Runtime();

    AppendSamplings(source, variant, samplings);

    for (Types::U32 index = 0; index < GpuGlsl::TARGETS; ++index)
    {
        if (variant.targets[index].enabled == 0u) continue;

        source += "layout(location = " + Number(index) + (variant.second.enabled != 0u ? ", index = 0" : "") + ") out vec4 dmColor" + Number(index) + ";\n";
    }

    if (variant.second.enabled != 0u) source += "layout(location = 0, index = 1) out vec4 dmSecond;\n";

    source += "void main()\n{\n";
    source += "DmTriangle triangle = dmTriangles[gl_PrimitiveID];\ndmPlaneBase = uint(gl_PrimitiveID) * dmPlaneStride;\n";
    source += "ivec2 pixel = ivec2(gl_FragCoord.xy) + dmOffset;\n";
    source += "double e1 = triangle.edge1.x + double(pixel.x) * triangle.edge1.y + double(pixel.y) * triangle.edge1.z;\n";
    source += "double e2 = triangle.edge2.x + double(pixel.x) * triangle.edge2.y + double(pixel.y) * triangle.edge2.z;\n";
    source += "double l1 = e1 * triangle.edge2.w, l2 = e2 * triangle.edge2.w, l0 = (triangle.edge1.w - e1 - e2) * triangle.edge2.w;\n";
    source += "float linearI = float(l1), linearJ = float(l2), perspectiveI = linearI, perspectiveJ = linearJ;\n";

    if (variant.fragDepth != none) source += "double weight = l0 * triangle.inverseW.x + l1 * triangle.inverseW.y + l2 * triangle.inverseW.z;\n";

    source += "if ((triangle.flags & 2u) == 0u)\n{\n";
    source += "double w = l0 * triangle.inverseW.x + l1 * triangle.inverseW.y + l2 * triangle.inverseW.z;\n";
    source += "if (w != 0.0) { perspectiveI = float(l1 * triangle.inverseW.y / w); perspectiveJ = float(l2 * triangle.inverseW.z / w); }\n}\n";
    source += translated.registers.Declarations();
    source += "bool p0 = false, p1 = false, p2 = false, p3 = false, pm = false;\nint a0 = 0;\nuint a1 = 0u;\n";

    if (program != nullptr)
    {
        for (Types::U32 kind = 0; kind < 6u; ++kind)
        {
            if (variant.ij[kind] == none) continue;

            const bool perspective = (kind & 1u) == 0u;

            source += translated.registers.StoreFull(variant.ij[kind], perspective ? "dmU(perspectiveI)" : "dmU(linearI)") + "\n";
            source += translated.registers.StoreFull(variant.ij[kind] + 1u, perspective ? "dmU(perspectiveJ)" : "dmU(linearJ)") + "\n";
        }

        if (variant.fragCoord != none)
        {
            const std::string scale = " << " + Number(GpuDraw::FRAG_COORD_SUBPIXEL_SHIFT) + ") + " + Number(GpuDraw::FRAG_COORD_CENTER) + "u";

            source += translated.registers.StoreFull(variant.fragCoord, "(uint(pixel.x)" + scale) + "\n";
            source += translated.registers.StoreFull(variant.fragCoord + 1u, "(uint(pixel.y)" + scale) + "\n";
        }

        if (variant.face != none) source += translated.registers.StoreHalf(variant.face, "((triangle.flags & 1u) != 0u ? 0xffffu : 0u)") + "\n";

        if (variant.fragDepth != none)
        {
            source += translated.registers.StoreFull(variant.fragDepth, "dmU(float(l0 * double(triangle.depth.w) + l1 * double(triangle.windowZ.x) + "
                                                                        "l2 * double(triangle.windowZ.y)))") + "\n";
            source += translated.registers.StoreFull(variant.fragDepth + 1u, "dmU(float(weight))") + "\n";
        }

        for (Types::U32 index = 0; index < variant.prefetchCount; ++index) AppendPrefetch(source, variant, translated.registers, index);

        source += translated.body;

        if (translated.kills) source += "if (dmKilled) discard;\n";
    }

    if (variant.depthMode != GpuGlsl::DEPTH_NONE)
    {
        if (variant.depthOutput != none && program != nullptr) source += "float z = dmF(" + translated.registers.Full(variant.depthOutput) + ");\n";
        else source += "float z = fma(float(e1), triangle.depth.y, fma(float(e2), triangle.depth.z, triangle.depth.x));\n";

        source += "if (dmDepthClamp != 0u) z = clamp(z, dmDepthRange.x, dmDepthRange.y);\n";

        if (variant.depthMode == GpuGlsl::DEPTH_16) source += "gl_FragDepth = floor(fma(clamp(z, 0.0, 1.0), 65535.0, 0.5)) / 65536.0;\n";
        else if (variant.depthMode == GpuGlsl::DEPTH_24) source += "gl_FragDepth = floor(fma(clamp(z, 0.0, 1.0), 16777215.0, 0.5)) / 16777216.0;\n";
        else source += "gl_FragDepth = z;\n";
    }

    for (Types::U32 index = 0; index < GpuGlsl::TARGETS && colors; ++index)
    {
        const GpuGlsl::Target& target = variant.targets[index];

        if (target.enabled == 0u) continue;

        std::string components[4];

        for (Types::U32 component = 0; component < 4u; ++component)
        {
            if (index == 0u && variant.constColor != GpuGlsl::NO_SLOT)
            {
                components[component] = "dmF(dmConst(" + Number(variant.constColor * 4u + component) + "))";
                if (target.half != 0u) components[component] = "dmH2F(dmF2HZ(" + components[component] + "))";
                if (target.clamped != 0u) components[component] = "dmSat(" + components[component] + ")";
            }
            else components[component] = OutputComponent(translated.registers, target, component);
        }

        source += "dmColor" + Number(index) + " = " + StoredColor(components, target.swap) + ";\n";
    }

    if (variant.second.enabled != 0u)
    {
        std::string components[4];

        for (Types::U32 component = 0; component < 4u; ++component) components[component] = OutputComponent(translated.registers, variant.second, component);

        source += "dmSecond = " + StoredColor(components, variant.second.swap) + ";\n";
    }

    source += "}\n";

    // Só para o texto ser outro: cada combinação é um programa à parte, aquecido com o próprio estado.
    for (const GpuGlsl::Target& target : variant.targets)
    {
        if (target.enabled != 0u && target.output != 0u) source += "// output " + std::to_string(&target - variant.targets) + " " + std::to_string(target.output) + "\n";
    }

    return true;
}
