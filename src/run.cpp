// lowtide run: le da el control al juego y cuenta hasta dónde llega.
//
// El juego corre en un hilo propio, creado por el anfitrión. Hay cuatro finales, y en
// todos se escribe dónde estaba y qué funciones importadas había llamado hasta ahí:
//   - llama a una importación que nadie implementa;
//   - falla (acceso a memoria indebido, instrucción desconocida...);
//   - pide terminar;
//   - sigue en marcha cuando se acaba el tiempo.
#include "host.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <windows.h>

#include <tlhelp32.h>

#include "lt/console/audio.h"
#include "lt/console/files.h"
#include "lt/console/input.h"
#include "lt/console/libraries.h"
#include "lt/console/memory.h"
#include "lt/console/network.h"
#include "lt/console/runtime.h"
#include "lt/console/storage.h"
#include "lt/console/system.h"
#include "lt/graphics/graphics.h"
#include "lt/loader/process_identity.h"
#include "lt/port/port.h"
#include "lt/loader/title_loader.h"
#include "lt/titledb/files.h"
#include "lt/titledb/symbolize.h"

namespace fs = std::filesystem;
using namespace lt::loader;

namespace lt::host {

namespace {

constexpr int exit_failed = 1;
constexpr int exit_denied = 3;
constexpr int exit_crashed = 4;
constexpr int exit_timeout = 5;

LoadedTitle* g_title = nullptr;
bool g_keep_going = false;
const titledb::Symbolizer* g_symbolizer = nullptr;
std::mutex g_report_mutex; // un informe cada vez, aunque paren dos hilos a la par

// --- avisos TLS -----------------------------------------------------------------
//
// La copia preparada no lleva su lista de avisos TLS, así que Windows no los llama.
// Los llama el anfitrión: el de alta de proceso antes del punto de entrada, y los de
// alta y baja de hilo desde su propio aviso TLS, que Windows sí llama en cada hilo.

struct TlsTarget {
    PIMAGE_TLS_CALLBACK callback = nullptr;
    void* module = nullptr;
};
std::vector<TlsTarget> g_tls_targets;
std::atomic<bool> g_forward_tls{false};

void NTAPI host_tls_callback(PVOID, DWORD reason, PVOID)
{
    // Lo primero en cada hilo nuevo: su copia del almacenamiento por hilo del juego.
    if (reason == DLL_THREAD_ATTACH) {
        loader::title_tls_thread_started();
    }
    if (!g_forward_tls.load(std::memory_order_acquire) || (reason != DLL_THREAD_ATTACH && reason != DLL_THREAD_DETACH)) {
        return;
    }
    for (const TlsTarget& target : g_tls_targets) {
        target.callback(target.module, reason, nullptr);
    }
}

} // namespace

} // namespace lt::host

// El enlazador solo conserva el aviso si alguien lo nombra.
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:lt_host_tls_callback")
#pragma const_seg(".CRT$XLB")
extern "C" const PIMAGE_TLS_CALLBACK lt_host_tls_callback = lt::host::host_tls_callback;
#pragma const_seg()

namespace lt::host {

namespace {

// --- informes -------------------------------------------------------------------

std::string describe(std::uint64_t address)
{
    char text[64];
    for (const auto& module : g_title->modules()) {
        const auto base = reinterpret_cast<std::uint64_t>(module->base);
        if (address >= base && address < base + module->size) {
            const auto rva = static_cast<std::uint32_t>(address - base);
            if (module.get() == &g_title->title()) {
                return g_symbolizer->describe(rva);
            }
            std::snprintf(text, sizeof(text), "+%#x", rva);
            return module->name + text;
        }
    }
    if (const AddressRange* range = g_title->plan().find(address)) {
        return "código de la capa (" + range->owner + ")";
    }
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(address), &module) && module != nullptr) {
        wchar_t path[MAX_PATH];
        const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
        const std::string name = titledb::path_text(fs::path(std::wstring(path, length)).filename());
        std::snprintf(text, sizeof(text), "+%#llx", static_cast<unsigned long long>(address - reinterpret_cast<std::uint64_t>(module)));
        return name + text;
    }
    std::snprintf(text, sizeof(text), "%#llx", static_cast<unsigned long long>(address));
    return text;
}

