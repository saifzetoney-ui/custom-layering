#include "core/dstorage.h"

#include "core/com.h"
#include "core/paths.h"
#include "core/text.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>

namespace xc::dstorage {

namespace {

constexpr const char* kLibrary = "XCRDAPI.dll";
constexpr std::size_t kFactorySlots = 16;
constexpr std::size_t kFileSlots = 8;
constexpr std::size_t kStatusSlots = 8;
constexpr std::size_t kQueueSlots = 16;
constexpr std::size_t kLoggedOpens = 3;  // paths printed per run; the rest are only counted
constexpr std::uint64_t kMemorySource = 0x40'0000;

// ---- Factory ------------------------------------------------------------------

struct Factory {
    std::atomic<std::uint32_t> staging{0};
};

// ---- Files --------------------------------------------------------------------

struct File {
    std::atomic<HANDLE> handle{INVALID_HANDLE_VALUE};
    explicit File(HANDLE h) : handle(h) {}
    File(File&& other) noexcept : handle(other.handle.exchange(INVALID_HANDLE_VALUE)) {}
    ~File() {
        const HANDLE h = handle.exchange(INVALID_HANDLE_VALUE);
        if (h != INVALID_HANDLE_VALUE) XC_REAL("kernel32.dll", "CloseHandle", decltype(&CloseHandle))(h);
    }
};

const std::uintptr_t* file_vtable() {
    static const std::uintptr_t* table = com::vtable<File>("IDStorageFileX", kFileSlots, {});
    return table;
}

// Slot 4: opens the file for shared reading.
std::int32_t __stdcall open_file(void*, const wchar_t* path, const void*, void** out) {
    static std::atomic<std::size_t> opened{0};
    if (!path || !out) return com::kPointer;
    *out = nullptr;
    std::optional<std::wstring> storage;
    path = paths::translate_ptr(path, storage);
    const HANDLE handle = XC_REAL("kernel32.dll", "CreateFileW", decltype(&CreateFileW))(
        path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return com::from_win32(XC_REAL("kernel32.dll", "GetLastError", decltype(&GetLastError))());
    if (opened.fetch_add(1) < kLoggedOpens) eprintln("DirectStorage: opened {}", narrow(path));
    *out = com::Object<File>::create(file_vtable(), handle);
    return com::kOk;
}

// ---- Status arrays --------------------------------------------------------------

struct StatusArray {
    std::unique_ptr<std::atomic<std::uint8_t>[]> entries;
    std::uint32_t capacity;
};

// Slot 3 (+0x18), bool IsComplete(UINT32 index) (site 0x1400e8981).
std::uint8_t __stdcall status_is_complete(void* self, std::uint32_t index) {
    if (!self) return 0;
    const auto& array = com::Object<StatusArray>::get(self).value;
    if (index >= array.capacity) return 1;
    return array.entries[index].load(std::memory_order_acquire) != 0;
}

const std::uintptr_t* status_vtable() {
    static const std::uintptr_t* table =
        com::vtable<StatusArray>("IDStorageStatusArrayX", kStatusSlots, {{3, com::fn(&status_is_complete)}});
    return table;
}

// Slot 5.
std::int32_t __stdcall create_status_array(void*, std::uint32_t capacity, const char*, const void*, void** out) {
    if (!out) return com::kPointer;
    auto entries = std::make_unique<std::atomic<std::uint8_t>[]>(capacity);
    for (std::uint32_t i = 0; i < capacity; ++i) entries[i].store(1);
    *out = com::Object<StatusArray>::create(status_vtable(), std::move(entries), capacity);
    return com::kOk;
}

void set_status(void* array, std::uint32_t index, std::uint8_t value) {
    auto& status = com::Object<StatusArray>::get(array).value;
    if (index < status.capacity) status.entries[index].store(value, std::memory_order_release);
}

// ---- Queues ----------------------------------------------------------------------

// Bytes of the queue description GTA VI fills: +0x00 u64, +0x08 u16 capacity,
// +0x0a i8 priority, +0x10 name, +0x18 u64 (1) (site 0x1428c95ad).
constexpr std::size_t kQueueDescSize = 0x20;

struct PendingRequest {
    std::uint64_t options;
    std::uintptr_t dest;
    std::uint32_t uncompressed_size;
    std::uintptr_t source;
    std::uint64_t source_offset;
    std::uint32_t source_size;
};

struct PendingStatus {
    void* array;
    std::uint32_t index;
};

struct Queue {
    std::array<std::uint8_t, kQueueDescSize> desc;  // capacity/priority not enforced yet
    std::mutex lock;
    std::vector<PendingRequest> pending;
    std::vector<PendingStatus> statuses;
};

bool is_file_source(const PendingRequest& request) {
    return (request.options & kMemorySource) == 0 && request.source != 0;
}

// Slot 3 (+0x18), EnqueueRequest(const DSTORAGE_REQUEST*) (sites 0x1428c9a0b,
// 0x144ffd76f, 0x144ffd825). The request is 0x48 bytes (sites 0x1428c998e,
// 0x144ffd67e).
void __stdcall enqueue_request(void* self, const std::uint8_t* request) {
    if (!self || !request) return;
    PendingRequest pending{read64(request), static_cast<std::uintptr_t>(read64(request + 0x08)), read32(request + 0x18),
                           static_cast<std::uintptr_t>(read64(request + 0x20)), read64(request + 0x28),
                           read32(request + 0x30)};
    // A file source must outlive submission.
    if (is_file_source(pending)) com::add_ref<File>(reinterpret_cast<void*>(pending.source));
    auto& queue = com::Object<Queue>::get(self).value;
    std::lock_guard guard(queue.lock);
    queue.pending.push_back(pending);
}

// Slot 4 (+0x20), EnqueueStatus(IDStorageStatusArrayX*, UINT32 index) (site 0x1400e8940).
void __stdcall enqueue_status(void* self, void* array, std::uint32_t index) {
    if (!self || !array) return;
    set_status(array, index, 0);
    com::add_ref<StatusArray>(array);
    auto& queue = com::Object<Queue>::get(self).value;
    std::lock_guard guard(queue.lock);
    queue.statuses.push_back({array, index});
}

bool read_file_at(HANDLE handle, std::uint64_t offset, std::uint8_t* dst, std::size_t len) {
    const auto read_file = XC_REAL("kernel32.dll", "ReadFile", decltype(&ReadFile));
    std::size_t done = 0;
    while (done < len) {
        OVERLAPPED overlapped{};
        overlapped.Offset = static_cast<DWORD>(offset);
        overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32);
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(len - done, 0xffffffffu));
        DWORD got = 0;
        if (!read_file(handle, dst + done, chunk, &got, &overlapped)) {
            eprintln("DirectStorage: ReadFile failed at {:#x}: win32 {}", offset, GetLastError());
            return false;
        }
        if (got == 0) {
            eprintln("DirectStorage: unexpected EOF at {:#x}", offset);
            return false;
        }
        done += got;
        offset += got;
    }
    return true;
}

void execute_request(const PendingRequest& request) {
    if (request.options & ~0x40'00ffull) {
        eprintln("DirectStorage: unsupported request options {:#x} (dst={:#x} out={:#x} in={:#x})", request.options,
                 request.dest, request.uncompressed_size, request.source_size);
        return;
    }
    if (request.dest == 0 || request.source == 0) return;
    const auto compression = static_cast<std::uint8_t>(request.options & 0xff);
    auto* dst = reinterpret_cast<std::uint8_t*>(request.dest);
    std::vector<std::uint8_t> scratch;
    std::span<const std::uint8_t> source;
    if (request.options & kMemorySource) {
        source = {reinterpret_cast<const std::uint8_t*>(request.source), request.source_size};
    } else {
        const HANDLE handle = com::Object<File>::get(reinterpret_cast<void*>(request.source)).value.handle.load();
        if (compression == 0) {
            read_file_at(handle, request.source_offset, dst, std::min(request.source_size, request.uncompressed_size));
            return;
        }
        scratch.resize(request.source_size);
        if (!read_file_at(handle, request.source_offset, scratch.data(), scratch.size())) return;
        source = scratch;
    }
    const std::span<std::uint8_t> out(dst, request.uncompressed_size);
    switch (compression) {
        case 0: std::memcpy(out.data(), source.data(), std::min(source.size(), out.size())); break;
        case 1:
            if (const auto result = zlib_decompress(source, out); result.error)
                eprintln("DirectStorage: zlib decompress failed (in={}, out={}): {}", source.size(), out.size(),
                         result.error);
            break;
        default: eprintln("DirectStorage: unsupported compression format {}", compression);
    }
}

// Slot 6 (+0x30), Submit() (site 0x1400e894d).
void __stdcall submit_queue(void* self) {
    if (!self) return;
    auto& queue = com::Object<Queue>::get(self).value;
    std::vector<PendingRequest> requests;
    std::vector<PendingStatus> statuses;
    {
        std::lock_guard guard(queue.lock);
        requests.swap(queue.pending);
        statuses.swap(queue.statuses);
    }
    for (const auto& request : requests) {
        execute_request(request);
        if (is_file_source(request)) com::release<File>(reinterpret_cast<void*>(request.source));
    }
    for (const auto& status : statuses) {
        set_status(status.array, status.index, 1);
        com::release<StatusArray>(status.array);
    }
}

// Slot 8 (+0x40), Close() (site 0x1428c9637).
void __stdcall close_queue(void* self) {
    if (!self) return;
    auto& queue = com::Object<Queue>::get(self).value;
    std::vector<PendingRequest> requests;
    std::vector<PendingStatus> statuses;
    {
        std::lock_guard guard(queue.lock);
        requests.swap(queue.pending);
        statuses.swap(queue.statuses);
    }
    for (const auto& request : requests)
        if (is_file_source(request)) com::release<File>(reinterpret_cast<void*>(request.source));
    for (const auto& status : statuses) com::release<StatusArray>(status.array);
}

const std::uintptr_t* queue_vtable() {
    static const std::uintptr_t* table = com::vtable<Queue>(
        "IDStorageQueueX", kQueueSlots,
        {{3, com::fn(&enqueue_request)}, {4, com::fn(&enqueue_status)}, {6, com::fn(&submit_queue)}, {8, com::fn(&close_queue)}});
    return table;
}

// Slot 10.
std::int32_t __stdcall create_queue(void*, const std::uint8_t* desc, const void*, void** out) {
    if (!desc || !out) return com::kPointer;
    std::array<std::uint8_t, kQueueDescSize> copy;
    std::memcpy(copy.data(), desc, copy.size());
    eprintln("DirectStorage: queue created (capacity {}, priority {})", read16(&copy[8]),
             static_cast<std::int8_t>(copy[10]));
    auto* object = new com::Object<Queue>{queue_vtable(), 1, std::nullopt, "object", {}};
    object->value.desc = copy;
    *out = object;
    return com::kOk;
}

// Slot 8: GTA VI sets 32 MiB. The host reads straight into the destination,
// so the size is only recorded.
std::int32_t __stdcall set_staging_buffer_size(void* self, std::uint32_t size) {
    com::Object<Factory>::get(self).value.staging.store(size, std::memory_order_relaxed);
    return com::kOk;
}

const std::uintptr_t* factory_vtable() {
    static const std::uintptr_t* table = com::vtable<Factory>(
        "IDStorageFactoryX", kFactorySlots,
        {{4, com::fn(&open_file)}, {5, com::fn(&create_status_array)}, {8, com::fn(&set_staging_buffer_size)},
         {10, com::fn(&create_queue)}});
    return table;
}

// ---- RFC 1950/1951 zlib inflate -------------------------------------------------

struct BitReader {
    std::span<const std::uint8_t> data;
    std::size_t pos = 0;
    std::uint64_t buffer = 0;
    std::uint8_t count = 0;

