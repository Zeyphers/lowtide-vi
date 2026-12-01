// Los sombreadores ya traducidos para la tarjeta, leídos de una caché en disco que el
// usuario llenó antes con el traductor de la capa de referencia.
//
// La caché nombra cada entrada por el contenido del sombreador de consola y por una
// huella de 32 bytes del traductor que la escribió y de sus ajustes. Esa huella es un
// dato de quien llenó la caché: se da desde fuera (carpeta local), aquí no se calcula.
// Una misma carpeta puede tener entradas de varias huellas (traducciones hechas con
// ajustes distintos): se dan por orden de preferencia y vale la primera que aparezca.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "blake3.h"

namespace lt::graphics::host {

// De dónde lee el sombreador traducido un dato que la consola le daba por registro.
struct UserData {
    std::uint32_t index = 0;
    std::uint32_t slot = 0;
    std::uint32_t root = 0; // 0 constantes, 1 vista suelta, 2 tabla, 3 muestreador inmediato, 4 y 5 montones
    std::uint32_t dword = 0;
};

struct StaticSampler {
    std::uint32_t filter = 0;
    std::uint32_t address[3] = {};
    float mip_bias = 0;
    std::uint32_t max_anisotropy = 0;
    std::uint32_t comparison = 0;
    std::uint32_t border = 0;
    float min_lod = 0;
    float max_lod = 0;
};

struct RootIndexedView {
    std::uint32_t table_slot = 0;
    std::uint32_t constant_slot = 0;
    std::uint32_t constant_dword = 0;
    std::uint32_t byte_offset = 0;
    std::uint32_t shift = 0;
};

// Las etapas, con el número que les da la caché.
enum class Stage : std::uint32_t { ls, hs, es, gs, vs, ps, ms, cs };

struct Translated {
    Stage stage = Stage::vs;
    std::vector<std::uint8_t> code; // el contenedor que la tarjeta acepta tal cual
    std::vector<UserData> user_data;
    std::vector<std::array<std::uint32_t, 4>> samplers;
    std::vector<StaticSampler> static_samplers;
    std::vector<std::uint8_t> root_cbvs;
    std::vector<std::uint8_t> root_srvs;
    std::vector<std::uint8_t> root_uavs;
    std::vector<RootIndexedView> root_indexed_views;
    bool analysed = false;             // si se sabe en qué recursos escribe
    std::vector<std::uint8_t> written; // uno por recurso usado: 1 si escribe en él
};

enum class Found {
    translated,
    refused, // el traductor dejó dicho que no sabe traducirlo
    missing, // la caché no lo tiene
    damaged, // el archivo está pero no se deja leer
};

// Una entrada tal como está en disco.
Found decode(std::span<const std::uint8_t> entry, Translated& out, std::string& reason);
// La entrada de un archivo de la caché.
Found read_entry(const std::filesystem::path& file, Translated& out, std::string& reason);
// Lo contrario, para las pruebas y para quien llene una caché propia.
std::vector<std::uint8_t> encode(const Translated& shader);

class ShaderStore {
public:
    // `versions` gives, per fingerprint, the entry version that translator wrote with
    // (Whiplash writes 2; Victory and other forks, 1). Missing entries mean 2.
    ShaderStore(std::filesystem::path folder, std::vector<Digest> translations,
                std::vector<std::uint32_t> versions = {});

    // El resumen del contenido de un sombreador de consola: su nombre en todas partes.
    static Digest name(std::span<const std::uint8_t> console_code);
    std::filesystem::path path_of(std::span<const std::uint8_t> console_code, std::size_t translation = 0) const;
    // Con cuál de las huellas está (su posición), o -1.
    int has(std::span<const std::uint8_t> console_code) const;
    Found find(std::span<const std::uint8_t> console_code, Translated& out, std::string& reason) const;
    std::size_t translations() const { return translations_.size(); }

    const std::filesystem::path& folder() const { return folder_; }

private:
    std::filesystem::path folder_;
    std::vector<Digest> translations_;
    std::vector<std::uint32_t> versions_;
};

// El almacén en uso, si se ha dado uno (lt::graphics::set_shader_cache).
void use_store(std::unique_ptr<ShaderStore> store);
const ShaderStore* store();

std::string hex(std::span<const std::uint8_t> bytes);
bool from_hex(std::string_view text, Digest& out);

} // namespace lt::graphics::host
