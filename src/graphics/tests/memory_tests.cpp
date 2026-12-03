// The game's memory as the card reads and writes it, checked byte for byte (CardMemory).
//
// A lot is made the way the game makes one (XMemVirtualAlloc, through the console
// layer), filled with a fixed pattern and handed to CardMemory, connected to the console
// layer as run.cpp connects it. A compute pass on the card copies the bytes CardMemory
// gives it into a buffer of ours, which is read back and compared in full with the
// game's memory. This runs on the software adapter and on the first real card, if any.
//
// Always required: the card sees exactly the game's bytes. Whether a range was read in
// place or through a copy is printed and not required: some drivers do not open lots
// (CardMemory then copies), and this test does not count the in-place path as checked
// when it did not take it.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include <windows.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "check.h"
#include "host/memory.h"
#include "lt/console/memory.h"

using Microsoft::WRL::ComPtr;
namespace host = lt::graphics::host;
namespace console = lt::console;

namespace {

constexpr std::size_t lot_bytes = std::size_t{4} << 20;
constexpr std::size_t k64 = std::size_t{64} << 10;

using VirtualAllocFn = void*(WINAPI*)(void*, std::size_t, std::uint32_t, std::uint64_t, std::uint32_t);

template <typename Function>
Function find(const char* symbol)
{
    for (const lt::loader::OwnExport& own : console::memory_exports()) {
        if (own.symbol == symbol) {
            return reinterpret_cast<Function>(own.function);
        }
    }
    return nullptr;
}

// As in run.cpp: the console layer says which lot each address falls in.
bool locate(std::uint64_t address, host::Located& out)
{
    console::MemoryPlace place;
    if (!console::memory_locate(address, place)) {
        return false;
    }
    out.lot = place.lot;
    out.base = place.base;
    out.lot_bytes = place.lot_bytes;
    out.offset = place.offset;
    out.run = place.run;
    out.openable = place.openable;
    return true;
}

// A pattern that does not repeat within a lot: xorshift32, word by word.
void fill(std::uint8_t* bytes, std::size_t size, std::uint32_t seed)
{
    std::uint32_t x = seed;
    for (std::size_t i = 0; i + 4 <= size; i += 4) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        std::memcpy(bytes + i, &x, 4);
    }
}

// Copies `words` words from t0 (by address, from CardMemory) to u0.
constexpr char copy_shader[] = R"(
ByteAddressBuffer source : register(t0);
RWByteAddressBuffer target : register(u0);
cbuffer Count : register(b0) { uint words; };
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x < words) {
        target.Store(id.x * 4, source.Load(id.x * 4));
    }
}
)";

// What Direct3D needs to copy with a compute pass and read the result back.
struct Rig {
    std::string name;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    std::uint64_t fenced = 0;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12Resource> target;   // where the compute pass writes
    ComPtr<ID3D12Resource> readback; // where it is read back
    ComPtr<ID3D12Resource> upload;   // our bytes, which the card writes into the lot
    std::uint8_t* upload_mapped = nullptr;

    ~Rig()
    {
        if (event != nullptr) {
            CloseHandle(event);
        }
    }
};

D3D12_RESOURCE_DESC buffer_desc(std::uint64_t width, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = width;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return desc;
}

