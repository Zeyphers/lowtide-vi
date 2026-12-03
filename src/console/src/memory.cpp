#include "lt/console/memory.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <intrin.h>
#include <windows.h>

namespace lt::console {

namespace {

constexpr std::uint64_t mib = std::uint64_t{1} << 20;
constexpr std::uint64_t gib = std::uint64_t{1} << 30;

// Una página física de consola mide 64 KiB. Su número cuenta marcos de 4 KiB, así que
// siempre es múltiplo de 16; el juego guarda los números divididos entre 16.
constexpr std::size_t page_bytes = std::size_t{64} << 10;
constexpr std::size_t frames_per_page = page_bytes >> 12;

// Lo que la consola añade a los indicadores de reserva de Windows.
constexpr std::uint32_t kind_pages_2m = 1u << 29;      // páginas de 2 MiB
constexpr std::uint32_t kind_pages_64k_bit = 1u << 22; // con el anterior: páginas de 64 KiB
constexpr std::uint32_t kind_pages_64k = kind_pages_2m | kind_pages_64k_bit;
// Protecciones que Windows entiende. Por encima van los bits con los que la consola
// dice cómo llega a esa memoria cada procesador.
constexpr std::uint32_t host_protection = 0x1ff;
constexpr std::uint64_t flag_graphics = 3;      // memoria que alcanzan los dos procesadores
constexpr std::uint64_t flag_address_32bit = 4; // memoria gráfica con dirección de 32 bits
// Atributos de XMemAlloc: alineación como potencia de dos (5 bits desde el 24) y, en el
// bit 33, dirección de 32 bits.
constexpr std::uint64_t attribute_alignment_shift = 24;
constexpr std::uint64_t attribute_address_32bit = std::uint64_t{1} << 33;

constexpr DWORD free_coalesce_placeholders = 1;
constexpr DWORD free_preserve_placeholder = 2;

// Funciones de Windows 10 que no están en todas las bibliotecas de enlace: se buscan al
// arrancar.
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn =
    PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

struct HostApi {
    VirtualAlloc2Fn virtual_alloc2 = nullptr;
    MapViewOfFile3Fn map_view3 = nullptr;
    UnmapViewOfFile2Fn unmap_view2 = nullptr;
};

const HostApi& host()
{
    static const HostApi api = [] {
        HostApi found;
        const HMODULE library = GetModuleHandleW(L"kernelbase.dll");
        if (library != nullptr) {
            found.virtual_alloc2 = reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(library, "VirtualAlloc2"));
            found.map_view3 = reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(library, "MapViewOfFile3"));
            found.unmap_view2 = reinterpret_cast<UnmapViewOfFile2Fn>(GetProcAddress(library, "UnmapViewOfFile2"));
        }
        return found;
    }();
    return api;
}

// Un lote de páginas físicas: una sección respaldada por el fichero de paginación. Sus
// páginas reciben memoria la primera vez que se muestran, no al pedirlas: el juego pide
// varios gigas de golpe y un PC ocupado no siempre puede comprometerlos.
struct Section {
    HANDLE handle = nullptr;
    std::uint64_t id = 0;      // su número: no se repite aunque Windows reutilice el asa
    std::uint64_t bytes = 0;
    bool committed = false;    // creada con su memoria ya comprometida
    std::vector<bool> used; // páginas que ya han recibido memoria
    // Una vista de la sección entera, para escribir en sus páginas aunque el juego no las
    // tenga mostradas en ningún sitio. Se crea la primera vez que hace falta.
    std::uint8_t* window = nullptr;
    bool held = false; // la tarjeta ya conoce su vista: se guarda hasta el final

    ~Section()
    {
        if (window != nullptr) {
            UnmapViewOfFile(window);
        }
        if (handle != nullptr) {
            CloseHandle(handle);
        }
    }
};

struct Slice {
    std::shared_ptr<Section> section;
    std::size_t index = 0; // página dentro de la sección
};

struct View {
    std::size_t size = 0;
    Slice slice;
};

struct BlockHeader {
    void* raw = nullptr;
    std::size_t size = 0;
};

struct State {
    std::mutex mutex;
    MemoryOptions options;
    std::map<std::uint64_t, MemoryRegion> regions; // reservas y marcadores, por dirección
    std::map<std::uintptr_t, View> views;          // páginas físicas mostradas, por dirección
    // Las reservas que nacen con su memoria y son un lote, por su dirección y con su
    // tamaño: la tarjeta lee y escribe en ellas donde están.
    std::map<std::uintptr_t, std::size_t> backed;
    std::uint64_t backed_bytes = 0;
    std::unordered_map<std::size_t, Slice> pages;  // las páginas del juego, por número
    std::size_t next_page = frames_per_page;       // el número 0 significa "ninguna"
    // Los lotes cuya vista entera se dio a la tarjeta: puede seguir leyéndolos por esa
    // dirección aunque el juego los suelte, así que la vista no se quita.
    std::vector<std::shared_ptr<Section>> card_held;
    std::uint64_t physical_bytes = 0;
    std::uint64_t physical_used_bytes = 0;

