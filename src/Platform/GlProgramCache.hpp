#pragma once

#include "GlApi.hpp"
#include "Types.hpp"

#include <string>
#include <vector>

// Guarda em disco os programas que o driver já compilou, para a próxima partida não compilar nada. Cada um é um arquivo com o nome
// tirado do texto do shader, numa pasta por versão do driver: driver novo começa uma pasta nova, e nada velho é lido.
namespace GlProgramCache
{
    // Pasta do cache; "0" desliga. Sem ela, %LOCALAPPDATA%\dm2q-emu\gpu-shaders.
    static constexpr const char* DIRECTORY_ENV = "DM2Q_GPU_SHADER_CACHE";

    // Chamar com o contexto já corrente.
    void Open();
    // Liga o programa a partir do disco. Falso se não há arquivo ou se o driver o recusou.
    bool Load(const std::string& source, GLuint program);
    void Store(const std::string& source, GLuint program);

    // O binário não traz o código final da placa: o driver só o gera no primeiro draw. A receita guarda o que é preciso para refazer esse
    // draw na partida seguinte, antes de o guest pedir o shader. "state" é de quem chama; se o tamanho mudar, a receita é ignorada.
    struct Recipe
    {
        std::string source;
        std::vector<Types::U8> state;
    };

    // Grava, ou só renova a data se já existe: a data é a ordem de uso.
    void Remember(const Recipe& recipe);
    // As usadas por último primeiro.
    std::vector<Recipe> Recall(std::size_t stateBytes);
}
