// Pruebas de la memoria de consola. Llaman a las funciones como las llamaría el juego:
// por la dirección que el cargador pondría en su casilla.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>

#include "check.h"
#include "lt/console/memory.h"

using namespace lt::console;

namespace {

constexpr std::uint64_t gib = std::uint64_t{1} << 30;
constexpr std::size_t page = std::size_t{64} << 10;
constexpr std::uint32_t pages_2m = 1u << 29;
constexpr std::uint32_t pages_64k = pages_2m | (1u << 22);

template <typename Function>
Function find(const char* symbol)
{
    for (const lt::loader::OwnExport& own : memory_exports()) {
        if (own.symbol == symbol) {
            return reinterpret_cast<Function>(own.function);
        }
    }
    return nullptr;
}

using VirtualAllocFn = void*(WINAPI*)(void*, std::size_t, std::uint32_t, std::uint64_t, std::uint32_t);
using AllocFn = void*(WINAPI*)(std::size_t, std::uint64_t);
using FreeFn = void(WINAPI*)(void*, std::uint64_t);
using AllocatePagesFn = BOOL(WINAPI*)(std::uint64_t, std::size_t*, std::size_t*);
using FreePagesFn = BOOL(WINAPI*)(std::size_t, const std::size_t*);
using MapPagesFn = void*(WINAPI*)(void*, std::size_t, const std::size_t*);
using ScatterFn = BOOL(WINAPI*)(void* const*, std::size_t, const std::size_t*);
using VirtualFreeFn = BOOL(WINAPI*)(void*, std::size_t, DWORD);

std::uint64_t address_of(const void* pointer)
{
    return reinterpret_cast<std::uint64_t>(pointer);
}

void test_virtual()
{
    std::puts("-- reservas");
    memory_reset();
    const auto allocate = find<VirtualAllocFn>("XMemVirtualAlloc");
    const auto release = find<VirtualFreeFn>("VirtualFree");
    LT_CHECK(allocate != nullptr && release != nullptr);

    // Sin indicadores: por encima de 4 GiB y por debajo de 2^40.
    void* plain = allocate(nullptr, 1 << 20, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE);
    LT_CHECK(plain != nullptr);
    LT_CHECK(address_of(plain) >= 4 * gib && address_of(plain) < (std::uint64_t{1} << 40));
    std::memset(plain, 0x5A, 1 << 20);

    // Memoria de 32 bits: por debajo de 4 GiB.
    void* low = allocate(nullptr, 1 << 16, MEM_RESERVE | MEM_COMMIT, 3 | 4, PAGE_READWRITE);
    LT_CHECK(low != nullptr && address_of(low) < 4 * gib);

    // El campo del bit 12 baja el límite: con 7 quedan 40 bits; con 3, 44.
    void* narrow = allocate(nullptr, 1 << 16, MEM_RESERVE, std::uint64_t{7} << 12, PAGE_READWRITE);
    LT_CHECK(narrow != nullptr && address_of(narrow) < (std::uint64_t{1} << 40));

    // Páginas de 2 MiB: la dirección sale alineada a 2 MiB.
    void* big = allocate(nullptr, 4 << 20, MEM_RESERVE | MEM_COMMIT | pages_2m, 0, PAGE_READWRITE);
    LT_CHECK(big != nullptr && address_of(big) % (2 << 20) == 0);

    // Los bits de consola de la protección no llegan a Windows; sin protección, sin acceso.
    void* console_bits = allocate(nullptr, 1 << 16, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE | 0x800 | 0x400);
    LT_CHECK(console_bits != nullptr);
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(console_bits, &info, sizeof(info));
    LT_CHECK(info.Protect == PAGE_READWRITE);

    // Reservar y dar memoria después, en la misma dirección.
    void* later = allocate(nullptr, 1 << 20, MEM_RESERVE, 0, PAGE_READWRITE);
    LT_CHECK(later != nullptr);
    LT_CHECK(allocate(later, 1 << 16, MEM_COMMIT, 0, PAGE_READWRITE) == later);
    static_cast<char*>(later)[0] = 1;

    // El registro: una fila por reserva, con quién la pidió.
    const std::vector<MemoryRegion> regions = memory_regions();
    LT_CHECK_EQ(regions.size(), std::size_t{6});
    bool found = false;
    for (const MemoryRegion& region : regions) {
        if (region.base == address_of(console_bits)) {
            found = true;
            LT_CHECK(region.kind == RegionKind::reserved);
            LT_CHECK_EQ(region.protect, std::uint32_t{PAGE_READWRITE | 0x800 | 0x400});
            LT_CHECK(region.caller != 0);
        }
    }
    LT_CHECK(found);
    MemoryTotals totals = memory_totals();
    // Las reservas grandes que nacen con su memoria son un lote que la tarjeta puede
    // abrir: su dirección cae en él desde el principio y todo seguido. Las pequeñas y
    // las que reciben la memoria después, no.
    MemoryPlace where;
    LT_CHECK(memory_locate(address_of(plain) + 4096, where));
    LT_CHECK(where.openable && where.base != nullptr);
    LT_CHECK_EQ(where.offset, std::uint64_t{4096});
    // La vista del lote entero muestra la misma memoria que el juego.
    const auto* plain_lot = static_cast<const unsigned char*>(where.base);
    static_cast<unsigned char*>(plain)[4096] = 0x3C;
    LT_CHECK_EQ(plain_lot[where.offset], 0x3Cu);
    LT_CHECK_EQ(where.run, std::uint64_t{(1 << 20) - 4096});
    LT_CHECK(memory_locate(address_of(big), where));
    LT_CHECK_EQ(where.lot_bytes, std::uint64_t{4 << 20});
    LT_CHECK(!memory_locate(address_of(low), where));
    LT_CHECK(!memory_locate(address_of(later), where));
    LT_CHECK_EQ(static_cast<unsigned char*>(plain)[(1 << 20) - 1], 0x5Au);
    LT_CHECK_EQ(totals.backed_bytes, std::uint64_t{(1 << 20) + (4 << 20)});
    LT_CHECK_EQ(totals.view_bytes, std::uint64_t{0});
    LT_CHECK_EQ(totals.reserved_bytes, std::uint64_t{(1 << 20) + (1 << 16) * 3 + (4 << 20) + (1 << 20)});
    LT_CHECK_EQ(totals.committed_bytes, std::uint64_t{(1 << 20) + (1 << 16) * 2 + (4 << 20) + (1 << 16)});

    // Liberar por el VirtualFree del juego borra la fila.
    LT_CHECK(release(plain, 0, MEM_RELEASE));
    LT_CHECK_EQ(memory_regions().size(), std::size_t{5});
    totals = memory_totals();
    LT_CHECK_EQ(totals.committed_bytes, std::uint64_t{(1 << 16) * 2 + (4 << 20) + (1 << 16)});
    LT_CHECK(!memory_locate(address_of(plain), where));
    // La vista que vio la tarjeta sigue en pie aunque el juego suelte la reserva.
    LT_CHECK_EQ(plain_lot[(1 << 20) - 1], 0x5Au);
    LT_CHECK_EQ(totals.backed_bytes, std::uint64_t{4 << 20});
    // Quitarle la memoria a un trozo de un lote se contesta que sí y se queda como está.
    LT_CHECK(release(static_cast<char*>(big) + (1 << 16), 1 << 16, MEM_DECOMMIT));
    static_cast<char*>(big)[1 << 16] = 7;
}

void* WINAPI hook_allocate(std::size_t size, std::uint64_t)
{
    return reinterpret_cast<void*>(std::uintptr_t{0x1000} + size);
}

int g_hook_released = 0;
void WINAPI hook_release(void*, std::uint64_t)
{
    ++g_hook_released;
}

void test_heap()
{
    std::puts("-- reparto general");
    memory_reset();
    const auto allocate = find<AllocFn>("XMemAlloc");
    const auto release = find<FreeFn>("XMemFree");
    const auto allocate_default = find<AllocFn>("XMemAllocDefault");
    const auto release_default = find<FreeFn>("XMemFreeDefault");

    // La alineación viene en los atributos, como potencia de dos; 16 como mínimo.
    std::vector<void*> blocks;
    for (std::uint64_t log2 = 0; log2 <= 16; ++log2) {
        void* block = allocate(100, log2 << 24);
        LT_CHECK(block != nullptr);
        LT_CHECK(address_of(block) % (std::uint64_t{1} << (log2 < 4 ? 4 : log2)) == 0);
        std::memset(block, 0x33, 100);
        blocks.push_back(block);
    }
    MemoryTotals totals = memory_totals();
    LT_CHECK_EQ(totals.heap_blocks, std::uint64_t{17});
    LT_CHECK_EQ(totals.heap_bytes, std::uint64_t{1700});
    for (void* block : blocks) {
        release(block, 0);
    }
    release(nullptr, 0);
    totals = memory_totals();
    LT_CHECK_EQ(totals.heap_blocks, std::uint64_t{0});
    LT_CHECK_EQ(totals.heap_bytes, std::uint64_t{0});

    // El bit 33 pide una dirección de 32 bits: es una reserva entera.
    const std::uint64_t address_32bit = std::uint64_t{1} << 33;
    void* low = allocate(4096, address_32bit);
    LT_CHECK(low != nullptr && address_of(low) < 4 * gib);
    LT_CHECK_EQ(memory_regions().size(), std::size_t{1});
    release(low, address_32bit);
    LT_CHECK(memory_regions().empty());

    // Si el juego exporta sus rutinas, XMemAlloc y XMemFree pasan por ellas; las
    // variantes "Default" nunca.
    memory_set_allocation_hooks(reinterpret_cast<void*>(&hook_allocate), reinterpret_cast<void*>(&hook_release));
    LT_CHECK(allocate(0x234, 0) == reinterpret_cast<void*>(std::uintptr_t{0x1234}));
    release(reinterpret_cast<void*>(std::uintptr_t{0x1234}), 0);
    LT_CHECK_EQ(g_hook_released, 1);
    void* own = allocate_default(64, 0);
    LT_CHECK(own != nullptr && own != reinterpret_cast<void*>(std::uintptr_t{0x1040}));
    release_default(own, 0);
    LT_CHECK_EQ(g_hook_released, 1);
    memory_set_allocation_hooks(nullptr, nullptr);
}

void test_physical()
{
    std::puts("-- páginas físicas");
    memory_reset();
    const auto reserve = find<VirtualAllocFn>("XMemVirtualAlloc");
    const auto allocate_pages = find<AllocatePagesFn>("XMemAllocatePhysicalPages");
    const auto free_pages = find<FreePagesFn>("XMemFreePhysicalPages");
    const auto map = find<MapPagesFn>("XMemMapPhysicalPages");
    const auto scatter = find<ScatterFn>("XMemMapPhysicalPagesScatter");

    // Un marcador de 16 páginas: direcciones sin nada detrás, a la espera de páginas.
    auto* window = static_cast<std::uint8_t*>(reserve(nullptr, 16 * page, MEM_RESERVE | pages_64k, 0, PAGE_READWRITE));
    LT_CHECK(window != nullptr);
    MemoryTotals totals = memory_totals();
    LT_CHECK_EQ(totals.placeholder_bytes, std::uint64_t{16 * page});
    LT_CHECK_EQ(totals.reserved_bytes, std::uint64_t{0});

    // Ocho páginas. Los números cuentan marcos de 4 KiB: múltiplos de 16, nunca 0.
    std::size_t count = 8;
    std::size_t numbers[8] = {};
    LT_CHECK(allocate_pages(0, &count, numbers));
    LT_CHECK_EQ(count, std::size_t{8});
    for (std::size_t index = 0; index < 8; ++index) {
        LT_CHECK(numbers[index] != 0 && numbers[index] % 16 == 0);
        LT_CHECK(index == 0 || numbers[index] == numbers[index - 1] + 16);
    }
    totals = memory_totals();
    LT_CHECK_EQ(totals.physical_bytes, std::uint64_t{8 * page});
    LT_CHECK_EQ(totals.physical_used_bytes, std::uint64_t{0}); // pedidas, aún sin memoria

    // Se muestran cuatro al principio del marcador, y se escribe en ellas.
    LT_CHECK(map(window, 4, numbers) == window);
    for (std::size_t index = 0; index < 4; ++index) {
        std::memset(window + index * page, static_cast<int>(0x10 + index), page);
    }
    totals = memory_totals();
    LT_CHECK_EQ(totals.physical_used_bytes, std::uint64_t{4 * page});
    LT_CHECK_EQ(totals.view_bytes, std::uint64_t{4 * page});

    // Dónde cae cada dirección dentro del lote: las cuatro páginas van seguidas, así que
    // desde cualquier punto el tramo llega hasta el final de la cuarta.
    MemoryPlace place;
    LT_CHECK(memory_locate(reinterpret_cast<std::uint64_t>(window) + page + 100, place));
    LT_CHECK(place.base != nullptr && place.lot != 0 && place.openable);
    LT_CHECK_EQ(static_cast<const std::uint8_t*>(place.base)[place.offset], std::uint8_t{0x11});
    LT_CHECK_EQ(place.lot_bytes, std::uint64_t{8 * page});
    LT_CHECK_EQ(place.offset, std::uint64_t{page + 100});
    LT_CHECK_EQ(place.run, std::uint64_t{3 * page - 100});
    LT_CHECK(!memory_locate(reinterpret_cast<std::uint64_t>(window) + 4 * page, place)); // marcador sin páginas
    LT_CHECK(!memory_locate(0x1000, place));

    // Lo que se ve en una dirección, visto también en otra: es lo que pide el juego
    // cuando manda a la tarjeta poner páginas de su almacén en el rango de la tarjeta.
    std::uint8_t* card = window + 5 * page;
    const std::uint64_t card_address = reinterpret_cast<std::uint64_t>(card);
    const std::uint64_t window_address = reinterpret_cast<std::uint64_t>(window);
    LT_CHECK(memory_alias(card_address, window_address + page, 2 * page));
    LT_CHECK(card[0] == 0x11 && card[page] == 0x12);
    card[7] = 0x66;
    LT_CHECK(window[page + 7] == 0x66); // la misma memoria
    LT_CHECK(memory_locate(card_address, place));
    LT_CHECK_EQ(place.offset, std::uint64_t{page});
    LT_CHECK_EQ(place.run, std::uint64_t{2 * page});
    // Un origen sin páginas no cambia nada; y sin origen, se quitan.
    LT_CHECK(!memory_alias(card_address, window_address + 4 * page, page));
    LT_CHECK(card[0] == 0x11);
    LT_CHECK(!memory_alias(card_address + 1, window_address, page));
    LT_CHECK(memory_alias(card_address, 0, 2 * page));
    LT_CHECK(!memory_locate(card_address, place));
    window[page + 7] = 0x11;

    // Las mismas páginas en otra dirección: es la misma memoria.
    std::uint8_t* alias = window + 8 * page;
    const std::size_t swapped[2] = {numbers[2], numbers[1]};
    LT_CHECK(map(alias, 2, swapped) == alias);
    LT_CHECK(alias[0] == 0x12 && alias[page] == 0x11);
    alias[5] = 0x77;
    LT_CHECK(window[2 * page + 5] == 0x77);
    totals = memory_totals();
    LT_CHECK_EQ(totals.physical_used_bytes, std::uint64_t{4 * page}); // ninguna página nueva
    // En el alias las páginas van en otro orden que en el lote: el tramo es de una sola.
    const std::uint64_t first_lot = place.lot;
    LT_CHECK(memory_locate(reinterpret_cast<std::uint64_t>(alias) + 8, place));
    LT_CHECK_EQ(place.lot, first_lot);
    LT_CHECK_EQ(place.offset, std::uint64_t{2 * page + 8});
    LT_CHECK_EQ(place.run, std::uint64_t{page - 8});

    // Quitar una página de en medio deja las vecinas como estaban.
    LT_CHECK(map(window + page, 1, nullptr) == window + page);
    LT_CHECK(window[0] == 0x10 && window[2 * page] == 0x12 && window[3 * page] == 0x13);
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(window + page, &info, sizeof(info));
    LT_CHECK(info.State == MEM_RESERVE); // vuelve a ser un marcador
    // Y la página sigue existiendo: se puede volver a mostrar con lo que tenía.
    LT_CHECK(map(window + page, 1, numbers + 1) == window + page);
    LT_CHECK(window[page] == 0x11);

    // Mostrar encima de lo que ya hay lo sustituye.
    LT_CHECK(map(window, 2, numbers + 4) == window);
    window[0] = 0x44;
    LT_CHECK(window[2 * page] == 0x12);

    // De una en una, en direcciones sueltas; el número 0 quita.
    void* const places[3] = {window + 12 * page, window + 14 * page, window + 8 * page};
    const std::size_t each[3] = {numbers[0], numbers[3], 0};
    LT_CHECK(scatter(places, 3, each));
    LT_CHECK(window[12 * page] == 0x10 && window[14 * page] == 0x13);
    VirtualQuery(window + 8 * page, &info, sizeof(info));
    LT_CHECK(info.State == MEM_RESERVE);

    // Una página que no existe no se muestra.
    const std::size_t unknown[1] = {numbers[7] + 16};
    LT_CHECK(map(window + 15 * page, 1, unknown) == nullptr);

    // Liberar las páginas no rompe lo que sigue mostrado.
    LT_CHECK(free_pages(8, numbers));
    LT_CHECK(window[12 * page] == 0x10);
    LT_CHECK(map(window + 15 * page, 1, numbers) == nullptr);
    LT_CHECK_EQ(memory_totals().physical_bytes, std::uint64_t{0});

    count = 0;
    LT_CHECK(!allocate_pages(0, &count, numbers));
    LT_CHECK(!allocate_pages(0, nullptr, numbers));
}

void test_budget()
{
    std::puts("-- lo que se le dice al juego");
    struct WorkingSet {
        std::size_t title_limit, title_used, tools_limit, tools_used;
        std::uint32_t stack_used, physical_pages;
        std::size_t gpu_optimal_limit, gpu_optimal_used, tools_gpu_optimal_limit, tools_gpu_optimal_used;
        std::uint32_t kernel_pool_used, kernel_pool_limit;
    };
    using StatsFn = BOOL(WINAPI*)(std::uint32_t, WorkingSet*);
    using TransferFn = BOOL(WINAPI*)(std::uint32_t, std::size_t);
    using ToolsFn = BOOL(WINAPI*)();
    struct Config {
        std::uint32_t flags, page_table_pages, preserved_bytes, reserved;
        std::uint64_t lowest, highest;
    };
    using ConfigureFn = HRESULT(WINAPI*)(Config*);

    memory_reset();
    const auto stats = find<StatsFn>("XMemGetWorkingSetStatistics");
    const auto transfer = find<TransferFn>("XMemTransferMemory");
    WorkingSet set{};
    LT_CHECK(stats(0, &set));
    LT_CHECK_EQ(set.title_limit, std::size_t{7776} << 20);
    LT_CHECK_EQ(set.gpu_optimal_limit, std::size_t{0});
    LT_CHECK_EQ(set.tools_limit, std::size_t{0});
    // Recién arrancada no usa nada: no se cuenta la memoria del proceso entero.
    LT_CHECK_EQ(set.title_used, std::size_t{0});
    LT_CHECK(!stats(0, nullptr));

    // Ceder memoria al sistema baja el límite, en pasos de 2 MiB.
    LT_CHECK(transfer(0, 1));
    LT_CHECK(!transfer(1, 4096));
    LT_CHECK(!transfer(0, std::size_t{8000} << 20));
    LT_CHECK(stats(0, &set));
    LT_CHECK_EQ(set.title_limit, (std::size_t{7776} << 20) - (std::size_t{2} << 20));

    MemoryOptions options;
    options.model = ConsoleModel::series_x;
    memory_reset(options);
    LT_CHECK(stats(0, &set));
    LT_CHECK_EQ(set.gpu_optimal_limit, std::size_t{10} << 30);
    LT_CHECK_EQ(set.title_limit, (std::size_t{10} << 30) + (std::size_t{7} << 29));

    LT_CHECK(find<ToolsFn>("XMemIsToolsMemAvailable")() == FALSE);

    const auto configure = find<ConfigureFn>("D3D12ConfigureVirtualMemoryX");
    Config config{1, 2, 3, 0, 0, 0};
    LT_CHECK(configure(&config) == S_OK);
    LT_CHECK(config.lowest != 0 && config.highest > config.lowest);
    LT_CHECK(config.flags == 1 && config.page_table_pages == 2 && config.preserved_bytes == 3);
    LT_CHECK(configure(nullptr) == E_INVALIDARG);
    LT_CHECK(memory_totals().calls > 0);
}

} // namespace

int main()
{
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0); // si algo falla a media prueba, que se vea hasta dónde llegó
    test_virtual();
    test_heap();
    test_physical();
    test_budget();
    memory_reset();
    return lt_test::finish("lt_console");
}