    std::atomic<std::uint64_t> next_section{1};
    std::atomic<std::uint64_t> heap_bytes{0};
    std::atomic<std::uint64_t> heap_blocks{0};
    std::atomic<std::uint64_t> calls{0};
    std::atomic<std::uint64_t> transferred{0};
    std::atomic<HANDLE> heap{nullptr};
    std::atomic<void* const*> hooks{nullptr}; // dos rutinas: reservar y liberar
    void* manual_hooks[2] = {nullptr, nullptr};
};

State& state()
{
    static State instance;
    return instance;
}

// Memoria del juego en bytes: (óptima para gráficos, normal).
std::pair<std::uint64_t, std::uint64_t> title_memory(ConsoleModel model)
{
    return model == ConsoleModel::series_x ? std::pair{10 * gib, 7 * gib / 2} : std::pair{std::uint64_t{0}, 7776 * mib};
}

// Las direcciones que admiten unos indicadores, primera y última. La memoria de 32 bits
// va por debajo de 4 GiB. El resto va por encima (para no quitarle sitio a la de 32
// bits) y por debajo de 2^40, o del límite que diga el campo del bit 12: la consola
// guarda ahí la memoria del juego y algunas de sus estructuras no admiten más bits.
std::pair<std::uint64_t, std::uint64_t> address_range(std::uint64_t flags)
{
    if ((flags & flag_address_32bit) != 0) {
        return {0, (std::uint64_t{1} << 32) - 1};
    }
    const std::uint64_t field = (flags >> 12) & 7;
    const std::uint64_t bits = field == 0 ? 40 : 47 - field;
    return {std::uint64_t{1} << 32, (std::uint64_t{1} << bits) - 1};
}

void* virtual_alloc(void* base, std::size_t size, std::uint32_t kind, std::uint64_t flags, std::uint32_t asked_protect,
    std::uint64_t caller)
{
    State& memory = state();
    memory.calls.fetch_add(1, std::memory_order_relaxed);
    const auto [lowest, highest] = address_range(flags);
    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.LowestStartingAddress = reinterpret_cast<PVOID>(lowest);
    requirements.HighestEndingAddress = reinterpret_cast<PVOID>(highest);
    requirements.Alignment = (kind & kind_pages_64k) == kind_pages_2m ? static_cast<SIZE_T>(2 * mib) : 0;

    DWORD protect = asked_protect & host_protection;
    if (protect == 0) {
        protect = PAGE_NOACCESS;
    }
    // Una reserva de páginas de 64 KiB recibirá páginas físicas más adelante. En
    // Windows eso solo lo admite un marcador de sitio.
    const bool placeholder = (kind & kind_pages_64k) == kind_pages_64k && (kind & MEM_COMMIT) == 0;
    if (placeholder) {
        if ((kind & MEM_REPLACE_PLACEHOLDER) != 0) {
            return base; // un trozo de un marcador que el juego partió: sigue siéndolo
        }
        protect = PAGE_NOACCESS;
    }
    DWORD host_kind = kind & ~kind_pages_64k;
    if (placeholder) {
        host_kind |= MEM_RESERVE | MEM_RESERVE_PLACEHOLDER;
    }
    // Los límites de dirección solo valen para reservas cuyo sitio elegimos nosotros.
    const bool constrained = base == nullptr;
    if (constrained) {
        host_kind |= MEM_RESERVE;
    }
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;

    void* at = nullptr;
    // Una reserva grande que nace con su memoria (así pide el juego sus fondos de
    // búferes) se hace como un lote: una sección con su memoria ya comprometida,
    // mostrada entera en la reserva. Para el juego es lo mismo; para la tarjeta es
    // memoria que puede abrir, y deja de hacer falta copiarla.
    constexpr std::size_t smallest_backed = std::size_t{1} << 20;
    const bool backed = memory.options.card_readable && constrained && !placeholder &&
                        (host_kind & ~static_cast<DWORD>(MEM_TOP_DOWN)) == (MEM_RESERVE | MEM_COMMIT) &&
                        protect == PAGE_READWRITE && size >= smallest_backed && size % page_bytes == 0 &&
                        host().virtual_alloc2 != nullptr && host().map_view3 != nullptr;
    if (backed) {
        auto section = std::make_shared<Section>();
        section->handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
            static_cast<DWORD>(std::uint64_t{size} >> 32), static_cast<DWORD>(size), nullptr);
        void* place = section->handle != nullptr
                          ? host().virtual_alloc2(GetCurrentProcess(), nullptr, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                PAGE_NOACCESS, &parameter, 1)
                          : nullptr;
        if (place != nullptr) {
            at = host().map_view3(section->handle, GetCurrentProcess(), place, 0, size, MEM_REPLACE_PLACEHOLDER,
                PAGE_READWRITE, nullptr, 0);
            if (at == nullptr) {
                VirtualFree(place, 0, MEM_RELEASE);
            }
        }
        if (at != nullptr) {
            section->committed = true;
            section->bytes = size;
            section->used.assign(size / page_bytes, true);
            section->id = memory.next_section.fetch_add(1, std::memory_order_relaxed);
            const std::lock_guard<std::mutex> lock(memory.mutex);
            memory.views[reinterpret_cast<std::uintptr_t>(at)] = View{size, Slice{std::move(section), 0}};
            memory.backed[reinterpret_cast<std::uintptr_t>(at)] = size;
            memory.backed_bytes += size;
        }
    }
    if (at == nullptr && host().virtual_alloc2 != nullptr) {
        at = host().virtual_alloc2(GetCurrentProcess(), base, size, host_kind, protect, constrained ? &parameter : nullptr,
            constrained ? 1 : 0);
    }
    if (at != nullptr && constrained) {
        MemoryRegion region;
        region.base = reinterpret_cast<std::uint64_t>(at);
        region.size = size;
        region.kind = placeholder ? RegionKind::placeholder : RegionKind::reserved;
        region.protect = asked_protect;
        region.flags = flags;
        region.caller = caller;
        const std::lock_guard<std::mutex> lock(memory.mutex);
        memory.regions[region.base] = region;
    }
    return at;
}

