#include "shaders.h"

#include <cstring>
#include <fstream>

namespace lt::graphics::host {

namespace {

constexpr char magic_shader[4] = {'V', 'S', 'H', '1'};
constexpr char magic_refusal[4] = {'V', 'S', 'R', '1'};
constexpr char entry_kind[] = "shader.dxil"; // con su cero final
constexpr std::uint32_t default_entry_version = 2;

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> bytes)
        : bytes_(bytes)
    {
    }

    bool take(std::size_t count, std::span<const std::uint8_t>& out)
    {
        if (count > bytes_.size()) {
            return false;
        }
        out = bytes_.first(count);
        bytes_ = bytes_.subspan(count);
        return true;
    }

    bool word(std::uint32_t& out)
    {
        std::span<const std::uint8_t> raw;
        if (!take(4, raw)) {
            return false;
        }
        std::memcpy(&out, raw.data(), 4);
        return true;
    }

    bool real(float& out)
    {
        std::uint32_t bits = 0;
        if (!word(bits)) {
            return false;
        }
        std::memcpy(&out, &bits, 4);
        return true;
    }

    bool list(std::vector<std::uint8_t>& out)
    {
        std::uint32_t count = 0;
        std::span<const std::uint8_t> raw;
        if (!word(count) || !take(count, raw)) {
            return false;
        }
        out.assign(raw.begin(), raw.end());
        return true;
    }

    // Cuántos elementos de `words` palabras caben como mucho en lo que queda.
    bool count(std::uint32_t& out, std::size_t words)
    {
        return word(out) && std::size_t{out} <= bytes_.size() / (words * 4);
    }

    bool empty() const { return bytes_.empty(); }

private:
    std::span<const std::uint8_t> bytes_;
};

bool decode_shader(Reader& in, Translated& out)
{
    std::uint32_t stage = 0;
    if (!in.word(stage) || stage > static_cast<std::uint32_t>(Stage::cs) || !in.list(out.code)) {
        return false;
    }
    out.stage = static_cast<Stage>(stage);

    std::uint32_t count = 0;
    if (!in.count(count, 4)) {
        return false;
    }
    out.user_data.resize(count);
    for (UserData& data : out.user_data) {
        if (!in.word(data.index) || !in.word(data.slot) || !in.word(data.root) || !in.word(data.dword) || data.slot > 255) {
            return false;
        }
    }
    if (!in.count(count, 4)) {
        return false;
    }
    out.samplers.resize(count);
    for (auto& sampler : out.samplers) {
        for (std::uint32_t& value : sampler) {
            if (!in.word(value)) {
                return false;
            }
        }
    }
    if (!in.count(count, 10)) {
        return false;
    }
    out.static_samplers.resize(count);
    for (StaticSampler& sampler : out.static_samplers) {
        if (!in.word(sampler.filter) || !in.word(sampler.address[0]) || !in.word(sampler.address[1]) ||
            !in.word(sampler.address[2]) || !in.real(sampler.mip_bias) || !in.word(sampler.max_anisotropy) ||
            !in.word(sampler.comparison) || !in.word(sampler.border) || !in.real(sampler.min_lod) ||
            !in.real(sampler.max_lod)) {
            return false;
        }
    }
    if (!in.list(out.root_cbvs) || !in.list(out.root_srvs) || !in.list(out.root_uavs)) {
        return false;
    }
    if (!in.count(count, 5)) {
        return false;
    }
    out.root_indexed_views.resize(count);
    for (RootIndexedView& view : out.root_indexed_views) {
        if (!in.word(view.table_slot) || !in.word(view.constant_slot) || !in.word(view.constant_dword) ||
            !in.word(view.byte_offset) || !in.word(view.shift) || view.table_slot > 255 || view.constant_slot > 255 ||
            view.shift >= 32) {
            return false;
        }
    }
    // Una entrada de antes acaba aquí: no se sabe en qué escribe.
    out.analysed = false;
    out.written.clear();
    if (!in.empty()) {
        std::uint32_t analysed = 0;
        if (!in.word(analysed) || analysed > 1) {
            return false;
        }
        if (analysed == 1) {
            if (!in.list(out.written)) {
                return false;
            }
            out.analysed = true;
        }
    }
    return in.empty();
}

void put(std::vector<std::uint8_t>& out, std::uint32_t value)
{
    const std::uint8_t* raw = reinterpret_cast<const std::uint8_t*>(&value);
    out.insert(out.end(), raw, raw + 4);
}

void put(std::vector<std::uint8_t>& out, float value)
{
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, 4);
    put(out, bits);
}

void put_list(std::vector<std::uint8_t>& out, const std::vector<std::uint8_t>& list)
{
    put(out, static_cast<std::uint32_t>(list.size()));
    out.insert(out.end(), list.begin(), list.end());
}

std::unique_ptr<ShaderStore> g_store;

} // namespace