// Recorre la pila a partir de un contexto, con las tablas de Windows.
void print_stack(CONTEXT context, int limit)
{
    std::printf("  pila:\n");
    for (int frame = 0; frame < limit && context.Rip != 0; ++frame) {
        std::printf("    %2d  %s\n", frame, describe(context.Rip).c_str());
        DWORD64 base = 0;
        const PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
        if (entry == nullptr) {
            if (IsBadReadPtr(reinterpret_cast<const void*>(context.Rsp), 8)) {
                break;
            }
            context.Rip = *reinterpret_cast<DWORD64*>(context.Rsp);
            context.Rsp += 8;
        } else {
            void* handler_data = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, entry, &context, &handler_data, &establisher, nullptr);
        }
    }
}

// Whether an address is in the game's own code (its executable or a library it ships).
bool in_title(std::uint64_t address)
{
    for (const auto& module : g_title->modules()) {
        const auto base = reinterpret_cast<std::uint64_t>(module->base);
        if (address >= base && address < base + module->size) {
            return true;
        }
    }
    return false;
}

// The return addresses of a suspended thread's stack, into a fixed array. Nothing here
// allocates: the thread may hold the heap's lock until it is resumed.
int walk_stack(CONTEXT context, DWORD64* frames, int limit)
{
    int count = 0;
    while (count < limit && context.Rip != 0) {
        frames[count++] = context.Rip;
        DWORD64 base = 0;
        const PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
        if (entry == nullptr) {
            if (IsBadReadPtr(reinterpret_cast<const void*>(context.Rsp), 8)) {
                break;
            }
            context.Rip = *reinterpret_cast<DWORD64*>(context.Rsp);
            context.Rsp += 8;
        } else {
            void* handler_data = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, entry, &context, &handler_data, &establisher, nullptr);
        }
    }
    return count;
}

// At a timeout, the other threads running the game's code, with the name the game gave
// them: what a load is waiting on is usually one of these, not the main thread. Each
// thread is suspended only while its frames are collected, and resumed before anything
// is printed.
void print_other_threads(DWORD main_thread)
{
    constexpr int limit = 16;
    struct Seen {
        DWORD id;
        int count;
        DWORD64 frames[limit];
    };
    std::vector<DWORD> ids;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return;
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID == GetCurrentProcessId() && entry.th32ThreadID != main_thread &&
            entry.th32ThreadID != GetCurrentThreadId()) {
            ids.push_back(entry.th32ThreadID);
        }
    }
    CloseHandle(snapshot);
    std::vector<Seen> seen(ids.size());
    std::size_t kept = 0;
    for (const DWORD id : ids) {
        const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, id);
        if (thread == nullptr) {
            continue;
        }
        Seen& slot = seen[kept];
        slot.id = id;
        slot.count = 0;
        if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(thread, &context)) {
                slot.count = walk_stack(context, slot.frames, limit);
            }
            ResumeThread(thread);
        }
        CloseHandle(thread);
        for (int frame = 0; frame < slot.count; ++frame) {
            if (in_title(slot.frames[frame])) {
                ++kept;
                break;
            }
        }
    }
    std::printf("  other threads in the game's code: %zu\n", kept);
    for (std::size_t index = 0; index < kept; ++index) {
        const Seen& slot = seen[index];
        std::string name;
        if (const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, slot.id)) {
            PWSTR wide = nullptr;
            if (SUCCEEDED(GetThreadDescription(thread, &wide)) && wide != nullptr) {
                for (const wchar_t* c = wide; *c != 0; ++c) {
                    name.push_back(*c < 0x80 ? static_cast<char>(*c) : '?');
                }
                LocalFree(wide);
            }
            CloseHandle(thread);
        }
        if (name.empty()) {
            std::printf("  thread %lu\n", slot.id);
        } else {
            std::printf("  thread %lu, named %s\n", slot.id, name.c_str());
        }
        for (int frame = 0; frame < slot.count; ++frame) {
            std::printf("    %2d  %s\n", frame, describe(slot.frames[frame]).c_str());
        }
    }
}