HANDLE default_heap()
{
    State& memory = state();
    HANDLE heap = memory.heap.load(std::memory_order_acquire);
    if (heap == nullptr) {
        // Un montón aparte: lo que el juego pide por aquí no se mezcla con lo de la capa.
        HANDLE created = HeapCreate(0, 0, 0);
        if (memory.heap.compare_exchange_strong(heap, created)) {
            heap = created;
        } else {
            HeapDestroy(created);
        }
    }
    return heap;
}

void* allocate_default(std::size_t size, std::uint64_t attributes, std::uint64_t caller)
{
    State& memory = state();
    if ((attributes & attribute_address_32bit) != 0) {
        return virtual_alloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, flag_graphics | flag_address_32bit, PAGE_READWRITE,
            caller);
    }
    memory.calls.fetch_add(1, std::memory_order_relaxed);
    // Como mínimo 16: deja sitio a la cabecera justo antes del bloque.
    const std::size_t alignment = std::size_t{1} << std::max<std::uint64_t>((attributes >> attribute_alignment_shift) & 0x1f, 4);
    if (size > SIZE_MAX - alignment - sizeof(BlockHeader)) {
        return nullptr;
    }
    auto* raw = static_cast<std::uint8_t*>(HeapAlloc(default_heap(), 0, size + alignment + sizeof(BlockHeader)));
    if (raw == nullptr) {
        return nullptr;
    }
    const auto first = reinterpret_cast<std::uintptr_t>(raw) + sizeof(BlockHeader);
    auto* user = reinterpret_cast<std::uint8_t*>((first + alignment - 1) & ~(alignment - 1));
    const BlockHeader header{raw, size};
    std::memcpy(user - sizeof(BlockHeader), &header, sizeof(header));
    memory.heap_bytes.fetch_add(size, std::memory_order_relaxed);
    memory.heap_blocks.fetch_add(1, std::memory_order_relaxed);
    return user;
}

// Soltar una reserva que es un lote: no es memoria privada, así que soltarla es quitar
// su vista, y quitarle la memoria a un trozo no se puede (se queda como está).
// Devuelve -1 si la dirección no es de una de esas reservas; si lo es, lo que hay que
// contestar.
int free_backed(State& memory, void* address, DWORD kind)
{
    const auto at = reinterpret_cast<std::uintptr_t>(address);
    std::unique_lock<std::mutex> lock(memory.mutex);
    auto next = memory.backed.upper_bound(at);
    if (next == memory.backed.begin()) {
        return -1;
    }
    const auto found = std::prev(next);
    if (at >= found->first + found->second) {
        return -1;
    }
    if ((kind & MEM_RELEASE) == 0 || at != found->first) {
        return (kind & MEM_DECOMMIT) != 0 ? TRUE : FALSE;
    }
    memory.backed_bytes -= found->second;
    memory.views.erase(found->first);
    memory.regions.erase(found->first);
    memory.backed.erase(found);
    lock.unlock();
    return UnmapViewOfFile(address) ? TRUE : FALSE;
}

void release_default(void* address, std::uint64_t attributes)
{
    State& memory = state();
    if (address == nullptr) {
        return;
    }
    memory.calls.fetch_add(1, std::memory_order_relaxed);
    if ((attributes & attribute_address_32bit) != 0) {
        {
            const std::lock_guard<std::mutex> lock(memory.mutex);
            memory.regions.erase(reinterpret_cast<std::uint64_t>(address));
        }
        if (free_backed(memory, address, MEM_RELEASE) < 0) {
            VirtualFree(address, 0, MEM_RELEASE);
        }
        return;
    }
    BlockHeader header;
    std::memcpy(&header, static_cast<std::uint8_t*>(address) - sizeof(BlockHeader), sizeof(header));
    memory.heap_bytes.fetch_sub(header.size, std::memory_order_relaxed);
    memory.heap_blocks.fetch_sub(1, std::memory_order_relaxed);
    HeapFree(default_heap(), 0, header.raw);
}

// --- páginas físicas ------------------------------------------------------------

