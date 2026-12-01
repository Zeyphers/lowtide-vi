// Prueba del almacén de sombreadores traducidos: el resumen con el que se nombran las
// entradas, la forma de una entrada en disco y la búsqueda en una carpeta.
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "check.h"
#include "host/shaders.h"

using namespace lt::graphics::host;

namespace {

namespace fs = std::filesystem;

// La entrada de las pruebas publicadas de BLAKE3: los bytes 0, 1, 2... 250, 0, 1...
std::vector<std::uint8_t> pattern(std::size_t size)
{
    std::vector<std::uint8_t> out(size);
    for (std::size_t index = 0; index < size; ++index) {
        out[index] = static_cast<std::uint8_t>(index % 251);
    }
    return out;
}

std::string digest_of(std::size_t size)
{
    return hex(blake3(pattern(size)));
}

void test_digest()
{
    LT_CHECK_EQ(digest_of(0), "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(1), "2d3adedff11b61f14c886e35afa036736dcd87a74d27b5c1510225d0f592e213"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(64), "4eed7141ea4a5cd4b788606bd23f46e212af9cacebacdc7d1f4c6dc7f2511b98"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(65), "de1e5fa0be70df6d2be8fffd0e99ceaa8eb6e8c93a63f2d8d1c30ecb6b263dee"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(1023), "10108970eeda3eb932baac1428c7a2163b0e924c9a9e25b35bba72b28f70bd11"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(1024), "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af7"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(1025), "d00278ae47eb27b34faecf67b4fe263f82d5412916c1ffd97c8cb7fb814b8444"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(2048), "e776b6028c7cd22a4d0ba182a8bf62205d2ef576467e838ed6f2529b85fba24a"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(2049), "5f4d72f40d7a5f82b15ca2b2e44b1de3c2ef86c426c95c1af0b6879522563030"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(3073), "7124b49501012f81cc7f11ca069ec9226cecb8a2c850cfe644e327d22d3e1cd3"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(4097), "9b4052b38f1c5fc8b1f9ff7ac7b27cd242487b3d890d15c96a1c25b8aa0fb995"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(7169), "a003fc7a51754a9b3c7fae0367ab3d782dccf28855a03d435f8cfe74605e7817"); // lt-guard: allow resumen publicado de BLAKE3
    LT_CHECK_EQ(digest_of(31744), "62b6960e1a44bcc1eb1a611a8d6235b6b4b78f32e7abc4fb4c6cdcce94895c47"); // lt-guard: allow resumen publicado de BLAKE3

    // Dado a trozos de cualquier tamaño sale lo mismo que de una vez.
    const std::vector<std::uint8_t> data = pattern(9000);
    const Digest whole = blake3(data);
    for (const std::size_t step : {std::size_t{1}, std::size_t{63}, std::size_t{64}, std::size_t{1000}, std::size_t{1024},
             std::size_t{4099}}) {
        Blake3 hasher;
        for (std::size_t at = 0; at < data.size(); at += step) {
            hasher.update(data.data() + at, std::min(step, data.size() - at));
        }
        LT_CHECK(hasher.finish() == whole);
    }
}

Translated sample()
{
    Translated shader;
    shader.stage = Stage::ps;
    shader.code = {'D', 'X', 'B', 'C', 1, 2, 3};
    shader.user_data = {UserData{8, 1, 2, 0}, UserData{9, 3, 0, 4}};
    shader.samplers = {{0x400, 0xc00000, 0x18f00000, 0}};
    StaticSampler sampler;
    sampler.filter = 0x15;
    sampler.address[0] = 1;
    sampler.address[1] = 2;
    sampler.address[2] = 3;
    sampler.mip_bias = -0.5f;
    sampler.max_anisotropy = 16;
    sampler.comparison = 4;
    sampler.border = 2;
    sampler.min_lod = 0.0f;
    sampler.max_lod = 12.0f;
    shader.static_samplers = {sampler};
    shader.root_cbvs = {2};
    shader.root_srvs = {0, 3};
    shader.root_uavs = {1};
    shader.root_indexed_views = {RootIndexedView{1, 2, 3, 32, 5}};
    shader.analysed = true;
    shader.written = {0, 1};
    return shader;
}

void test_entry()
{
    const Translated shader = sample();
    const std::vector<std::uint8_t> entry = encode(shader);
    Translated back;
    std::string reason;
    LT_CHECK(decode(entry, back, reason) == Found::translated);
    LT_CHECK(back.stage == Stage::ps);
    LT_CHECK(back.code == shader.code);
    LT_CHECK_EQ(back.user_data.size(), std::size_t{2});
    LT_CHECK_EQ(back.user_data[1].index, 9u);
    LT_CHECK_EQ(back.user_data[1].slot, 3u);
    LT_CHECK_EQ(back.user_data[1].dword, 4u);
    LT_CHECK_EQ(back.samplers[0][2], 0x18f00000u);
    LT_CHECK_EQ(back.static_samplers[0].max_anisotropy, 16u);
    LT_CHECK_EQ(back.static_samplers[0].mip_bias, -0.5f);
    LT_CHECK_EQ(back.static_samplers[0].max_lod, 12.0f);
    LT_CHECK(back.root_cbvs == shader.root_cbvs && back.root_srvs == shader.root_srvs && back.root_uavs == shader.root_uavs);
    LT_CHECK_EQ(back.root_indexed_views[0].byte_offset, 32u);
    LT_CHECK_EQ(back.root_indexed_views[0].shift, 5u);
    LT_CHECK(back.analysed && back.written == shader.written);
    LT_CHECK(encode(back) == entry);

    // Una entrada de antes, sin la parte de en qué escribe: vale, sin analizar.
    Translated plain = shader;
    plain.analysed = false;
    std::vector<std::uint8_t> old = encode(plain);
    old.resize(old.size() - 4);
    LT_CHECK(decode(old, back, reason) == Found::translated);
    LT_CHECK(!back.analysed && back.written.empty());

    // Cortada por cualquier sitio, o con algo de más, no vale.
    for (std::size_t size = 0; size < entry.size(); ++size) {
        if (size == old.size()) {
            continue;
        }
        Translated none;
        LT_CHECK(decode(std::span(entry).first(size), none, reason) == Found::damaged);
    }
    std::vector<std::uint8_t> longer = entry;
    longer.push_back(0);
    LT_CHECK(decode(longer, back, reason) == Found::damaged);

    // Un tamaño de lista disparatado no reserva memoria: es una entrada dañada.
    std::vector<std::uint8_t> huge = entry;
    const std::size_t count_at = 4 + 4 + 4 + shader.code.size();
    huge[count_at + 3] = 0x7f;
    LT_CHECK(decode(huge, back, reason) == Found::damaged);

    // Un rechazo guardado dice su motivo.
    std::vector<std::uint8_t> refusal = {'V', 'S', 'R', '1', 5, 0, 0, 0, 'n', 'o', ' ', 's', 'e'};
    LT_CHECK(decode(refusal, back, reason) == Found::refused);
    LT_CHECK_EQ(reason, "no se");
    refusal.push_back('!');
    LT_CHECK(decode(refusal, back, reason) == Found::damaged);
}

void write(const fs::path& path, const std::vector<std::uint8_t>& bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void test_store()
{
    const fs::path folder = fs::temp_directory_path() / "lt_shader_store_tests";
    fs::remove_all(folder);
    Digest translation{};
    translation.fill(7);
    Digest second = translation;
    second[31] = 9;
    const ShaderStore store(folder, {translation, second});
    const std::vector<std::uint8_t> console_code = pattern(1500);

    // El nombre de la entrada: el resumen de «shader.dxil», un cero, la versión 2, la
    // huella y el sombreador; dos dígitos de carpeta y el resto de archivo.
    std::vector<std::uint8_t> keyed = {'s', 'h', 'a', 'd', 'e', 'r', '.', 'd', 'x', 'i', 'l', 0, 2, 0, 0, 0};
    keyed.insert(keyed.end(), translation.begin(), translation.end());
    keyed.insert(keyed.end(), console_code.begin(), console_code.end());
    const std::string name = hex(blake3(keyed));
    const fs::path expected = folder / name.substr(0, 2) / name.substr(2);
    LT_CHECK(store.path_of(console_code) == expected);
    LT_CHECK_EQ(name.size(), std::size_t{64});

    Translated found;
    std::string reason;
    LT_CHECK_EQ(store.has(console_code), -1);
    LT_CHECK(store.find(console_code, found, reason) == Found::missing);

    // Con la segunda huella vale; si está también con la primera, gana la primera.
    Translated other_shader = sample();
    other_shader.code = {'o', 't', 'r', 'o'};
    write(store.path_of(console_code, 1), encode(other_shader));
    LT_CHECK(store.path_of(console_code, 1) != expected);
    LT_CHECK_EQ(store.has(console_code), 1);
    LT_CHECK(store.find(console_code, found, reason) == Found::translated && found.code == other_shader.code);

    write(expected, encode(sample()));
    LT_CHECK_EQ(store.has(console_code), 0);
    LT_CHECK(store.find(console_code, found, reason) == Found::translated);
    LT_CHECK(found.code == sample().code);

    // Otro traductor, otra entrada: la de este no le sirve.
    Digest other = translation;
    other[0] = 8;
    LT_CHECK_EQ(ShaderStore(folder, {other}).has(console_code), -1);
    // Y otro sombreador tampoco la encuentra.
    LT_CHECK_EQ(store.has(pattern(1501)), -1);

    // A translator that writes version 1 (Victory and its forks): same fingerprint, another
    // entry name; only a store that names that version finds it.
    std::vector<std::uint8_t> keyed_v1 = keyed;
    keyed_v1[12] = 1;
    const std::string name_v1 = hex(blake3(keyed_v1));
    const ShaderStore store_v1(folder, {translation}, {1});
    LT_CHECK(store_v1.path_of(console_code) == folder / name_v1.substr(0, 2) / name_v1.substr(2));
    LT_CHECK_EQ(store_v1.has(console_code), -1);
    write(store_v1.path_of(console_code), encode(other_shader));
    LT_CHECK_EQ(store_v1.has(console_code), 0);
    LT_CHECK(store_v1.find(console_code, found, reason) == Found::translated && found.code == other_shader.code);
    // Without versions, the usual 2.
    LT_CHECK(ShaderStore(folder, {translation}).path_of(console_code) == expected);

    write(expected, {'V', 'S', 'H', '1', 9});
    LT_CHECK(store.find(console_code, found, reason) == Found::damaged);
    fs::remove_all(folder);

    Digest read{};
    LT_CHECK(from_hex(hex(translation), read) && read == translation);
    LT_CHECK(!from_hex("07", read));
    LT_CHECK(!from_hex(std::string(64, 'g'), read));
}

} // namespace

int main()
{
    test_digest();
    test_entry();
    test_store();
    return lt_test::finish("shader_store");
}
