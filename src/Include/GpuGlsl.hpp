#pragma once

#include "Ir3.hpp"
#include "Types.hpp"

#include <string>

// Monta os shaders do backend OpenGL (Platform/GpuGl.cpp) em volta do corpo traduzido por Ir3Glsl.
namespace GpuGlsl
{
    static constexpr Types::U32 TARGETS = 8u;
    static constexpr Types::U32 PREFETCHES = 4u;
    static constexpr Types::U32 SLOTS = 32u;
    static constexpr Types::U32 UBOS = 16u;
    static constexpr Types::U32 NO_SLOT = 0x1FFu;

    static constexpr Types::U32 DEPTH_NONE = 0u;
    static constexpr Types::U32 DEPTH_16 = 1u;
    static constexpr Types::U32 DEPTH_24 = 2u;
    static constexpr Types::U32 DEPTH_FLOAT = 3u;

    // O que da textura e do amostrador vira texto do shader. A amostragem genérica custa segundos ao compilador da AMD no primeiro
    // uso; com a forma fixa são algumas instruções. Os 12 bits baixos são a troca de canais, 3 por componente.
    static constexpr Types::U32 TEXTURE_SRGB = 1u << 12;
    static constexpr Types::U32 TEXTURE_CUBE = 1u << 13;
    static constexpr Types::U32 TEXTURE_VOLUME = 1u << 14;
    static constexpr Types::U32 TEXTURE_WINDOW = 1u << 15; // lida da GMEM: fora do ladrilho devolve zero
    static constexpr Types::U32 TEXTURE_LEVELS = 1u << 16;
    static constexpr Types::U32 TEXTURE_LAYERS = 1u << 17;
    static constexpr Types::U32 TEXTURE_USED = 1u << 31;
    static constexpr Types::U32 SWIZZLE_IDENTITY = 0x688u;

    static constexpr Types::U32 SAMPLER_MAG_LINEAR = 1u << 9;
    static constexpr Types::U32 SAMPLER_MIN_LINEAR = 1u << 10;
    static constexpr Types::U32 SAMPLER_MIP_LINEAR = 1u << 11;
    static constexpr Types::U32 SAMPLER_UNNORMALIZED = 1u << 12;

    static constexpr Types::U32 TRIANGLE_BACK = 1u;
    static constexpr Types::U32 TRIANGLE_AFFINE = 2u;

    static constexpr Types::U32 BINDING_CONSTS = 0u;
    static constexpr Types::U32 BINDING_PARAMS = 1u;
    static constexpr Types::U32 BINDING_TRIANGLES = 0u;
    static constexpr Types::U32 BINDING_PLANES = 1u;
    static constexpr Types::U32 BINDING_UBOS = 2u;

    // std430 e std140 dão o mesmo desenho de memória que estes structs.
    struct Triangle
    {
        double edge1[4]; // valor em (0,0), passo em x, passo em y, área com sinal
        double edge2[4]; // idem, inverso da área
        double inverseW[4];
        float depth[4]; // z0, (z1-z0)/área, (z2-z0)/área, z da janela do vértice 0
        float windowZ[4];
        Types::I32 corners[6]; // em 1/256 de pixel
        Types::U32 flags;
        Types::U32 reserved;
    };

    static_assert(sizeof(Triangle) == 160u);

    struct Params
    {
        Types::I32 offsetX;
        Types::I32 offsetY;
        Types::U32 planeStride;
        Types::U32 booleanMask;
        float width;
        float height;
        float shiftX;
        float shiftY;
        float clampMin;
        float clampMax;
        Types::U32 depthClamp;
        Types::U32 reserved;
        Types::U32 ubos[UBOS][4];      // palavra inicial, bytes
        Types::U32 textures[SLOTS][8]; // largura, altura, camadas, níveis; janela x, janela y
        Types::U32 samplers[SLOTS][4]; // viés, menor e maior nível
    };

    struct Prefetch
    {
        Types::U32 source;
        Types::U32 texture;
        Types::U32 sampler;
        Types::U32 destination;
        Types::U32 mask;
        Types::U32 half;
        Types::U32 modulated;
    };

    struct Target
    {
        Types::U32 enabled;
        Types::U32 regid;
        Types::U32 half;
        Types::U32 clamped;
        Types::U32 swap;
        // Não muda o que o shader calcula, mas o driver da AMD gera outro código conforme os canais gravados. 0 é o caso comum.
        Types::U32 output;
    };

    // Tudo o que muda o texto do shader. É comparado e resumido como palavras, então só tem U32/U64.
    struct Variant
    {
        Types::U64 program;
        Types::U32 hasProgram;
        Types::U32 skipPreamble;
        Types::U32 constVectors;
        Types::U32 ij[6];
        Types::U32 fragCoord;
        Types::U32 fragDepth;
        Types::U32 face;
        Types::U32 depthOutput;
        Types::U32 depthMode;
        Types::U32 constColor;
        Types::U32 modulate;
        Types::U32 prefetchCount;
        Prefetch prefetches[PREFETCHES];
        Target targets[TARGETS];
        Target second;
        Types::U32 textures[SLOTS]; // TEXTURE_*
        Types::U32 samplers[SLOTS]; // SAMPLER_* e as dobras, 3 bits por eixo
    };

    Types::U64 Key(const Variant& variant);
    const char* VertexSource();
    bool FragmentSource(const Variant& variant, const Ir3::Program* program, std::string& source, const char*& reason, Types::U32& reasonPc);
}