// Muestra en `base` páginas seguidas de una sección, en lugar del marcador que haya.
bool map_run(State& memory, std::uintptr_t base, std::size_t length, const Slice& slice)
{
    if (host().map_view3 == nullptr || host().unmap_view2 == nullptr) {
        return false;
    }
    // Windows solo cambia un marcador por una vista si el marcador mide justo lo que la
    // vista. El sitio puede ser un trozo de un marcador mayor, o varios marcadores
    // pequeños seguidos que dejaron vistas anteriores: se recorta por los bordes y se
    // junta lo de dentro. Cada paso falla sin consecuencias si no hacía falta.
    const std::uintptr_t end = base + length;
    for (std::uintptr_t cursor = base; cursor < end;) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info)) == 0 || info.RegionSize == 0) {
            break;
        }
        const std::size_t piece = std::min<std::size_t>(info.RegionSize, end - cursor);
        VirtualFree(reinterpret_cast<void*>(cursor), piece, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        cursor += piece;
    }
    VirtualFree(reinterpret_cast<void*>(base), length, MEM_RELEASE | free_coalesce_placeholders);
    void* view = host().map_view3(slice.section->handle, GetCurrentProcess(), reinterpret_cast<void*>(base),
        std::uint64_t{slice.index} * page_bytes, length, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
    if (view != reinterpret_cast<void*>(base)) {
        return false;
    }
    // Las páginas de la sección reciben memoria ahora, una sola vez cada una.
    if (VirtualAlloc(view, length, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
        host().unmap_view2(GetCurrentProcess(), view, MEM_PRESERVE_PLACEHOLDER);
        return false;
    }
    for (std::size_t page = 0; page < length / page_bytes; ++page) {
        if (!slice.section->used[slice.index + page]) {
            slice.section->used[slice.index + page] = true;
            memory.physical_used_bytes += page_bytes;
        }
    }
    memory.views[base] = View{length, slice};
    return true;
}

// Devuelve [base, base + length) a marcadores. Las vistas que asoman por fuera se
// vuelven a mostrar en la parte que queda.
void unmap_range(State& memory, std::uintptr_t base, std::size_t length)
{
    if (length == 0 || host().unmap_view2 == nullptr) {
        return;
    }
    const std::uintptr_t end = base + length;
    std::vector<std::uintptr_t> hit;
    auto next = memory.views.upper_bound(base);
    if (next != memory.views.begin()) {
        const auto before = std::prev(next);
        if (before->first + before->second.size > base) {
            hit.push_back(before->first);
        }
    }
    for (; next != memory.views.end() && next->first < end; ++next) {
        hit.push_back(next->first);
    }
    for (const std::uintptr_t at : hit) {
        const View view = memory.views[at];
        memory.views.erase(at);
        host().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(at), MEM_PRESERVE_PLACEHOLDER);
        if (at < base) {
            map_run(memory, at, base - at, view.slice);
        }
        if (at + view.size > end) {
            Slice rest = view.slice;
            rest.index += (end - at) / page_bytes;
            map_run(memory, end, at + view.size - end, rest);
        }
    }
}

void* map_pages(void* address, std::size_t count, const std::size_t* numbers)
{
    State& memory = state();
    memory.calls.fetch_add(1, std::memory_order_relaxed);
    const auto base = reinterpret_cast<std::uintptr_t>(address);
    // Se leen antes de tomar el cerrojo: la lista está en memoria del juego.
    std::vector<std::size_t> wanted;
    if (numbers != nullptr) {
        wanted.assign(numbers, numbers + count);
    }
    const std::lock_guard<std::mutex> lock(memory.mutex);
    unmap_range(memory, base, count * page_bytes);
    if (numbers == nullptr) {
        return address;
    }
    std::vector<Slice> slices(count);
    for (std::size_t index = 0; index < count; ++index) {
        const auto found = memory.pages.find(wanted[index]);
        if (found == memory.pages.end()) {
            return nullptr;
        }
        slices[index] = found->second;
    }
    // Una vista por cada tramo de páginas seguidas de una misma sección.
    std::size_t index = 0;
    while (index < count) {
        std::size_t run = 1;
        while (index + run < count && slices[index + run].section == slices[index].section &&
            slices[index + run].index == slices[index].index + run) {
            ++run;
        }
        if (!map_run(memory, base + index * page_bytes, run * page_bytes, slices[index])) {
            return nullptr;
        }
        index += run;
    }
    return address;
}

// --- lo que ve el juego ---------------------------------------------------------

void* WINAPI XMemVirtualAlloc(void* base, std::size_t size, std::uint32_t kind, std::uint64_t flags, std::uint32_t protect)
{
    return virtual_alloc(base, size, kind, flags, protect, reinterpret_cast<std::uint64_t>(_ReturnAddress()));
}

// MEMORY_BASIC_INFORMATION y, detrás, los indicadores y la etiqueta de XMem.
struct BasicInformation {
    MEMORY_BASIC_INFORMATION host;
    std::uint64_t flags;
    std::uint32_t tag_code;
    char tag[4];
};

BOOL WINAPI XMemVirtualQuery(HANDLE process, const void* address, BasicInformation* out)
{
    state().calls.fetch_add(1, std::memory_order_relaxed);
    if (out == nullptr || VirtualQueryEx(process, address, &out->host, sizeof(out->host)) == 0) {
        return FALSE;
    }
    // Toda la memoria con contenido es memoria que alcanza la tarjeta.
    out->flags = out->host.State == MEM_COMMIT ? flag_graphics : 0;
    out->tag_code = 0;
    std::memset(out->tag, 0, sizeof(out->tag));
    return TRUE;
}

using AllocateRoutine = void*(WINAPI*)(std::size_t, std::uint64_t);
using ReleaseRoutine = void(WINAPI*)(void*, std::uint64_t);

