#include "GlProgramCache.hpp"

#include "Log.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
struct Header
{
    Types::U32 magic;
    Types::U32 format;
    Types::U64 bytes;
    Types::U64 digest;
};
}

static constexpr Types::U32 MAGIC = 0x31504C47u; // muda junto com o cabeçalho
static constexpr Types::U32 RECIPE_MAGIC = 0x31524C47u;
static constexpr Types::U64 MAX_BYTES = 64ull << 20;
static constexpr std::size_t MAX_RECIPES = 256u;
static constexpr const char* BINARY_EXTENSION = ".bin";
static constexpr const char* RECIPE_EXTENSION = ".rec";

static std::filesystem::path directory;
static bool enabled;

static Types::U64 Digest(const void* data, std::size_t bytes, Types::U64 hash)
{
    const Types::U8* at = static_cast<const Types::U8*>(data);

    for (std::size_t index = 0; index < bytes; ++index) hash = (hash ^ at[index]) * 0x100000001B3ull;

    return hash ^ (hash >> 32);
}

static std::string Hex(Types::U64 value)
{
    char text[17];

    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));

    return text;
}

void GlProgramCache::Open()
{
    const char* chosen = std::getenv(GlProgramCache::DIRECTORY_ENV);
    const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
    GLint formats = 0;

    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);

    if (formats == 0 || (chosen != nullptr && std::strcmp(chosen, "0") == 0) || (chosen == nullptr && local == nullptr)) return;

    std::string driver;

    for (const GLenum name : { GL_VENDOR, GL_RENDERER, GL_VERSION }) driver += reinterpret_cast<const char*>(glGetString(name));

    std::error_code error;

    directory = chosen != nullptr ? std::filesystem::path(chosen) : std::filesystem::path(local) / L"dm2q-emu" / L"gpu-shaders";
    directory /= Hex(Digest(driver.data(), driver.size(), 0xCBF29CE484222325ull));
    std::filesystem::create_directories(directory, error);
    enabled = !error;

    if (!enabled) LOG_WARN(Log::Category::Device, "gpu gl: the shader cache folder cannot be created, shaders are compiled at every start");
}

// Dois resumos de 64 bits com sementes diferentes: um choque de nome faria desenhar com o shader errado.
static std::filesystem::path FileFor(const std::string& source, const char* extension)
{
    return directory / (Hex(Digest(source.data(), source.size(), 0xCBF29CE484222325ull)) + Hex(Digest(source.data(), source.size(), 0x9E3779B97F4A7C15ull)) + extension);
}

// Escreve ao lado e troca o nome: outro emulador aberto nunca lê um arquivo pela metade.
static void Replace(const std::filesystem::path& path, const Header& header, const void* data)
{
    std::filesystem::path partial = path;

    partial += "." + std::to_string(GetCurrentProcessId());

    std::FILE* file = _wfopen(partial.c_str(), L"wb");

    if (file == nullptr) return;

    const bool stored = std::fwrite(&header, sizeof(header), 1, file) == 1u && std::fwrite(data, 1, header.bytes, file) == header.bytes;
    const bool closed = std::fclose(file) == 0;

    if (!stored || !closed || !MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(partial.c_str());
}

static bool ReadWhole(const std::filesystem::path& path, Types::U32 magic, Header& header, std::vector<Types::U8>& data)
{
    std::FILE* file = _wfopen(path.c_str(), L"rb");

    if (file == nullptr) return false;

    bool whole = std::fread(&header, sizeof(header), 1, file) == 1u && header.magic == magic && header.bytes != 0u && header.bytes <= MAX_BYTES;

    if (whole)
    {
        data.resize(header.bytes);
        whole = std::fread(data.data(), 1, data.size(), file) == data.size() && Digest(data.data(), data.size(), header.format) == header.digest;
    }

    std::fclose(file);

    return whole;
}

bool GlProgramCache::Load(const std::string& source, GLuint program)
{
    if (!enabled) return false;

    Header header = {};
    std::vector<Types::U8> data;

    if (!ReadWhole(FileFor(source, BINARY_EXTENSION), MAGIC, header, data)) return false;

    GLint linked = 0;

    glProgramBinary(program, header.format, data.data(), static_cast<GLsizei>(data.size()));
    glGetProgramiv(program, GL_LINK_STATUS, &linked);

    return linked != 0;
}

void GlProgramCache::Store(const std::string& source, GLuint program)
{
    GLint length = 0;

    if (!enabled) return;

    glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);

    if (length <= 0) return;

    std::vector<Types::U8> data(static_cast<std::size_t>(length));
    GLenum format = 0;
    GLsizei written = 0;

    glGetProgramBinary(program, length, &written, &format, data.data());

    if (written <= 0) return;

    const Header header = { MAGIC, format, static_cast<Types::U64>(written), Digest(data.data(), static_cast<std::size_t>(written), format) };

    Replace(FileFor(source, BINARY_EXTENSION), header, data.data());
}

void GlProgramCache::Remember(const GlProgramCache::Recipe& recipe)
{
    if (!enabled) return;

    const std::filesystem::path path = FileFor(recipe.source, RECIPE_EXTENSION);
    std::error_code error;

    if (std::filesystem::exists(path, error))
    {
        std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), error);

        return;
    }

    std::vector<Types::U8> data = recipe.state;

    data.insert(data.end(), recipe.source.begin(), recipe.source.end());

    // "format" leva o tamanho do estado, que separa as duas partes.
    const Types::U32 split = static_cast<Types::U32>(recipe.state.size());

    Replace(path, { RECIPE_MAGIC, split, data.size(), Digest(data.data(), data.size(), split) }, data.data());
}

std::vector<GlProgramCache::Recipe> GlProgramCache::Recall(std::size_t stateBytes)
{
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    std::vector<GlProgramCache::Recipe> recipes;
    std::error_code error;

    if (!enabled) return recipes;

    for (std::filesystem::directory_iterator entry(directory, error), end; !error && entry != end; entry.increment(error))
    {
        std::error_code unreadable;

        if (entry->path().extension() == RECIPE_EXTENSION) files.emplace_back(entry->last_write_time(unreadable), entry->path());
    }

    std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) { return left.first > right.first; });
    if (files.size() > MAX_RECIPES) files.resize(MAX_RECIPES);

    for (const auto& file : files)
    {
        Header header = {};
        std::vector<Types::U8> data;

        if (!ReadWhole(file.second, RECIPE_MAGIC, header, data) || header.format != stateBytes || data.size() <= stateBytes) continue;

        const auto split = data.begin() + static_cast<std::ptrdiff_t>(stateBytes);

        recipes.push_back({ std::string(split, data.end()), std::vector<Types::U8>(data.begin(), split) });
    }

    return recipes;
}