void print_calls()
{
    std::vector<const Gate*> called;
    std::uint64_t total = 0;
    for (const auto& gate : g_title->gateways().gates()) {
        if (gate->calls() != 0) {
            called.push_back(gate.get());
            total += gate->calls();
        }
    }
    std::sort(called.begin(), called.end(), [](const Gate* a, const Gate* b) { return a->calls() > b->calls(); });
    std::printf("  importaciones llamadas hasta aquí: %zu distintas, %llu llamadas\n", called.size(),
        static_cast<unsigned long long>(total));
    for (const Gate* gate : called) {
        std::printf("    %10llu  %-9s %s!%s\n", static_cast<unsigned long long>(gate->calls()),
            class_name(gate->import_class()), gate->library().c_str(), gate->symbol().c_str());
    }
    for (const std::string& blocked : console::network_blocked()) {
        std::printf("  red: %s\n", blocked.c_str());
    }
    const std::vector<console::LibraryAsk> asks = console::library_asks();
    std::printf("  bibliotecas y funciones que el juego busca por su cuenta: %zu\n", asks.size());
    for (const console::LibraryAsk& ask : asks) {
        std::printf("    %7.1f s  %-18s %s%s, %llu veces, desde %s\n", ask.first_seconds, ask.how.c_str(), ask.name.c_str(),
            ask.found ? "" : " (no hay)", ask.count, describe(ask.caller).c_str());
    }
    for (const std::string& line : console::runtime_notes()) {
        std::printf("  motor de juego: %s\n", line.c_str());
    }
    for (const console::RuntimeQuery& query : console::runtime_queries()) {
        const auto guid = [](const console::RuntimeGuid& g) {
            char text[40];
            std::snprintf(text, sizeof(text), "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", g.a, g.b, g.c, g.d[0],
                g.d[1], g.d[2], g.d[3], g.d[4], g.d[5], g.d[6], g.d[7]);
            return std::string(text);
        };
        std::printf("    %7.1f s  área %s / %s: %s, %llu veces, desde %s\n", query.first_seconds,
            guid(query.provider).c_str(), guid(query.iid).c_str(), query.area != nullptr ? query.area : "sin escribir",
            query.count, describe(query.caller).c_str());
    }
    for (const std::string& line : console::input_notes()) {
        std::printf("  entrada: %s\n", line.c_str());
    }
    for (const std::string& line : console::audio_notes()) {
        std::printf("  audio: %s\n", line.c_str());
    }
    for (const std::string& line : console::system_notes()) {
        std::printf("  sistema: %s\n", line.c_str());
    }
    const console::StorageTotals disk = console::storage_totals();
    std::printf("  disco: %llu ficheros abiertos (%llu no encontrados), %llu peticiones (%llu fallidas), %.1f MiB leídos\n",
        static_cast<unsigned long long>(disk.files_opened), static_cast<unsigned long long>(disk.files_missing),
        static_cast<unsigned long long>(disk.requests), static_cast<unsigned long long>(disk.requests_failed),
        static_cast<double>(disk.bytes_read) / (1024.0 * 1024.0));
    for (const std::string& line : console::storage_notes()) {
        std::printf("    %s\n", line.c_str());
    }
    const std::vector<std::string> paths = console::files_notes();
    std::printf("  ficheros: %zu rutas distintas pedidas\n", paths.size());
    for (std::size_t index = 0; index < paths.size() && index < 60; ++index) {
        std::printf("    %s\n", paths[index].c_str());
    }
    const console::MemoryTotals memory = console::memory_totals();
    const auto megabytes = [](std::uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
    std::printf("  memoria de consola: %.1f MiB reservados (%.1f con contenido, %.1f en lotes que la tarjeta puede abrir),\n"
                "    %.1f MiB de reparto general en %llu bloques,\n"
                "    %.1f MiB de páginas físicas (%.1f usadas), %.1f MiB apartados para mostrarlas\n",
        megabytes(memory.reserved_bytes), megabytes(memory.committed_bytes), megabytes(memory.backed_bytes),
        megabytes(memory.heap_bytes),
        static_cast<unsigned long long>(memory.heap_blocks), megabytes(memory.physical_bytes),
        megabytes(memory.physical_used_bytes), megabytes(memory.placeholder_bytes));
    for (const console::MemoryRegion& region : console::memory_regions()) {
        if (region.kind != console::RegionKind::view) {
            std::printf("    %#014llx  %10.1f MiB  %s  protección %#x, indicadores %#llx, pedida por %s\n",
                static_cast<unsigned long long>(region.base), megabytes(region.size),
                region.kind == console::RegionKind::placeholder ? "para páginas" : "reserva     ", region.protect,
                static_cast<unsigned long long>(region.flags), describe(region.caller).c_str());
        }
    }
    const std::vector<graphics::MethodCalls> methods = graphics::method_calls();
    for (const std::string& line : port::summary()) {
        std::printf("  port, %s\n", line.c_str());
    }
    for (const std::string& line : graphics::summary()) {
        std::printf("  lado gráfico, %s\n", line.c_str());
    }
    // (El directorio de trabajo es ya la carpeta `run` de la carpeta local.)
    if (graphics::save_frame("fotograma.png")) {
        std::printf("  lado gráfico, último fotograma presentado guardado en fotograma.png (carpeta run de la local)\n");
    }
    if (!methods.empty()) {
        std::printf("  lado gráfico: %zu métodos distintos atendidos\n", methods.size());
        for (const graphics::MethodCalls& method : methods) {
            std::printf("    %10llu  %s, método %u\n", static_cast<unsigned long long>(method.calls), method.object,
                method.slot);
        }
    }
    std::fflush(stdout);
}

// El juego ha pedido a un objeto gráfico un método, o una interfaz, que no está escrito.
void on_graphics_stop(const graphics::Stop& stop, void*)
{
    const std::lock_guard<std::mutex> lock(g_report_mutex);
    char what[160];
    if (stop.interface_asked) {
        const std::uint8_t* id = stop.interface_id;
        std::snprintf(what, sizeof(what),
            "%s: interfaz %02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", stop.object, id[3],
            id[2], id[1], id[0], id[5], id[4], id[7], id[6], id[8], id[9], id[10], id[11], id[12], id[13], id[14],
            id[15]);
    } else {
        std::snprintf(what, sizeof(what), "%s: método %u (posición %#x de su tabla)", stop.object, stop.slot,
            stop.slot * 8);
    }
    if (g_keep_going) {
        static std::vector<std::string> told;
        if (std::find(told.begin(), told.end(), what) == told.end()) {
            told.emplace_back(what);
            std::printf("lado gráfico sin escribir, se contesta que no: %s, llamada desde %s\n", what,
                describe(stop.caller).c_str());
            std::fflush(stdout);
        }
        return;
    }
    std::printf("\nPARADA: el juego ha pedido al lado gráfico algo que todavía no está escrito\n");
    std::printf("  %s\n", what);
    std::printf("  llamada desde: %s\n", describe(stop.caller).c_str());
    CONTEXT context;
    RtlCaptureContext(&context);
    print_stack(context, 24);
    print_calls();
    TerminateProcess(GetCurrentProcess(), exit_denied);
}

void on_denied(const Gate& gate, std::uint64_t caller, void*)
{
    const std::lock_guard<std::mutex> lock(g_report_mutex);
    if (g_keep_going) {
        if (gate.calls() == 1) {
            std::printf("sin implementar, se le devuelve 0: %s!%s, llamada desde %s\n", gate.library().c_str(),
                gate.symbol().c_str(), describe(caller).c_str());
            std::fflush(stdout);
        }
        return;
    }
    std::printf("\nPARADA: el juego ha llamado a una función que todavía no tiene nadie detrás\n");
    std::printf("  función: %s!%s\n", gate.library().c_str(), gate.symbol().c_str());
    std::printf("  llamada desde: %s\n", describe(caller).c_str());
    CONTEXT context;
    RtlCaptureContext(&context);
    print_stack(context, 24);
    print_calls();
    TerminateProcess(GetCurrentProcess(), exit_denied);
}

const char* exception_name(DWORD code)
{
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
        return "acceso a memoria indebido";
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        return "instrucción que este procesador no tiene";
    case EXCEPTION_PRIV_INSTRUCTION:
        return "instrucción reservada al sistema";
    case EXCEPTION_BREAKPOINT:
        return "punto de parada";
    case EXCEPTION_STACK_OVERFLOW:
        return "pila agotada";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        return "división entre cero";
    default:
        return "excepción sin tratar";
    }
}