    const char* ensure(std::uint8_t n) {
        while (count < n) {
            if (pos >= data.size()) return "unexpected end of deflate stream";
            buffer |= std::uint64_t{data[pos++]} << count;
            count += 8;
        }
        return nullptr;
    }
    const char* bits(std::uint8_t n, std::uint32_t& value) {
        if (n == 0) {
            value = 0;
            return nullptr;
        }
        if (const char* error = ensure(n)) return error;
        value = static_cast<std::uint32_t>(buffer & ((1ull << n) - 1));
        buffer >>= n;
        count -= n;
        return nullptr;
    }
    const char* aligned_bytes(std::size_t n, std::span<const std::uint8_t>& out) {
        const std::uint8_t drop = count & 7;
        buffer >>= drop;
        count -= drop;
        pos -= count / 8;
        buffer = 0;
        count = 0;
        if (n > data.size() - pos) return "truncated stored block";
        out = data.subspan(pos, n);
        pos += n;
        return nullptr;
    }
};

struct HuffTable {
    std::array<std::uint16_t, 16> counts{};
    std::vector<std::uint16_t> symbols;

    static const char* from_lengths(std::span<const std::uint8_t> lengths, HuffTable& table) {
        table = {};
        for (std::uint8_t len : lengths) {
            if (len > 15) return "huffman code length > 15";
            if (len > 0) ++table.counts[len];
        }
        std::array<std::uint16_t, 16> offsets{};
        std::uint16_t total = 0;
        for (int b = 1; b <= 15; ++b) {
            offsets[b] = total;
            total = static_cast<std::uint16_t>(total + table.counts[b]);
        }
        table.symbols.assign(total, 0);
        for (std::size_t sym = 0; sym < lengths.size(); ++sym)
            if (lengths[sym]) table.symbols[offsets[lengths[sym]]++] = static_cast<std::uint16_t>(sym);
        return nullptr;
    }

