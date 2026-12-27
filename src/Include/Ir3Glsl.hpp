#pragma once

#include "Ir3.hpp"
#include "Ir3Msl.hpp"
#include "Types.hpp"

#include <bitset>
#include <string>
#include <vector>

// Traduz um programa Ir3 para o corpo de um shader GLSL 4.60, com a mesma semântica de Ir3.cpp (o caminho por software manda).
// Quem monta o shader inteiro é o backend OpenGL (Platform/GpuGl.cpp); aqui só há texto, então compila em qualquer sistema.
namespace Ir3Glsl
{
    // Um registrador que o invólucro do estágio (entradas do rasterizador, cores de saída) lê ou escreve fora do programa.
    struct Interface
    {
        Types::U32 regid;
        Types::U32 count;
        bool half;
    };

    // Onde cada componente mora no texto. Com registradores mesclados, hr0.x/hr0.y são as metades de r0.x: só os componentes
    // usados dos dois jeitos pagam a junção de bits, os outros viram variáveis separadas.
    class Registers
    {
    public:
        void Reset(bool merged);
        void Use(Types::U32 component, bool half);
        void UseAll();

        std::string Full(Types::U32 component) const;
        std::string Half(Types::U32 component) const;
        std::string StoreFull(Types::U32 component, const std::string& value) const;
        std::string StoreHalf(Types::U32 component, const std::string& value) const;
        std::string Declarations() const;

        bool Indexed() const { return indexed; }
        bool Merged() const { return merged; }

    private:
        std::bitset<Ir3::FULL_COMPONENTS> full;
        std::bitset<Ir3::HALF_LIMIT> half;
        bool merged = false;
        bool indexed = false;
    };

    struct Options
    {
        bool skipPreamble;
        const Interface* interfaces;
        Types::U32 interfaceCount;
    };

    // Uma textura lida com um amostrador (ou sem nenhum, em isam). O backend escreve uma função para cada uso.
    struct Sampling
    {
        Types::U32 texture;
        Types::U32 sampler;
        bool gather;
        bool fetch;
    };

    struct Output
    {
        Registers registers;
        std::string body;
        std::vector<Sampling> samplings;
        bool kills;
        bool loops;
        Types::U32 failedPc;
        const char* reason;
    };

    // Funções que o corpo usa. O backend declara antes: uint dmConst(i), vec3 dmPlane(i), uint dmUbo(slot, byte),
    // vec4 dmSample<textura>_<amostrador>(s, t, r, a, lod), dmGather<textura>_<amostrador>(s, t, r, a, componente),
    // dmFetch<textura>(x, y, z, nível), dmBoolean e dmKilled.
    const char* Runtime();
    // O que o programa alcança de verdade. O tamanho que o driver declara vai além do "end", e o que há ali muda de um draw para outro
    // sem mudar o shader: por isso "key" resume só as instruções alcançadas.
    struct Reach
    {
        Types::U64 key;
        Types::U32 textures; // um bit por slot
    };

    Reach Examine(const Ir3::Program& program, const Ir3Msl::Bindings& bindings);
    bool Translate(const Ir3::Program& program, const Ir3Msl::Bindings& bindings, const Options& options, Output& output);
}