LONG WINAPI on_unhandled(EXCEPTION_POINTERS* info)
{
    const std::lock_guard<std::mutex> lock(g_report_mutex);
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    std::printf("\nFALLO: %s (código %#lx)\n", exception_name(record.ExceptionCode), record.ExceptionCode);
    std::printf("  en: %s\n", describe(reinterpret_cast<std::uint64_t>(record.ExceptionAddress)).c_str());
    if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2) {
        const char* what = record.ExceptionInformation[0] == 0 ? "leer" : record.ExceptionInformation[0] == 1 ? "escribir" : "ejecutar";
        const std::uint64_t address = record.ExceptionInformation[1];
        std::printf("  al %s la dirección %#llx\n", what, static_cast<unsigned long long>(address));
        // Si cae en memoria que el juego pidió a la consola, se dice en cuál: un acceso a un rango
        // que el propio juego apartó sin permiso para el procesador es un dato, no un fallo nuestro.
        for (const console::MemoryRegion& region : console::memory_regions()) {
            if (region.kind != console::RegionKind::view && address >= region.base && address - region.base < region.size) {
                const bool processor_denied = (region.protect & 0x1ffu) <= PAGE_NOACCESS;
                std::printf("  dentro del rango %#llx de %.1f MiB (protección %#x, pedido por %s)%s\n",
                    static_cast<unsigned long long>(region.base), static_cast<double>(region.size) / (1024.0 * 1024.0),
                    region.protect, describe(region.caller).c_str(),
                    processor_denied ? ": el juego lo apartó sin acceso para el procesador" : "");
                break;
            }
        }
    }
    print_stack(*info->ContextRecord, 24);
    // Ayuda para investigar un fallo: con LOWTIDE_FAULT_DUMP=<posición>:<bytes>[,...]
    // (hexadecimal, posiciones dentro del ejecutable del juego) se vuelcan esas zonas de
    // su memoria tal como están en el momento del fallo, y el reloj de alta resolución.
    char wanted[256];
    if (const DWORD length = GetEnvironmentVariableA("LOWTIDE_FAULT_DUMP", wanted, sizeof(wanted));
        length != 0 && length < sizeof(wanted)) {
        LARGE_INTEGER now;
        LARGE_INTEGER rate;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&rate);
        std::printf("  reloj: %lld a %lld por segundo\n", now.QuadPart, rate.QuadPart);
        for (const char* cursor = wanted; *cursor != 0;) {
            char* end = nullptr;
            const std::uint64_t rva = std::strtoull(cursor, &end, 16);
            std::uint64_t bytes = 0;
            if (end != nullptr && *end == ':') {
                bytes = std::strtoull(end + 1, &end, 16);
            }
            cursor = end != nullptr && *end == ',' ? end + 1 : "";
            for (std::uint64_t at = 0; at < bytes && bytes <= 0x10000; at += 8) {
                std::uint64_t value = 0;
                SIZE_T read = 0;
                ReadProcessMemory(GetCurrentProcess(), g_title->title().base + rva + at, &value, sizeof(value), &read);
                if (at % 32 == 0) {
                    std::printf("%s  %#llx:", at == 0 ? "" : "\n", static_cast<unsigned long long>(rva + at));
                }
                std::printf(read == sizeof(value) ? " %016llx" : " ----------------", static_cast<unsigned long long>(value));
            }
            std::printf("\n");
        }
    }
    print_calls();
    TerminateProcess(GetCurrentProcess(), exit_crashed);
    return EXCEPTION_EXECUTE_HANDLER;
}