bool make_rig(IDXGIAdapter1* adapter, Rig& rig, std::string& why)
{
    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&rig.device)))) {
        why = "the device cannot be created";
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC queue{};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(rig.device->CreateCommandQueue(&queue, IID_PPV_ARGS(&rig.queue))) ||
        FAILED(rig.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&rig.allocator))) ||
        FAILED(rig.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, rig.allocator.Get(), nullptr,
            IID_PPV_ARGS(&rig.list))) ||
        FAILED(rig.list->Close()) ||
        FAILED(rig.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&rig.fence)))) {
        why = "the queue, list or fence cannot be created";
        return false;
    }
    rig.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[0].Descriptor.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].Descriptor.ShaderRegister = 0;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[2].Constants.ShaderRegister = 0;
    params[2].Constants.Num32BitValues = 1;
    D3D12_ROOT_SIGNATURE_DESC root{};
    root.NumParameters = 3;
    root.pParameters = params;
    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> errors;
    if (FAILED(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors)) ||
        FAILED(rig.device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
            IID_PPV_ARGS(&rig.root)))) {
        why = "the root signature cannot be created";
        return false;
    }
    ComPtr<ID3DBlob> code;
    if (FAILED(D3DCompile(copy_shader, sizeof(copy_shader) - 1, "copy", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code,
            &errors))) {
        why = "the copy shader does not compile";
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = rig.root.Get();
    pipeline.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (FAILED(rig.device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&rig.pipeline)))) {
        why = "the compute pipeline cannot be created";
        return false;
    }

    D3D12_HEAP_PROPERTIES card{};
    card.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES back{};
    back.Type = D3D12_HEAP_TYPE_READBACK;
    const D3D12_RESOURCE_DESC target = buffer_desc(lot_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const D3D12_RESOURCE_DESC readback = buffer_desc(lot_bytes, D3D12_RESOURCE_FLAG_NONE);
    if (FAILED(rig.device->CreateCommittedResource(&card, D3D12_HEAP_FLAG_NONE, &target,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&rig.target))) ||
        FAILED(rig.device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &readback,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rig.readback)))) {
        why = "the result buffers cannot be created";
        return false;
    }
    D3D12_HEAP_PROPERTIES up{};
    up.Type = D3D12_HEAP_TYPE_UPLOAD;
    void* mapped = nullptr;
    if (FAILED(rig.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &readback,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&rig.upload))) ||
        FAILED(rig.upload->Map(0, nullptr, &mapped))) {
        why = "the upload buffer cannot be created";
        return false;
    }
    rig.upload_mapped = static_cast<std::uint8_t*>(mapped);
    return true;
}

// Submits the recorded list and waits for the card to finish it. False if anything
// fails or the card is lost.
bool submit_and_wait(Rig& rig)
{
    if (FAILED(rig.list->Close())) {
        return false;
    }
    ID3D12CommandList* lists[] = {rig.list.Get()};
    rig.queue->ExecuteCommandLists(1, lists);
    ++rig.fenced;
    if (FAILED(rig.queue->Signal(rig.fence.Get(), rig.fenced)) ||
        FAILED(rig.fence->SetEventOnCompletion(rig.fenced, rig.event))) {
        return false;
    }
    WaitForSingleObject(rig.event, INFINITE);
    return SUCCEEDED(rig.device->GetDeviceRemovedReason());
}

// The card copies `size` bytes from `source` to `target` (two card addresses; `target`
// in the writable state) and nothing else: what it wrote is checked from the CPU.
bool gpu_write(Rig& rig, D3D12_GPU_VIRTUAL_ADDRESS source, D3D12_GPU_VIRTUAL_ADDRESS target, std::size_t size)
{
    const std::uint32_t words = static_cast<std::uint32_t>(size / 4);
    if (FAILED(rig.allocator->Reset()) || FAILED(rig.list->Reset(rig.allocator.Get(), rig.pipeline.Get()))) {
        return false;
    }
    rig.list->SetComputeRootSignature(rig.root.Get());
    rig.list->SetComputeRootShaderResourceView(0, source);
    rig.list->SetComputeRootUnorderedAccessView(1, target);
    rig.list->SetComputeRoot32BitConstant(2, words, 0);
    rig.list->Dispatch((words + 63) / 64, 1, 1);
    return submit_and_wait(rig);
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES from,
    D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = from;
    barrier.Transition.StateAfter = to;
    list->ResourceBarrier(1, &barrier);
}

