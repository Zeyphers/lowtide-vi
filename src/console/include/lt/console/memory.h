#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "lt/loader/title_loader.h"

// Memoria de consola: lo que el juego pide a `xmem.dll` y la configuración de memoria
// gráfica que pide antes de nada.
//
// Qué espera el juego de cada función está tomado de la capa de referencia (cool_fox,
// GPL-3.0-or-later, `crates/victory-hle/src/modules/xmem.rs`). Lo que cambia aquí:
//
//   - La memoria del juego no se vigila. La capa de referencia la reserva con
//     vigilancia de escrituras porque su parte gráfica copia lo que cambia; aquí la
//     parte gráfica se enterará por las funciones del motor, no por la memoria.
//   - Cada reserva queda apuntada en un registro propio, con quién la pidió.
//   - Al juego se le dice cuánta memoria usa él, no cuánta usa el proceso entero.
namespace lt::console {

// Cuánta memoria tiene la consola que el juego cree habitar.
enum class ConsoleModel : std::uint8_t { series_s, series_x };

struct MemoryOptions {
    ConsoleModel model = ConsoleModel::series_s;
    // Los lotes de páginas físicas se crean con su memoria ya comprometida. Así un lote
    // entero puede abrirse como memoria de la tarjeta, que entonces lee y escribe los
    // bytes del juego donde están, sin copias (Direct3D 12 no abre un lote solo
    // reservado). Si el PC no puede comprometer un lote, ese lote se queda reservado.
    bool card_readable = true;
};

// Hay que llamarla antes de cargar el juego. Deja la memoria de consola como recién
// arrancada: sin reservas ni páginas.
void memory_reset(const MemoryOptions& options = {});

// Las funciones propias que hay que pasar al cargador.
std::vector<loader::OwnExport> memory_exports();

// Tras cargar: de dónde sacar las rutinas de reserva que el juego exporta para que la
// consola las use (`__XMemAllocationHooks__`).
void memory_attach(void* title_base);

enum class RegionKind : std::uint8_t {
    reserved,    // direcciones apartadas con XMemVirtualAlloc
    placeholder, // apartadas para recibir páginas físicas
    view,        // páginas físicas mostradas en una dirección
};

struct MemoryRegion {
    std::uint64_t base = 0;
    std::uint64_t size = 0;
    RegionKind kind = RegionKind::reserved;
    std::uint32_t protect = 0; // la protección que pidió el juego, con sus bits de consola
    std::uint64_t flags = 0;   // los indicadores de XMem que pidió
    std::uint64_t caller = 0;  // dirección de retorno de quien la pidió
};

struct MemoryTotals {
    std::uint64_t reserved_bytes = 0;      // direcciones apartadas (sin contar marcadores)
    std::uint64_t committed_bytes = 0;     // de ellas, con memoria detrás
    std::uint64_t placeholder_bytes = 0;   // apartadas para páginas físicas
    std::uint64_t heap_bytes = 0;          // bloques vivos del reparto por defecto
    std::uint64_t heap_blocks = 0;
    std::uint64_t physical_bytes = 0;      // páginas físicas que el juego tiene
    std::uint64_t physical_used_bytes = 0; // de ellas, las que ha llegado a mostrar
    std::uint64_t view_bytes = 0;          // direcciones que muestran páginas físicas
    std::uint64_t calls = 0;               // llamadas a funciones de memoria de consola
    std::uint64_t backed_bytes = 0;        // de lo reservado, lo que es un lote que la tarjeta puede abrir

    // Lo que se le dice al juego que usa.
    std::uint64_t title_used() const { return committed_bytes + heap_bytes + physical_used_bytes; }
};

MemoryTotals memory_totals();
std::vector<MemoryRegion> memory_regions(); // ordenadas por dirección

// Páginas físicas por su número, estén mostradas en alguna dirección o no. Lo usa la
// lectura de disco, que recibe como destino una lista de números de página.
//
// `numbers` trae un número por cada 64 KiB de destino; `offset` es dónde empieza el
// destino dentro de la primera página.
bool memory_pages_known(const std::size_t* numbers, std::size_t count);
bool memory_write_pages(const std::size_t* numbers, std::size_t count, std::size_t offset, const std::uint8_t* data,
    std::size_t length);

// Dónde cae, dentro de un lote de páginas físicas, lo que el juego ve en una dirección.
struct MemoryPlace {
    std::uint64_t lot = 0;       // el lote, por su número (no se repite)
    // Una vista del lote entero (solo si `openable`), que sigue en pie hasta el final aunque
    // el juego suelte el lote: la tarjeta lo abre por esta dirección. No se da la sección:
    // abrirla con OpenExistingHeapFromFileMapping deja su memoria comprometida en Windows
    // para siempre, incluso tras cerrarlo todo y salir; solo se recupera reiniciando.
    void* base = nullptr;
    std::uint64_t lot_bytes = 0; // lo que mide el lote entero
    std::uint64_t offset = 0;    // dónde cae la dirección dentro del lote
    std::uint64_t run = 0;       // bytes seguidos, desde ahí, que el juego ve en el orden del lote
    bool openable = false;       // el lote tiene su memoria comprometida
};
// Falso si en esa dirección no hay páginas físicas mostradas.
bool memory_locate(std::uint64_t address, MemoryPlace& out);

// Hace que `[to, to + bytes)` muestre las mismas páginas físicas que `[from, from + bytes)`,
// en lugar de lo que mostrara; con `from` 0, las quita. Es lo que pide el juego cuando
// manda a la tarjeta poner páginas de su almacén en el rango de direcciones de la
// tarjeta: en la consola son la misma memoria vista en dos sitios. Falso si alguna
// página de origen no es memoria física mostrada, o si Windows se niega.
bool memory_alias(std::uint64_t to, std::uint64_t from, std::uint64_t bytes);

// El reparto general de la consola, para quien crea memoria en nombre del juego (el lado
// gráfico): pasa por las rutinas del juego si las tiene, como en la consola.
void* memory_allocate(std::size_t size, std::uint64_t attributes);
void memory_release(void* address, std::uint64_t attributes);

// Para pruebas: pone a mano las rutinas del juego en vez de leerlas de su imagen.
void memory_set_allocation_hooks(void* allocate, void* release);

} // namespace lt::console
