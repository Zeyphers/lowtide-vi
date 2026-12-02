#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "lt/loader/title_loader.h"

// El lado gráfico: los objetos que el juego recibe cuando pide el dispositivo de la
// consola.
//
// Por ahora es un dispositivo que escucha: contesta lo que el juego necesita para
// seguir, apunta lo que se le pide y no dibuja nada. Un método que todavía no está
// escrito para la ejecución y dice cuál es, igual que una función importada sin nadie
// detrás. Qué espera el juego de cada método se ha leído en la capa de referencia
// (cool_fox, GPL-3.0-or-later, `crates/victory-gpu`).
namespace lt::graphics {

std::vector<loader::OwnExport> graphics_exports();

// Lo que el juego ve como su televisor y su tarjeta. La consola anuncia el televisor al
// que está conectada; la memoria es la que la consola da a los juegos (el modelo
// pequeño no distingue memoria de tarjeta).
struct DisplayOptions {
    std::uint32_t width = 1920;
    std::uint32_t height = 1080;
    std::uint64_t card_memory = 0;
    std::uint64_t shared_memory = 7776ull << 20;
};
void set_display(const DisplayOptions& options);

// La tarjeta de verdad debajo del dispositivo (opcional). Sin ella el dispositivo solo
// escucha. Con ella, lo que el juego borra y presenta llega a su ventana; los dibujos
// todavía no. Falso, con el motivo, si la máquina no puede.
struct HostOptions {
    bool software = false; // el adaptador por software de Windows, para pruebas
};
bool start_host(const HostOptions& options, std::string& error);
void stop_host();
// Dónde cae una dirección del juego dentro de un lote de páginas de su memoria. Con
// esto la tarjeta abre el lote entero y lee los búferes del juego en su sitio, sin
// copiarlos. Lo contesta quien reparte la memoria del juego (la capa de consola).
struct GameMemoryPlace {
    std::uint64_t lot = 0;       // el lote, por un número que no se repite
    void* base = nullptr;        // una vista del lote entero, que vive hasta el final
    std::uint64_t lot_bytes = 0;
    std::uint64_t offset = 0;    // dónde cae la dirección dentro del lote
    std::uint64_t run = 0;       // bytes seguidos desde ahí en el orden del lote
    bool openable = false;       // el lote tiene su memoria comprometida
};
using MemoryLocator = bool (*)(std::uint64_t address, GameMemoryPlace& out);
void set_memory_locator(MemoryLocator locator);

// El juego manda a la tarjeta poner páginas de su almacén en direcciones del rango de la
// tarjeta. Quien reparte la memoria del juego lo hace de verdad: `to` pasa a mostrar las
// mismas páginas que `from` (o ninguna, con `from` 0). Sin esto, ese rango no tiene
// memoria detrás y lo que el juego carga por partes no se puede leer.
using PageMapper = bool (*)(std::uint64_t to, std::uint64_t from, std::uint64_t bytes);
void set_page_mapper(PageMapper mapper);

// Guarda en un PNG lo último que el juego presentó en la tarjeta. Falso si no hay nada.
bool save_frame(const std::filesystem::path& file);

// Los sombreadores ya traducidos para la tarjeta: una caché en disco que el usuario llenó
// antes con el traductor de la capa de referencia. El fichero que la describe es local
// (`nombre<TAB>valor`): `cache`, la carpeta, y `translation`, la huella de 32 bytes del
// traductor que la escribió, en hexadecimal (una línea por huella, la preferida antes).
// Falso, con el motivo, si no hay o no vale.
bool use_shader_cache(const std::filesystem::path& description, std::string& error);

// De dónde sale la memoria de los recursos que la piden al dispositivo: del reparto
// general de la consola, que el juego desvía a sus propios almacenes y contabiliza.
using AllocateRoutine = void* (*)(std::size_t size, std::uint64_t attributes);
using ReleaseRoutine = void (*)(void* address, std::uint64_t attributes);
void set_card_allocator(AllocateRoutine allocate, ReleaseRoutine release);

// Lo que se avisa cuando el juego pide algo que no está escrito.
struct Stop {
    const char* object = "";           // sobre qué clase de objeto
    unsigned slot = 0;                 // posición del método en su tabla
    std::uint64_t caller = 0;          // dirección de retorno de quien llamó
    bool interface_asked = false;      // no es un método: se pidió una interfaz desconocida
    std::uint8_t interface_id[16] = {}; // cuál, tal como está en memoria
};

// Si el que escucha vuelve, el método contesta «no implementado» y el juego sigue.
using StopHandler = void (*)(const Stop& stop, void* context);
void set_stop_handler(StopHandler handler, void* context);

// Cuántas veces se ha llamado a cada método escrito.
struct MethodCalls {
    const char* object = "";
    unsigned slot = 0;
    std::uint64_t calls = 0;
};
std::vector<MethodCalls> method_calls();

// Cuentas generales, una frase por línea.
std::vector<std::string> summary();

} // namespace lt::graphics