    const char* decode(BitReader& reader, std::uint16_t& out) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; ++len) {
            std::uint32_t bit;
            if (const char* error = reader.bits(1, bit)) return error;
            code |= static_cast<int>(bit);
            const int count = counts[len];
            if (code - count < first) {
                out = symbols[static_cast<std::size_t>(index + (code - first))];
                return nullptr;
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return "invalid huffman symbol";
    }
};

void fixed_tables(HuffTable& literal, HuffTable& distance) {
    std::array<std::uint8_t, 288> lengths{};
    std::fill(lengths.begin(), lengths.begin() + 144, std::uint8_t{8});
    std::fill(lengths.begin() + 144, lengths.begin() + 256, std::uint8_t{9});
    std::fill(lengths.begin() + 256, lengths.begin() + 280, std::uint8_t{7});
    std::fill(lengths.begin() + 280, lengths.end(), std::uint8_t{8});
    std::array<std::uint8_t, 32> dist;
    dist.fill(5);
    HuffTable::from_lengths(lengths, literal);
    HuffTable::from_lengths(dist, distance);
}

const char* dynamic_tables(BitReader& reader, HuffTable& literal, HuffTable& distance) {
    static constexpr std::size_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    std::uint32_t hlit, hdist, hclen;
    if (const char* e = reader.bits(5, hlit)) return e;
    if (const char* e = reader.bits(5, hdist)) return e;
    if (const char* e = reader.bits(4, hclen)) return e;
    hlit += 257;
    hdist += 1;
    hclen += 4;
    std::array<std::uint8_t, 19> code_lengths{};
    for (std::uint32_t i = 0; i < hclen; ++i) {
        std::uint32_t v;
        if (const char* e = reader.bits(3, v)) return e;
        code_lengths[kOrder[i]] = static_cast<std::uint8_t>(v);
    }
    HuffTable lengths_table;
    if (const char* e = HuffTable::from_lengths(code_lengths, lengths_table)) return e;
    const std::size_t total = hlit + hdist;
    std::vector<std::uint8_t> lengths;
    lengths.reserve(total);
    while (lengths.size() < total) {
        std::uint16_t sym;
        if (const char* e = lengths_table.decode(reader, sym)) return e;
        std::uint32_t repeat;
        if (sym <= 15) {
            lengths.push_back(static_cast<std::uint8_t>(sym));
        } else if (sym == 16) {
            if (lengths.empty()) return "repeat with no previous code length";
            if (const char* e = reader.bits(2, repeat)) return e;
            lengths.insert(lengths.end(), repeat + 3, lengths.back());
        } else if (sym == 17) {
            if (const char* e = reader.bits(3, repeat)) return e;
            lengths.insert(lengths.end(), repeat + 3, std::uint8_t{0});
        } else if (sym == 18) {
            if (const char* e = reader.bits(7, repeat)) return e;
            lengths.insert(lengths.end(), repeat + 11, std::uint8_t{0});
        } else {
            return "bad code length symbol";
        }
    }
    if (lengths.size() != total) return "code length table overrun";
    if (const char* e = HuffTable::from_lengths(std::span(lengths).first(hlit), literal)) return e;
    return HuffTable::from_lengths(std::span(lengths).subspan(hlit), distance);
}

}  // namespace