// The card copies `size` bytes from `source` (a card address) and leaves them in `out`.
// False if anything in Direct3D fails.
bool gpu_copy(Rig& rig, D3D12_GPU_VIRTUAL_ADDRESS source, std::size_t size, std::vector<std::uint8_t>& out)
{
    const std::uint32_t words = static_cast<std::uint32_t>(size / 4);
    if (FAILED(rig.allocator->Reset()) || FAILED(rig.list->Reset(rig.allocator.Get(), rig.pipeline.Get()))) {
        return false;
    }
    ID3D12GraphicsCommandList* list = rig.list.Get();
    list->SetComputeRootSignature(rig.root.Get());
    list->SetComputeRootShaderResourceView(0, source);
    list->SetComputeRootUnorderedAccessView(1, rig.target->GetGPUVirtualAddress());
    list->SetComputeRoot32BitConstant(2, words, 0);
    list->Dispatch((words + 63) / 64, 1, 1);
    transition(list, rig.target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(rig.readback.Get(), 0, rig.target.Get(), 0, size);
    transition(list, rig.target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (FAILED(list->Close())) {
        return false;
    }
    ID3D12CommandList* lists[] = {list};
    rig.queue->ExecuteCommandLists(1, lists);
    ++rig.fenced;
    if (FAILED(rig.queue->Signal(rig.fence.Get(), rig.fenced)) ||
        FAILED(rig.fence->SetEventOnCompletion(rig.fenced, rig.event))) {
        return false;
    }
    WaitForSingleObject(rig.event, INFINITE);
    if (FAILED(rig.device->GetDeviceRemovedReason())) {
        return false;
    }
    void* mapped = nullptr;
    const D3D12_RANGE read{0, size};
    if (FAILED(rig.readback->Map(0, &read, &mapped))) {
        return false;
    }
    out.assign(static_cast<const std::uint8_t*>(mapped), static_cast<const std::uint8_t*>(mapped) + size);
    const D3D12_RANGE written{0, 0};
    rig.readback->Unmap(0, &written);
    return true;
}

struct Range {
    std::size_t offset;
    std::size_t size;
};

// T1: a game lot, read by the card through CardMemory, range by range.
void test_lot_read_byte_for_byte(Rig& rig)
{
    console::memory_reset();
    const auto allocate = find<VirtualAllocFn>("XMemVirtualAlloc");
    LT_CHECK(allocate != nullptr);
    if (allocate == nullptr) {
        return;
    }
    auto* lot = static_cast<std::uint8_t*>(allocate(nullptr, lot_bytes, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
    LT_CHECK(lot != nullptr);
    if (lot == nullptr) {
        return;
    }
    const std::uint64_t base = reinterpret_cast<std::uint64_t>(lot);
    console::MemoryPlace where;
    LT_CHECK(console::memory_locate(base, where) && where.openable); // a lot, like the game's
    fill(lot, lot_bytes, 0x9E3779B9u);

    host::set_locator(&locate);
    host::CardMemory memory;
    memory.start(rig.device.Get());

    const Range ranges[] = {
        {0, 4096},                  // the start
        {4, 4092},                  // one word further
        {256, k64},                 // at 256, a whole 64 KiB page
        {k64 - 4, 8},               // across two 64 KiB pages
        {k64 - 16, 64},             // the same, longer
        {3 * k64 + 12, 200000},     // several pages, starting inside one
        {lot_bytes - 4096, 4096},   // up to the lot's last byte
        {0, lot_bytes},             // the whole lot
    };
    std::size_t in_place = 0;
    std::size_t copied = 0;
    std::uint64_t compared = 0;
    for (const Range& range : ranges) {
        host::Place place;
        const bool readable = memory.view(base + range.offset, range.size, place);
        LT_CHECK(readable);
        if (!readable) {
            continue;
        }
        (place.in_place ? in_place : copied) += 1;
        std::vector<std::uint8_t> seen;
        const bool ran = gpu_copy(rig, place.address, range.size, seen);
        LT_CHECK(ran);
        if (!ran) {
            break;
        }
        memory.finished();
        const bool same = seen.size() == range.size && std::memcmp(seen.data(), lot + range.offset, range.size) == 0;
        LT_CHECK(same);
        if (!same) {
            std::size_t at = 0;
            while (at < range.size && seen[at] == lot[range.offset + at]) {
                ++at;
            }
            std::printf("  %s: range %zu+%zu differs at byte %zu (%s)\n", rig.name.c_str(), range.offset, range.size, at,
                place.in_place ? "in place" : "copied");
        }
        compared += range.size;
    }
    std::printf("  %s: T1 %zu ranges compared byte for byte (%llu bytes): %zu in place, %zu copied\n", rig.name.c_str(),
        std::size(ranges), static_cast<unsigned long long>(compared), in_place, copied);
    if (in_place == 0) {
        std::printf("  %s: the lot did not open in place; only the copy path was checked\n", rig.name.c_str());
    }
    for (const std::string& line : memory.summary()) {
        std::printf("  %s: %s\n", rig.name.c_str(), line.c_str());
    }
    memory.stop();
    host::set_locator(nullptr);
}

// A new lot of `lot_bytes`, made the way the game makes one. Null if it could not be.
std::uint8_t* make_lot()
{
    console::memory_reset();
    const auto allocate = find<VirtualAllocFn>("XMemVirtualAlloc");
    LT_CHECK(allocate != nullptr);
    if (allocate == nullptr) {
        return nullptr;
    }
    auto* lot = static_cast<std::uint8_t*>(allocate(nullptr, lot_bytes, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
    LT_CHECK(lot != nullptr);
    if (lot != nullptr) {
        console::MemoryPlace where;
        LT_CHECK(console::memory_locate(reinterpret_cast<std::uint64_t>(lot), where) && where.openable);
    }
    return lot;
}

// The first byte at which they differ; `size` if none.
std::size_t first_difference(const std::uint8_t* a, const std::uint8_t* b, std::size_t size)
{
    if (std::memcmp(a, b, size) == 0) {
        return size;
    }
    std::size_t at = 0;
    while (at < size && a[at] == b[at]) {
        ++at;
    }
    return at;
}

// T2: what the CPU writes between two card reads is seen by the second, byte for byte.
// That cannot be taken for granted where the card uses the PC's memory without the CPU
// caches kept in step: after one read the whole lot is rewritten once, then single
// words all over it are changed, and each time the card reads the whole lot again.
void test_cpu_writes_between_reads(Rig& rig)
{
    std::uint8_t* lot = make_lot();
    if (lot == nullptr) {
        return;
    }
    const std::uint64_t base = reinterpret_cast<std::uint64_t>(lot);
    fill(lot, lot_bytes, 1234567u);
    host::set_locator(&locate);
    host::CardMemory memory;
    memory.start(rig.device.Get());
    std::uint32_t x = 2463534242u;
    std::size_t rounds = 0;
    std::size_t in_place = 0;
    bool all_same = true;
    for (int round = 0; round < 17; ++round) {
        if (round == 1) {
            fill(lot, lot_bytes, 7777777u);
        } else if (round > 1) {
            for (int word = 0; word < 64; ++word) {
                x ^= x << 13;
                x ^= x >> 17;
                x ^= x << 5;
                std::memcpy(lot + (x % (lot_bytes / 4)) * 4, &x, 4);
            }
        }
        host::Place place;
        const bool readable = memory.view(base, lot_bytes, place);
        LT_CHECK(readable);
        if (!readable) {
            break;
        }
        in_place += place.in_place ? 1 : 0;
        std::vector<std::uint8_t> seen;
        const bool ran = gpu_copy(rig, place.address, lot_bytes, seen);
        LT_CHECK(ran);
        if (!ran) {
            break;
        }
        memory.finished();
        ++rounds;
        const std::size_t at = first_difference(seen.data(), lot, lot_bytes);
        LT_CHECK_EQ(at, lot_bytes);
        if (at != lot_bytes) {
            all_same = false;
            std::printf("  %s: T2 round %d: byte %zu differs (card %02x, game %02x)\n", rig.name.c_str(), round, at,
                seen[at], lot[at]);
        }
    }
    std::printf("  %s: T2 %zu reads of the whole lot, with CPU writes between them: %s (%zu in place)\n",
        rig.name.c_str(), rounds, all_same ? "all equal byte for byte" : "DIFFERENCES FOUND", in_place);
    memory.stop();
    host::set_locator(nullptr);
}

// T3: what the card writes into the lot, in place, the CPU sees byte for byte as soon as
// the card finishes, and no byte around it changes: after each write the whole lot is
// compared with what it should hold.
void test_gpu_writes_in_place(Rig& rig)
{
    std::uint8_t* lot = make_lot();
    if (lot == nullptr) {
        return;
    }
    const std::uint64_t base = reinterpret_cast<std::uint64_t>(lot);
    fill(lot, lot_bytes, 31337u);
    std::vector<std::uint8_t> expected(lot, lot + lot_bytes);
    host::set_locator(&locate);
    host::CardMemory memory;
    memory.start(rig.device.Get());
    const Range ranges[] = {
        {12, 256},                // near the start, aligned to nothing
        {k64 - 8, 4096},          // across two 64 KiB pages
        {5 * k64 + 4, 3 * k64},   // several pages
        {lot_bytes - 4096, 4096}, // up to the lot's last byte
    };
    std::size_t written = 0;
    std::size_t refused = 0;
    bool all_same = true;
    std::uint32_t seed = 1000u;
    for (const Range& range : ranges) {
        host::Place place;
        if (!memory.view(base + range.offset, range.size, place, true) || !place.in_place) {
            std::printf("  %s: T3 range %zu+%zu cannot be written in place: not checked\n", rig.name.c_str(),
                range.offset, range.size);
            ++refused;
            continue;
        }
        fill(rig.upload_mapped, range.size, ++seed);
        const bool ran = gpu_write(rig, rig.upload->GetGPUVirtualAddress(), place.address, range.size);
        LT_CHECK(ran);
        if (!ran) {
            break;
        }
        memory.finished();
        ++written;
        std::memcpy(expected.data() + range.offset, rig.upload_mapped, range.size);
        const std::size_t at = first_difference(lot, expected.data(), lot_bytes);
        LT_CHECK_EQ(at, lot_bytes);
        if (at != lot_bytes) {
            all_same = false;
            const bool inside = at >= range.offset && at < range.offset + range.size;
            std::printf("  %s: T3 after writing %zu+%zu, byte %zu differs (%s; game %02x, expected %02x)\n",
                rig.name.c_str(), range.offset, range.size, at, inside ? "inside the range" : "OUTSIDE the range",
                lot[at], expected[at]);
            expected.assign(lot, lot + lot_bytes); // carry on from what is there
        }
    }
    std::printf("  %s: T3 %zu card writes into the lot seen by the CPU: %s; %zu could not be done in place\n",
        rig.name.c_str(), written, all_same ? "all exact, nothing around them changed" : "DIFFERENCES FOUND", refused);
    memory.stop();
    host::set_locator(nullptr);
}

void run_on(IDXGIAdapter1* adapter)
{
    DXGI_ADAPTER_DESC1 desc{};
    adapter->GetDesc1(&desc);
    Rig rig;
    char name[128] = {};
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
    rig.name = name;
    std::string why;
    if (!make_rig(adapter, rig, why)) {
        std::printf("lt_graphics_memory: %s SKIPPED (%s)\n", rig.name.c_str(), why.c_str());
        return;
    }
    std::printf("lt_graphics_memory: %s\n", rig.name.c_str());
    test_lot_read_byte_for_byte(rig);
    test_cpu_writes_between_reads(rig);
    test_gpu_writes_in_place(rig);
}

} // namespace

int main()
{
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
        std::printf("lt_graphics_memory: SKIPPED (no DXGI)\n");
        return 0;
    }
    ComPtr<IDXGIAdapter1> warp;
    if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) {
        run_on(warp.Get());
    } else {
        std::printf("lt_graphics_memory: no software adapter\n");
    }
    ComPtr<IDXGIAdapter1> candidate;
    for (UINT index = 0; factory->EnumAdapters1(index, &candidate) != DXGI_ERROR_NOT_FOUND; ++index) {
        DXGI_ADAPTER_DESC1 desc{};
        candidate->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
            SUCCEEDED(D3D12CreateDevice(candidate.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr))) {
            run_on(candidate.Get());
            break;
        }
        candidate.Reset();
    }
    return lt_test::finish("lt_graphics_memory");
}