// El reparto general: el del juego si exporta sus rutinas, y si no el de la consola.
void* WINAPI XMemAlloc(std::size_t size, std::uint64_t attributes)
{
    void* const* hooks = state().hooks.load(std::memory_order_acquire);
    if (hooks != nullptr && hooks[0] != nullptr) {
        return reinterpret_cast<AllocateRoutine>(hooks[0])(size, attributes);
    }
    return allocate_default(size, attributes, reinterpret_cast<std::uint64_t>(_ReturnAddress()));
}

void WINAPI XMemFree(void* address, std::uint64_t attributes)
{
    void* const* hooks = state().hooks.load(std::memory_order_acquire);
    if (hooks != nullptr && hooks[1] != nullptr) {
        reinterpret_cast<ReleaseRoutine>(hooks[1])(address, attributes);
        return;
    }
    release_default(address, attributes);
}

void* WINAPI XMemAllocDefault(std::size_t size, std::uint64_t attributes)
{
    return allocate_default(size, attributes, reinterpret_cast<std::uint64_t>(_ReturnAddress()));
}

void WINAPI XMemFreeDefault(void* address, std::uint64_t attributes)
{
    release_default(address, attributes);
}

// Una consola de venta al público no tiene memoria de herramientas.
BOOL WINAPI XMemIsToolsMemAvailable()
{
    return FALSE;
}

// `count` entra con las páginas pedidas y sale con las dadas: todas o ninguna.
BOOL WINAPI XMemAllocatePhysicalPages(std::uint64_t, std::size_t* count, std::size_t* numbers)
{
    State& memory = state();
    memory.calls.fetch_add(1, std::memory_order_relaxed);
    if (count == nullptr || numbers == nullptr) {
        return FALSE;
    }
    const std::size_t wanted = *count;
    if (wanted == 0 || wanted > SIZE_MAX / page_bytes) {
        return FALSE;
    }
    const std::uint64_t bytes = std::uint64_t{wanted} * page_bytes;
    auto section = std::make_shared<Section>();
    if (memory.options.card_readable) {
        section->handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
            static_cast<DWORD>(bytes >> 32), static_cast<DWORD>(bytes), nullptr);
        section->committed = section->handle != nullptr;
    }
    if (section->handle == nullptr) {
        section->handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
            static_cast<DWORD>(bytes >> 32), static_cast<DWORD>(bytes), nullptr);
    }
    if (section->handle == nullptr) {
        *count = 0;
        return FALSE;
    }
    section->used.assign(wanted, false);
    section->bytes = bytes;
    section->id = memory.next_section.fetch_add(1, std::memory_order_relaxed);
    std::size_t first = 0;
    {
        const std::lock_guard<std::mutex> lock(memory.mutex);
        first = memory.next_page;
        memory.next_page += wanted * frames_per_page;
        for (std::size_t index = 0; index < wanted; ++index) {
            memory.pages[first + index * frames_per_page] = Slice{section, index};
        }
        memory.physical_bytes += bytes;
    }
    // Se escribe fuera del cerrojo: la lista está en memoria del juego.
    for (std::size_t index = 0; index < wanted; ++index) {
        numbers[index] = first + index * frames_per_page;
    }
    return TRUE;
}

// Las páginas que sigan mostradas siguen legibles por sus vistas hasta que se quiten.
BOOL WINAPI XMemFreePhysicalPages(std::size_t count, const std::size_t* numbers)
{
    State& memory = state();
    memory.calls.fetch_add(1, std::memory_order_relaxed);
    if (numbers == nullptr) {
        return FALSE;
    }
    const std::vector<std::size_t> gone(numbers, numbers + count);
    std::vector<Slice> dropped; // se sueltan fuera del cerrojo: cerrar una sección tarda
    {
        const std::lock_guard<std::mutex> lock(memory.mutex);
        for (const std::size_t number : gone) {
            const auto found = memory.pages.find(number);
            if (found != memory.pages.end()) {
                dropped.push_back(std::move(found->second));
                memory.pages.erase(found);
                memory.physical_bytes -= page_bytes;
            }
        }
    }
    return TRUE;
}

// Muestra `count` páginas en `address`, en lugar de lo que hubiera; sin lista, las
// quita. Devuelve `address`, o nulo si una página no existe o Windows se niega.
void* WINAPI XMemMapPhysicalPages(void* address, std::size_t count, const std::size_t* numbers)
{
    return map_pages(address, count, numbers);
}

// Una página en cada dirección. Sin lista, o con el número 0, la quita.
BOOL WINAPI XMemMapPhysicalPagesScatter(void* const* addresses, std::size_t count, const std::size_t* numbers)
{
    if (addresses == nullptr) {
        return FALSE;
    }
    for (std::size_t index = 0; index < count; ++index) {
        const std::size_t* page = numbers == nullptr || numbers[index] == 0 ? nullptr : numbers + index;
        if (map_pages(addresses[index], 1, page) == nullptr) {
            return FALSE;
        }
    }
    return TRUE;
}