Found decode(std::span<const std::uint8_t> entry, Translated& out, std::string& reason)
{
    if (entry.size() >= 8 && std::memcmp(entry.data(), magic_refusal, 4) == 0) {
        std::uint32_t size = 0;
        std::memcpy(&size, entry.data() + 4, 4);
        if (size == 0 || size != entry.size() - 8) {
            return Found::damaged;
        }
        reason.assign(reinterpret_cast<const char*>(entry.data()) + 8, size);
        return Found::refused;
    }
    if (entry.size() < 4 || std::memcmp(entry.data(), magic_shader, 4) != 0) {
        return Found::damaged;
    }
    Reader in(entry.subspan(4));
    Translated read;
    if (!decode_shader(in, read)) {
        return Found::damaged;
    }
    out = std::move(read);
    return Found::translated;
}

std::vector<std::uint8_t> encode(const Translated& shader)
{
    std::vector<std::uint8_t> out(magic_shader, magic_shader + 4);
    put(out, static_cast<std::uint32_t>(shader.stage));
    put_list(out, shader.code);
    put(out, static_cast<std::uint32_t>(shader.user_data.size()));
    for (const UserData& data : shader.user_data) {
        put(out, data.index);
        put(out, data.slot);
        put(out, data.root);
        put(out, data.dword);
    }
    put(out, static_cast<std::uint32_t>(shader.samplers.size()));
    for (const auto& sampler : shader.samplers) {
        for (const std::uint32_t value : sampler) {
            put(out, value);
        }
    }
    put(out, static_cast<std::uint32_t>(shader.static_samplers.size()));
    for (const StaticSampler& sampler : shader.static_samplers) {
        put(out, sampler.filter);
        put(out, sampler.address[0]);
        put(out, sampler.address[1]);
        put(out, sampler.address[2]);
        put(out, sampler.mip_bias);
        put(out, sampler.max_anisotropy);
        put(out, sampler.comparison);
        put(out, sampler.border);
        put(out, sampler.min_lod);
        put(out, sampler.max_lod);
    }
    put_list(out, shader.root_cbvs);
    put_list(out, shader.root_srvs);
    put_list(out, shader.root_uavs);
    put(out, static_cast<std::uint32_t>(shader.root_indexed_views.size()));
    for (const RootIndexedView& view : shader.root_indexed_views) {
        put(out, view.table_slot);
        put(out, view.constant_slot);
        put(out, view.constant_dword);
        put(out, view.byte_offset);
        put(out, view.shift);
    }
    put(out, std::uint32_t{shader.analysed ? 1u : 0u});
    if (shader.analysed) {
        put_list(out, shader.written);
    }
    return out;
}

ShaderStore::ShaderStore(std::filesystem::path folder, std::vector<Digest> translations,
                         std::vector<std::uint32_t> versions)
    : folder_(std::move(folder))
    , translations_(std::move(translations))
    , versions_(std::move(versions))
{
    versions_.resize(translations_.size(), default_entry_version);
}

Digest ShaderStore::name(std::span<const std::uint8_t> console_code)
{
    return blake3(console_code);
}

// El nombre de la entrada: el resumen de la clase de entrada, su versión, la huella del
// traductor y el sombreador de consola entero; los dos primeros dígitos son la carpeta.
std::filesystem::path ShaderStore::path_of(std::span<const std::uint8_t> console_code, std::size_t translation) const
{
    Blake3 hasher;
    hasher.update(entry_kind, sizeof(entry_kind));
    const std::uint32_t version = versions_.at(translation);
    hasher.update(&version, sizeof(version));
    hasher.update(translations_.at(translation));
    hasher.update(console_code);
    const std::string text = hex(hasher.finish());
    return folder_ / text.substr(0, 2) / text.substr(2);
}

int ShaderStore::has(std::span<const std::uint8_t> console_code) const
{
    for (std::size_t index = 0; index < translations_.size(); ++index) {
        std::error_code error;
        if (std::filesystem::is_regular_file(path_of(console_code, index), error)) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

Found ShaderStore::find(std::span<const std::uint8_t> console_code, Translated& out, std::string& reason) const
{
    const int which = has(console_code);
    if (which < 0) {
        return Found::missing;
    }
    return read_entry(path_of(console_code, static_cast<std::size_t>(which)), out, reason);
}

Found read_entry(const std::filesystem::path& path, Translated& out, std::string& reason)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return Found::missing;
    }
    const std::streamoff size = file.tellg();
    if (size <= 0) {
        return Found::damaged;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(bytes.data()), size);
    if (!file) {
        return Found::damaged;
    }
    return decode(bytes, out, reason);
}

void use_store(std::unique_ptr<ShaderStore> store)
{
    g_store = std::move(store);
}

const ShaderStore* store()
{
    return g_store.get();
}

std::string hex(std::span<const std::uint8_t> bytes)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t byte : bytes) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 15]);
    }
    return out;
}

bool from_hex(std::string_view text, Digest& out)
{
    if (text.size() != out.size() * 2) {
        return false;
    }
    for (std::size_t index = 0; index < text.size(); ++index) {
        const char c = text[index];
        const int value = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (value < 0) {
            return false;
        }
        std::uint8_t& byte = out[index / 2];
        byte = static_cast<std::uint8_t>(index % 2 == 0 ? value << 4 : byte | value);
    }
    return true;
}

} // namespace lt::graphics::host