Inflated zlib_decompress(std::span<const std::uint8_t> src, std::span<std::uint8_t> dst) {
    static constexpr std::uint16_t kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                                   31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr std::uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                   2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr std::uint16_t kDistBase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,
                                                    33,  49,  65,  97,  129, 193,  257,  385,  513,  769,
                                                    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr std::uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                                    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
#define XC_TRY(expr) \
    if (const char* xc_error = (expr)) return Inflated{0, xc_error}

    if (src.size() < 2) return Inflated{0, "zlib stream too short"};
    const std::uint8_t cmf = src[0], flg = src[1];
    if ((cmf & 0x0f) != 8 || ((cmf << 8) | flg) % 31 != 0) return Inflated{0, "bad zlib header"};
    std::size_t start = 2;
    if (flg & 0x20) {
        if (src.size() < 6) return Inflated{0, "truncated zlib dict id"};
        start = 6;
    }
    BitReader reader{src.subspan(start)};
    std::size_t out = 0;
    for (;;) {
        std::uint32_t final_block, type;
        XC_TRY(reader.bits(1, final_block));
        XC_TRY(reader.bits(2, type));
        if (type == 0) {
            std::span<const std::uint8_t> header, block;
            XC_TRY(reader.aligned_bytes(4, header));
            const std::uint16_t len = read16(header.data()), nlen = read16(header.data() + 2);
            if (len != static_cast<std::uint16_t>(~nlen)) return Inflated{0, "stored block length mismatch"};
            XC_TRY(reader.aligned_bytes(len, block));
            if (out + len > dst.size()) return Inflated{0, "inflate output overflow"};
            std::memcpy(dst.data() + out, block.data(), len);
            out += len;
        } else if (type == 1 || type == 2) {
            HuffTable literal, distance;
            if (type == 1) fixed_tables(literal, distance);
            else XC_TRY(dynamic_tables(reader, literal, distance));
            for (;;) {
                std::uint16_t sym;
                XC_TRY(literal.decode(reader, sym));
                if (sym < 256) {
                    if (out >= dst.size()) return Inflated{0, "inflate output overflow"};
                    dst[out++] = static_cast<std::uint8_t>(sym);
                } else if (sym == 256) {
                    break;
                } else {
                    const std::size_t li = sym - 257u;
                    if (li >= 29) return Inflated{0, "invalid length symbol"};
                    std::uint32_t extra;
                    XC_TRY(reader.bits(kLenExtra[li], extra));
                    const std::size_t length = kLenBase[li] + extra;
                    std::uint16_t di;
                    XC_TRY(distance.decode(reader, di));
                    if (di >= 30) return Inflated{0, "invalid distance symbol"};
                    XC_TRY(reader.bits(kDistExtra[di], extra));
                    const std::size_t back = kDistBase[di] + extra;
                    if (back == 0 || back > out) return Inflated{0, "invalid back-reference distance"};
                    if (out + length > dst.size()) return Inflated{0, "inflate output overflow"};
                    for (std::size_t i = 0; i < length; ++i, ++out) dst[out] = dst[out - back];
                }
            }
        } else {
            return Inflated{0, "reserved deflate block type"};
        }
        if (final_block) break;
    }
#undef XC_TRY
    return Inflated{out, nullptr};
}

// HRESULT DStorageGetFactory(REFIID, void**). One factory per process, as on
// the console; each call adds a reference.
std::int32_t __stdcall get_factory(const void*, void** out) {
    if (!out) return com::kPointer;
    static void* const factory = com::Object<Factory>::create(factory_vtable());
    com::add_ref<Factory>(factory);
    *out = factory;
    return com::kOk;
}

std::vector<HostImport> imports() { return {{kLibrary, "DStorageGetFactory", com::fn(&get_factory)}}; }

}  // namespace xc::dstorage