// --- funciones propias de salida -------------------------------------------------

void report_exit(const char* how, unsigned code)
{
    const std::lock_guard<std::mutex> lock(g_report_mutex);
    std::printf("\nFIN: el juego ha pedido terminar (%s) con código %u\n", how, code);
    print_calls();
}

void WINAPI own_ExitProcess(UINT code)
{
    report_exit("ExitProcess", code);
    ExitProcess(code);
}

void own_exit(int code)
{
    report_exit("exit", static_cast<unsigned>(code));
    // La salida de verdad es la de la biblioteca de C del juego, que ejecuta lo que el
    // juego dejó registrado para el final.
    const HMODULE runtime = GetModuleHandleW(L"ucrtbase.dll");
    const auto real = runtime != nullptr ? reinterpret_cast<void (*)(int)>(GetProcAddress(runtime, "exit")) : nullptr;
    if (real != nullptr) {
        real(code);
    }
    ExitProcess(static_cast<UINT>(code));
}

// --- arranque ---------------------------------------------------------------------

// La biblioteca de C del juego saca los argumentos de la línea de órdenes del proceso,
// que es la del anfitrión. Se le cambia por una que solo nombra al juego.
void set_title_command_line(const fs::path& executable)
{
    static std::wstring wide;
    static std::string narrow;
    wide = L"\"" + executable.wstring() + L"\"";
    narrow = "\"" + titledb::path_text(executable) + "\"";
    const HMODULE runtime = GetModuleHandleW(L"ucrtbase.dll");
    if (runtime == nullptr) {
        return;
    }
    if (const auto get = reinterpret_cast<char** (*)()>(GetProcAddress(runtime, "__p__acmdln"))) {
        *get() = narrow.data();
    }
    if (const auto get = reinterpret_cast<wchar_t** (*)()>(GetProcAddress(runtime, "__p__wcmdln"))) {
        *get() = wide.data();
    }
}