struct WorkingSet {
    std::size_t title_limit;
    std::size_t title_used;
    std::size_t tools_limit;
    std::size_t tools_used;
    std::uint32_t stack_used;
    std::uint32_t physical_pages;
    std::size_t gpu_optimal_limit;
    std::size_t gpu_optimal_used;
    std::size_t tools_gpu_optimal_limit;
    std::size_t tools_gpu_optimal_used;
    std::uint32_t kernel_pool_used;
    std::uint32_t kernel_pool_limit;
};

BOOL WINAPI XMemGetWorkingSetStatistics(std::uint32_t, WorkingSet* out)
{
    State& memory = state();
    memory.calls.fetch_add(1, std::memory_order_relaxed);
    if (out == nullptr) {
        return FALSE;
    }
    // Contar la memoria con contenido recorre todas las reservas: el resultado vale
    // durante un rato corto.
    static std::atomic<std::uint64_t> cached_used{0};
    static std::atomic<std::uint64_t> cached_at{0};
    const std::uint64_t now = GetTickCount64();
    if (cached_at.load(std::memory_order_relaxed) == 0 || now - cached_at.load(std::memory_order_relaxed) > 100) {
        cached_used.store(memory_totals().title_used(), std::memory_order_relaxed);
        cached_at.store(now | 1, std::memory_order_relaxed);
    }
    const auto [gpu_optimal, standard] = title_memory(memory.options.model);
    WorkingSet stats{};
    stats.title_limit = static_cast<std::size_t>(gpu_optimal + standard - memory.transferred.load(std::memory_order_relaxed));
    stats.title_used = static_cast<std::size_t>(cached_used.load(std::memory_order_relaxed));
    stats.gpu_optimal_limit = static_cast<std::size_t>(gpu_optimal);
    *out = stats;
    return TRUE;
}

// Cede memoria del juego al sistema, en páginas de 2 MiB. Los demás traspasos tocan
// memoria de herramientas, que aquí no hay.
BOOL WINAPI XMemTransferMemory(std::uint32_t kind, std::size_t size)
{
    State& memory = state();
    memory.calls.fetch_add(1, std::memory_order_relaxed);
    if (size == 0) {
        return TRUE;
    }
    const std::uint64_t rounded = (std::uint64_t{size} + 2 * mib - 1) & ~(2 * mib - 1);
    const std::uint64_t standard = title_memory(memory.options.model).second;
    if (kind != 0) {
        return FALSE;
    }
    std::uint64_t before = memory.transferred.load(std::memory_order_relaxed);
    do {
        if (before + rounded > standard) {
            return FALSE;
        }
    } while (!memory.transferred.compare_exchange_weak(before, before + rounded));
    return TRUE;
}

// Lo que el juego da y recibe al configurar la memoria gráfica, antes de cualquier
// reserva. Los datos de entrada dimensionan estructuras de la consola que aquí no
// existen; lo que se devuelve es el rango en el que caen las direcciones gráficas, que
// son las mismas que usa el procesador.
struct VirtualMemoryConfig {
    std::uint32_t flags;
    std::uint32_t page_table_pages;
    std::uint32_t preserved_bytes;
    std::uint32_t reserved;
    std::uint64_t lowest;
    std::uint64_t highest;
};
static_assert(sizeof(VirtualMemoryConfig) == 32);

HRESULT WINAPI D3D12ConfigureVirtualMemoryX(VirtualMemoryConfig* config)
{
    state().calls.fetch_add(1, std::memory_order_relaxed);
    if (config == nullptr) {
        return E_INVALIDARG;
    }
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    config->lowest = reinterpret_cast<std::uint64_t>(info.lpMinimumApplicationAddress);
    config->highest = reinterpret_cast<std::uint64_t>(info.lpMaximumApplicationAddress);
    return S_OK;
}

// El VirtualFree del juego: el registro se entera antes de que la dirección quede libre.
BOOL WINAPI own_VirtualFree(void* address, std::size_t size, DWORD kind)
{
    State& memory = state();
    // Una reserva que es un lote no es memoria privada: soltarla es quitar su vista, y
    // quitarle la memoria a un trozo no se puede (se queda como está).
    if (const int done = free_backed(memory, address, kind); done >= 0) {
        return done;
    }
    // Partir y juntar marcadores no cambia lo que hay reservado.
    if ((kind & MEM_RELEASE) != 0 && (kind & (free_preserve_placeholder | free_coalesce_placeholders)) == 0) {
        const std::lock_guard<std::mutex> lock(memory.mutex);
        memory.regions.erase(reinterpret_cast<std::uint64_t>(address));
    }
    return VirtualFree(address, size, kind);
}

} // namespace