DWORD WINAPI title_main(LPVOID)
{
    // Primero las bibliotecas que trae el juego, como lo haría Windows: sus avisos TLS y
    // luego su DllMain. Sus copias preparadas no tienen punto de entrada, así que Windows
    // no las ha iniciado; sin esto su biblioteca de C queda sin preparar (la tabla de
    // funciones de salida, por ejemplo) y falla en cuanto la usan.
    // Atajo: DllMain no recibe los avisos de alta y baja de hilo, solo sus avisos TLS.
    std::uint8_t* const title_base = g_title->title().base;
    for (const TlsTarget& target : g_tls_targets) {
        if (target.module != title_base) {
            target.callback(target.module, DLL_PROCESS_ATTACH, nullptr);
        }
    }
    for (const auto& loaded : g_title->modules()) {
        if (loaded->base == title_base || loaded->entry_rva == 0) {
            continue;
        }
        using DllMainFn = BOOL(WINAPI*)(void*, DWORD, void*);
        const auto dll_main = reinterpret_cast<DllMainFn>(loaded->base + loaded->entry_rva);
        if (!dll_main(loaded->base, DLL_PROCESS_ATTACH, nullptr)) {
            std::printf("aviso: %s ha contestado que no a su arranque (DllMain)\n", loaded->name.c_str());
            std::fflush(stdout);
        }
    }
    for (const TlsTarget& target : g_tls_targets) {
        if (target.module == title_base) {
            target.callback(target.module, DLL_PROCESS_ATTACH, nullptr);
        }
    }
    g_forward_tls.store(true, std::memory_order_release);
    const auto entry = reinterpret_cast<int (*)()>(g_title->entry_point());
    return static_cast<DWORD>(entry());
}

} // namespace