bool memory_alias(std::uint64_t to, std::uint64_t from, std::uint64_t bytes)
{
    if (to % page_bytes != 0 || from % page_bytes != 0 || bytes % page_bytes != 0 || bytes == 0) {
        return false;
    }
    State& memory = state();
    memory.calls.fetch_add(1, std::memory_order_relaxed);
    const std::size_t count = static_cast<std::size_t>(bytes / page_bytes);
    const std::lock_guard<std::mutex> lock(memory.mutex);
    // Qué página física hay en cada dirección de origen, antes de tocar el destino (los
    // dos tramos pueden solaparse).
    std::vector<Slice> slices(from != 0 ? count : 0);
    for (std::size_t index = 0; index < slices.size(); ++index) {
        const std::uintptr_t at = static_cast<std::uintptr_t>(from) + index * page_bytes;
        auto next = memory.views.upper_bound(at);
        if (next == memory.views.begin()) {
            return false;
        }
        const auto found = std::prev(next);
        if (at >= found->first + found->second.size) {
            return false;
        }
        slices[index] = found->second.slice;
        slices[index].index += (at - found->first) / page_bytes;
    }
    unmap_range(memory, static_cast<std::uintptr_t>(to), static_cast<std::size_t>(bytes));
    // Una vista por cada tramo de páginas seguidas de una misma sección.
    std::size_t index = 0;
    while (index < slices.size()) {
        std::size_t run = 1;
        while (index + run < slices.size() && slices[index + run].section == slices[index].section &&
            slices[index + run].index == slices[index].index + run) {
            ++run;
        }
        if (!map_run(memory, static_cast<std::uintptr_t>(to) + index * page_bytes, run * page_bytes, slices[index])) {
            return false;
        }
        index += run;
    }
    return true;
}

bool memory_locate(std::uint64_t address, MemoryPlace& out)
{
    State& memory = state();
    const std::lock_guard<std::mutex> lock(memory.mutex);
    auto next = memory.views.upper_bound(static_cast<std::uintptr_t>(address));
    if (next == memory.views.begin()) {
        return false;
    }
    auto found = std::prev(next);
    if (address >= found->first + found->second.size) {
        return false;
    }
    Section& section = *found->second.slice.section;
    out.lot = section.id;
    out.lot_bytes = section.bytes;
    out.openable = section.committed;
    out.base = nullptr;
    if (section.committed) {
        if (section.window == nullptr) {
            section.window = static_cast<std::uint8_t*>(MapViewOfFile(section.handle, FILE_MAP_WRITE, 0, 0, 0));
        }
        if (section.window != nullptr && !section.held) {
            section.held = true;
            memory.card_held.push_back(found->second.slice.section);
        }
        out.base = section.window;
        out.openable = section.window != nullptr;
    }
    out.offset = std::uint64_t{found->second.slice.index} * page_bytes + (address - found->first);
    out.run = found->first + found->second.size - address;
    // Las vistas que siguen, si continúan el mismo lote en orden, alargan el tramo.
    for (; next != memory.views.end(); found = next, ++next) {
        const bool follows = next->first == found->first + found->second.size &&
                             next->second.slice.section == found->second.slice.section &&
                             next->second.slice.index == found->second.slice.index + found->second.size / page_bytes;
        if (!follows) {
            break;
        }
        out.run += next->second.size;
    }
    return true;
}

bool memory_pages_known(const std::size_t* numbers, std::size_t count)
{
    State& memory = state();
    const std::lock_guard<std::mutex> lock(memory.mutex);
    for (std::size_t index = 0; index < count; ++index) {
        if (memory.pages.find(numbers[index]) == memory.pages.end()) {
            return false;
        }
    }
    return true;
}