int command_run(const RunOptions& options)
{
    LoadOptions load;
    load.executable = options.executable;
    load.local = options.local;
    load.rewrite_instructions = options.rewrite_instructions;
    load.deny_action = options.keep_going ? DenyAction::return_zero : DenyAction::stop;
    g_keep_going = options.keep_going;
    {
        // Lo que el juego carga por su cuenta, a la vista; por debajo, la identidad del proceso.
        const std::vector<OwnExport> identity = process_identity_exports();
        load.own = console::libraries_exports(identity);
        load.own.insert(load.own.end(), identity.begin(), identity.end());
        console::set_library_answerer(console::runtime_answerer());
    }
    console::MemoryOptions memory_options;
    memory_options.model = options.series_x ? console::ConsoleModel::series_x : console::ConsoleModel::series_s;
    console::memory_reset(memory_options);
    console::system_reset(memory_options.model);
    for (OwnExport& own : console::system_exports()) {
        load.own.push_back(std::move(own));
    }
    for (OwnExport& own : console::memory_exports()) {
        load.own.push_back(std::move(own));
    }
    console::StorageOptions storage;
    storage.root = options.executable.parent_path();
    console::storage_reset(storage);
    for (OwnExport& own : console::storage_exports()) {
        load.own.push_back(std::move(own));
    }
    for (OwnExport& own : console::files_exports()) {
        load.own.push_back(std::move(own));
    }
    for (OwnExport& own : console::audio_exports()) {
        load.own.push_back(std::move(own));
    }
    if (!options.keys.empty() && !console::input_script(options.keys)) {
        std::fprintf(stderr, "lowtide: guion de teclas que no se entiende: %s\n", options.keys.c_str());
        return exit_failed;
    }
    for (OwnExport& own : console::input_exports()) {
        load.own.push_back(std::move(own));
    }
    for (OwnExport& own : console::network_exports()) {
        load.own.push_back(std::move(own));
    }
    for (OwnExport& own : graphics::graphics_exports()) {
        load.own.push_back(std::move(own));
    }
    graphics::set_stop_handler(&on_graphics_stop, nullptr);
    graphics::set_card_allocator(&console::memory_allocate, &console::memory_release);
    for (ImportRule& rule : console::network_rules()) {
        load.policy.add(std::move(rule));
    }
    for (ImportRule& rule : console::audio_rules()) {
        load.policy.add(std::move(rule));
    }
    load.own.push_back(OwnExport{"*", "ExitProcess", reinterpret_cast<void*>(&own_ExitProcess)});
    load.own.push_back(OwnExport{"*", "exit", reinterpret_cast<void*>(&own_exit)});

    console::set_library_overrides(load.own);
    std::string error;
    std::unique_ptr<LoadedTitle> title = LoadedTitle::load(load, error);
    if (title == nullptr) {
        std::fprintf(stderr, "lowtide: %s\n", error.c_str());
        return exit_failed;
    }
    const LoadedModule& module = title->title();
    const titledb::Symbolizer symbolizer(title->db(), &title->names());
    g_title = title.get();
    g_symbolizer = &symbolizer;

    std::size_t denied = 0;
    for (const auto& gate : title->gateways().gates()) {
        denied += gate->mode() == GateMode::deny ? 1 : 0;
        gate->set_mode(GateMode::count); // sin destino se queda denegando
    }
    std::printf("Lowtide VI " LOWTIDE_VERSION "\n");
    std::printf("cargado: %zu módulos, %zu pasarelas (%zu sin nadie detrás), %zu instrucciones reescritas\n",
        title->modules().size(), title->gateways().gates().size(), denied, module.pass.nops + module.pass.detours);
    if (module.pass.left != 0) {
        std::printf("aviso: %zu instrucciones de consola siguen sin reescribir\n", module.pass.left);
    }

    title->gateways().set_denied_handler(&on_denied, nullptr);
    // El juego se ve a sí mismo en su unidad de consola.
    console::FilesOptions files;
    set_process_identity(module.base,
        fs::path(std::wstring(1, files.title_drive) + L":\\") / options.executable.filename());
    console::memory_attach(module.base);
    // La carpeta del juego, de solo lectura; lo que escriba va a la carpeta local.
    files.title_root = options.executable.parent_path();
    files.write_root = title->folder() / "escrito";
    // El almacenamiento local persistente del juego, dentro de lo que escribe.
    files.storage_root = files.write_root / "almacenamiento";
    console::files_reset(files);
    console::RuntimeOptions runtime_options;
    runtime_options.title_folder = options.executable.parent_path();
    runtime_options.storage_folder = files.storage_root;
    runtime_options.storage_drive = files.storage_drive;
    runtime_options.saves_folder = files.write_root / "guardados";
    runtime_options.series_x = options.series_x;
    console::runtime_reset(runtime_options);
    // Las tablas de las texturas empaquetadas: no están en el repositorio, sino en la
    // carpeta local del juego (ver bcpack.h).
    if (console::storage_use_bcpack_tables(title->folder() / "bcpack-tables.bin")) {
        std::printf("texturas empaquetadas (BCPack): tablas cargadas\n");
    } else {
        std::string why;
        console::storage_bcpack_ready(why);
        std::printf("aviso: las texturas empaquetadas (BCPack) van a fallar: %s\n", why.c_str());
    }
    if (!install_title_tls(module, tls_reserve(), error)) {
        std::fprintf(stderr, "lowtide: %s\n", error.c_str());
        return exit_failed;
    }
    set_title_command_line(options.executable);
    SetUnhandledExceptionFilter(&on_unhandled);
    for (const auto& loaded : title->modules()) {
        for (const std::uint32_t callback : loaded->tls_callbacks) {
            g_tls_targets.push_back(TlsTarget{reinterpret_cast<PIMAGE_TLS_CALLBACK>(loaded->base + callback), loaded->base});
        }
    }
    if (options.draw) {
        // La tarjeta lee los búferes del juego en su sitio: la capa de consola le dice
        // en qué lote de páginas cae cada dirección.
        graphics::set_memory_locator([](std::uint64_t address, graphics::GameMemoryPlace& out) {
            console::MemoryPlace place;
            if (!console::memory_locate(address, place)) {
                return false;
            }
            out.lot = place.lot;
            out.section = place.section;
            out.lot_bytes = place.lot_bytes;
            out.offset = place.offset;
            out.run = place.run;
            out.openable = place.openable;
            return true;
        });
        // Y pone de verdad las páginas que el juego manda al rango de la tarjeta.
        graphics::set_page_mapper(&console::memory_alias);
        if (!graphics::start_host(graphics::HostOptions{}, error)) {
            std::fprintf(stderr, "lowtide: tarjeta: %s\n", error.c_str());
            return exit_failed;
        }
        std::printf("tarjeta: lo que el juego borra y presenta va a su ventana, y sus dibujos también\n");
    }
    if (std::string why; graphics::use_shader_cache(title->folder() / "shaders.tsv", why)) {
        std::printf("sombreadores: se buscan ya traducidos en la caché que describe shaders.tsv\n");
    } else {
        std::printf("sombreadores: sin caché de traducciones (%s)\n", why.c_str());
    }
    if (options.port != 0) {
        port::Options port_options;
        port_options.mode = options.port == 2 ? port::Mode::replace : port::Mode::verify;
        port_options.layout = title->folder() / "port.tsv";
        if (!port::install(*title, port_options, error)) {
            std::fprintf(stderr, "lowtide: port: %s\n", error.c_str());
            return exit_failed;
        }
        std::printf("port: %s\n", options.port == 2 ? "funciones del motor sustituidas"
                                                     : "comprobando nuestras funciones al lado de las del motor");
    }
    if (!title->seal(error)) {
        std::fprintf(stderr, "lowtide: %s\n", error.c_str());
        return exit_failed;
    }

    // El juego arranca en una carpeta de trabajo propia, dentro de la carpeta local:
    // lo que escriba con rutas relativas no cae sobre sus ficheros originales.
    const fs::path work = title->folder() / "run";
    std::error_code code;
    fs::create_directories(work, code);
    SetCurrentDirectoryW(work.c_str());

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module.base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(module.base + dos->e_lfanew);
    const SIZE_T stack = static_cast<SIZE_T>(nt->OptionalHeader.SizeOfStackReserve);
    std::printf("arranca en %s, con %u s de margen\n\n", symbolizer.describe(module.entry_rva).c_str(), options.seconds);
    std::fflush(stdout);

    const HANDLE thread = CreateThread(nullptr, stack, &title_main, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (thread == nullptr) {
        std::fprintf(stderr, "lowtide: no se puede crear el hilo del juego\n");
        return exit_failed;
    }
    if (WaitForSingleObject(thread, options.seconds * 1000) == WAIT_TIMEOUT) {
        const std::lock_guard<std::mutex> lock(g_report_mutex);
        SuspendThread(thread);
        CONTEXT context{};
        context.ContextFlags = CONTEXT_FULL;
        GetThreadContext(thread, &context);
        std::printf("\nTIEMPO: el juego sigue en marcha tras %u s. Su hilo principal está en:\n", options.seconds);
        print_stack(context, 24);
        print_other_threads(GetThreadId(thread));
        print_calls();
        TerminateProcess(GetCurrentProcess(), exit_timeout);
    }
    DWORD result = 0;
    GetExitCodeThread(thread, &result);
    CloseHandle(thread);
    std::printf("\nFIN: el punto de entrada del juego ha vuelto con %lu\n", result);
    print_calls();
    // El juego puede haber dejado hilos en marcha: no se desmonta nada, se termina.
    TerminateProcess(GetCurrentProcess(), result);
    return static_cast<int>(result);
}

} // namespace lt::host