bool memory_write_pages(const std::size_t* numbers, std::size_t count, std::size_t offset, const std::uint8_t* data,
    std::size_t length)
{
    State& memory = state();
    if (offset >= page_bytes || offset + length > count * page_bytes) {
        return false;
    }
    // Dónde cae cada página se resuelve con el cerrojo; la copia se hace sin él, con
    // las secciones sujetas para que no desaparezcan a media escritura.
    struct Piece {
        std::shared_ptr<Section> section;
        std::uint8_t* at = nullptr;
    };
    std::vector<Piece> pieces(count);
    {
        const std::lock_guard<std::mutex> lock(memory.mutex);
        for (std::size_t index = 0; index < count; ++index) {
            const auto found = memory.pages.find(numbers[index]);
            if (found == memory.pages.end()) {
                return false;
            }
            Section& section = *found->second.section;
            if (section.window == nullptr) {
                section.window = static_cast<std::uint8_t*>(MapViewOfFile(section.handle, FILE_MAP_WRITE, 0, 0, 0));
                if (section.window == nullptr) {
                    return false;
                }
            }
            std::uint8_t* at = section.window + found->second.index * page_bytes;
            if (!section.used[found->second.index]) {
                if (VirtualAlloc(at, page_bytes, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
                    return false;
                }
                section.used[found->second.index] = true;
                memory.physical_used_bytes += page_bytes;
            }
            pieces[index] = Piece{found->second.section, at};
        }
    }
    std::size_t done = 0;
    for (std::size_t index = 0; index < count && done < length; ++index) {
        const std::size_t start = index == 0 ? offset : 0;
        const std::size_t piece = std::min(page_bytes - start, length - done);
        std::memcpy(pieces[index].at + start, data + done, piece);
        done += piece;
    }
    return true;
}

void memory_reset(const MemoryOptions& options)
{
    State& memory = state();
    const std::lock_guard<std::mutex> lock(memory.mutex);
    for (const auto& [at, view] : memory.views) {
        if (host().unmap_view2 != nullptr) {
            host().unmap_view2(GetCurrentProcess(), reinterpret_cast<void*>(at), 0);
        }
    }
    memory.views.clear();
    memory.card_held.clear();
    for (const auto& [base, region] : memory.regions) {
        VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
    }
    memory.regions.clear();
    memory.pages.clear();
    memory.next_page = frames_per_page;
    memory.physical_bytes = 0;
    memory.physical_used_bytes = 0;
    if (const HANDLE heap = memory.heap.exchange(nullptr)) {
        HeapDestroy(heap);
    }
    memory.heap_bytes = 0;
    memory.heap_blocks = 0;
    memory.calls = 0;
    memory.transferred = 0;
    memory.hooks = nullptr;
    memory.options = options;
}

std::vector<loader::OwnExport> memory_exports()
{
    const auto own = [](const char* library, const char* symbol, auto function) {
        return loader::OwnExport{library, symbol, reinterpret_cast<void*>(function)};
    };
    return {
        own("xmem.dll", "XMemVirtualAlloc", &XMemVirtualAlloc),
        own("xmem.dll", "XMemVirtualQuery", &XMemVirtualQuery),
        own("xmem.dll", "XMemAlloc", &XMemAlloc),
        own("xmem.dll", "XMemFree", &XMemFree),
        own("xmem.dll", "XMemAllocDefault", &XMemAllocDefault),
        own("xmem.dll", "XMemFreeDefault", &XMemFreeDefault),
        own("xmem.dll", "XMemIsToolsMemAvailable", &XMemIsToolsMemAvailable),
        own("xmem.dll", "XMemAllocatePhysicalPages", &XMemAllocatePhysicalPages),
        own("xmem.dll", "XMemFreePhysicalPages", &XMemFreePhysicalPages),
        own("xmem.dll", "XMemMapPhysicalPages", &XMemMapPhysicalPages),
        own("xmem.dll", "XMemMapPhysicalPagesScatter", &XMemMapPhysicalPagesScatter),
        own("xmem.dll", "XMemGetWorkingSetStatistics", &XMemGetWorkingSetStatistics),
        own("xmem.dll", "XMemTransferMemory", &XMemTransferMemory),
        own("d3d12_xs.dll", "D3D12ConfigureVirtualMemoryX", &D3D12ConfigureVirtualMemoryX),
        own("*", "VirtualFree", &own_VirtualFree),
    };
}

void memory_attach(void* title_base)
{
    // El juego exporta un dato: dos punteros a sus rutinas de reservar y liberar.
    void* const* hooks = title_base != nullptr
        ? reinterpret_cast<void* const*>(GetProcAddress(static_cast<HMODULE>(title_base), "__XMemAllocationHooks__"))
        : nullptr;
    state().hooks.store(hooks, std::memory_order_release);
}

void* memory_allocate(std::size_t size, std::uint64_t attributes)
{
    return XMemAlloc(size, attributes);
}

void memory_release(void* address, std::uint64_t attributes)
{
    XMemFree(address, attributes);
}

void memory_set_allocation_hooks(void* allocate, void* release)
{
    State& memory = state();
    memory.manual_hooks[0] = allocate;
    memory.manual_hooks[1] = release;
    memory.hooks.store(allocate != nullptr || release != nullptr ? memory.manual_hooks : nullptr, std::memory_order_release);
}

MemoryTotals memory_totals()
{
    State& memory = state();
    MemoryTotals totals;
    totals.heap_bytes = memory.heap_bytes.load(std::memory_order_relaxed);
    totals.heap_blocks = memory.heap_blocks.load(std::memory_order_relaxed);
    totals.calls = memory.calls.load(std::memory_order_relaxed);
    const std::lock_guard<std::mutex> lock(memory.mutex);
    totals.physical_bytes = memory.physical_bytes;
    totals.physical_used_bytes = memory.physical_used_bytes;
    totals.backed_bytes = memory.backed_bytes;
    for (const auto& [at, view] : memory.views) {
        if (memory.backed.find(at) == memory.backed.end()) {
            totals.view_bytes += view.size;
        }
    }
    for (const auto& [base, region] : memory.regions) {
        if (region.kind == RegionKind::placeholder) {
            totals.placeholder_bytes += region.size;
            continue;
        }
        totals.reserved_bytes += region.size;
        // Cuánta de la reserva tiene memoria detrás lo sabe Windows.
        std::uint64_t cursor = region.base;
        const std::uint64_t end = region.base + region.size;
        while (cursor < end) {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info)) == 0 || info.RegionSize == 0) {
                break;
            }
            const std::uint64_t piece = std::min<std::uint64_t>(info.RegionSize, end - cursor);
            if (info.State == MEM_COMMIT) {
                totals.committed_bytes += piece;
            }
            cursor += piece;
        }
    }
    return totals;
}

std::vector<MemoryRegion> memory_regions()
{
    State& memory = state();
    const std::lock_guard<std::mutex> lock(memory.mutex);
    std::vector<MemoryRegion> out;
    out.reserve(memory.regions.size() + memory.views.size());
    for (const auto& [base, region] : memory.regions) {
        out.push_back(region);
    }
    for (const auto& [at, view] : memory.views) {
        if (memory.backed.find(at) != memory.backed.end()) {
            continue; // una reserva que es un lote: ya está en la lista como reserva
        }
        MemoryRegion region;
        region.base = at;
        region.size = view.size;
        region.kind = RegionKind::view;
        out.push_back(region);
    }
    std::sort(out.begin(), out.end(), [](const MemoryRegion& a, const MemoryRegion& b) { return a.base < b.base; });
    return out;
}

} // namespace lt::console
