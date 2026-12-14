#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <stdint.h>
#include <stdbool.h>
#include <windows.h>
#include <atomic>
#include <algorithm>
#include <cassert>
#include <memory>
#include <thread>
#include <mutex>
#include <condition_variable>

// TODO
// add asserts and report helpers in debug builds

template <typename>
constexpr bool dependent_false = false;

template<typename T>
struct PotentiallyAtomic
{
    static_assert(std::atomic_ref<T>::is_always_lock_free, "T must be lock-free");
    alignas(std::atomic_ref<T>::required_alignment) T value;

    static PotentiallyAtomic<T> create(T value)
    {
        return { .value = value };
    }

    std::atomic_ref<T> get_as_atomic()
    {
        return std::atomic_ref(value);
    }

    T swap_acquire(T new_value)
    {
        return get_as_atomic().exchange(new_value, std::memory_order_acquire);
    }

    T acquire()
    {
        return get_as_atomic().load(std::memory_order_acquire);
    }

    T load_relaxed()
    {
        return get_as_atomic().load(std::memory_order_relaxed);
    }

    T load_seq_cst()
    {
        return get_as_atomic().load(std::memory_order_seq_cst);
    }

    void store_seq_cst(T v)
    {
        get_as_atomic().store(v, std::memory_order_seq_cst);
    }

    T swap_seq_cst(T v)
    {
        return get_as_atomic().exchange(v, std::memory_order_seq_cst);
    }

    void release(T new_value)
    {
        return get_as_atomic().store(new_value, std::memory_order_release);
    }

    void store_relaxed(T new_value)
    {
        return get_as_atomic().store(new_value, std::memory_order_relaxed);
    }

    bool cas_weak_relaxed(T* expected_ref, T desired)
    {
        return get_as_atomic().compare_exchange_weak(*expected_ref, desired, std::memory_order_relaxed);
    }

    bool cas_strong(T* expected_ref, T desired)
    {
        return get_as_atomic().compare_exchange_strong(*expected_ref, desired, std::memory_order_acq_rel);
    }

    bool cas_strong_acquire(T* expected_ref, T desired)
    {
        return get_as_atomic().compare_exchange_strong(*expected_ref, desired, std::memory_order_acquire);
    }

    void notify_all()
    {
        get_as_atomic().notify_all();
    }

    void wait(T expected)
    {
        get_as_atomic().wait(expected, std::memory_order_acquire);
    }

    T increment()
    {
        return get_as_atomic()++;
    }

    /* non atomic usage */
    T raw() const { return value; }
    T* raw_mut() { return &value; }

    T operator->() const noexcept requires std::is_pointer_v<T> { return value; }
    T* operator->() noexcept requires std::is_class_v<T> { return &value; }
    T const* operator->() const noexcept requires std::is_class_v<T> { return &value; }
};


template<typename T>
struct __DeferredDropper
{
    T& value;
    __DeferredDropper(T& value) : value(value) {}
    ~__DeferredDropper() { value.drop(); }
};

template<typename T>
struct __DeferredCloser
{
    T& value;
    __DeferredCloser(T& value) : value(value) {}
    ~__DeferredCloser() { value.close(); }
};

#define CONCAT_IMPL(a, b) a##b
#define CONCAT(a, b) CONCAT_IMPL(a, b)

#define DEFER_close(target) auto CONCAT(_defer_close_, __COUNTER__) = __DeferredCloser(target)
#define DEFER_DROP(target)  auto CONCAT(_defer_drop_, __COUNTER__)  = __DeferredDropper(target)


enum struct PageFlag : uint8_t
{
    not_loaded = 0,
    loading = 1,
    loaded = 2,
    modified = 3
};

using atomic_page_flag_t = PotentiallyAtomic<PageFlag>;
using file_descriptor_t = HANDLE;
using page_ref_t = uint8_t*;
using epoch_t = uint64_t;
using page_index_t = uint64_t;
using thread_id_t = uint32_t;

constexpr epoch_t EPOCH_NONE = (epoch_t)-1;

struct DbConfig
{
    // all of these can be changed on the fly even during the program is running
    // but be very cautious about what you change
    uint64_t page_size = 4096;
    uint64_t initial_pages_capacity_reader = 10;
    uint64_t initial_pages_capacity_writer = 10;
    uint64_t initial_roots_pool_capacity = 5;

    // none of these can be changed after initialization, new values will be ignored
    char const* postfix_for_wal_file = ".wal";
    bool enforce_commit_durability = false;
    uint64_t initial_wal_registry_capacity = 16;
    uint64_t wal_checkpoint_threshold_commits = 64;
    uint64_t wal_checkpoint_threshold_pages = 1024;
    uint64_t max_pending_wal_jobs = 0; // 0 = unbounded
    uint32_t threads_count = 1;
};

bool seek_file(file_descriptor_t fd, uint64_t offset)
{
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)offset;
    return SetFilePointerEx(fd, li, NULL, FILE_BEGIN) != 0;
}

bool write_exact(file_descriptor_t fd, void const* data, uint64_t size)
{
    auto ptr = static_cast<uint8_t const*>(data);
    while (size > 0)
    {
        DWORD to_write = (DWORD)std::min(size, (uint64_t)MAXDWORD);
        DWORD written = 0;
        if (!WriteFile(fd, ptr, to_write, &written, NULL) || written == 0)
            return false;

        ptr += written;
        size -= written;
    }
    return true;
}

bool read_exact(file_descriptor_t fd, void* dest, uint64_t size)
{
    auto ptr = static_cast<uint8_t*>(dest);
    while (size > 0)
    {
        DWORD to_read = (DWORD)std::min(size, (uint64_t)MAXDWORD);
        DWORD bytes_read = 0;
        if (!ReadFile(fd, ptr, to_read, &bytes_read, NULL) || bytes_read == 0)
            return false;

        ptr += bytes_read;
        size -= bytes_read;
    }
    return true;
}

struct Crc32Table
{
    uint32_t data[256];

    constexpr Crc32Table() : data{}
    {
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            data[i] = c;
        }
    }
};

constexpr Crc32Table CRC32_TABLE{};

inline uint32_t crc32_update(uint32_t crc, void const* data, uint64_t size)
{
    auto bytes = static_cast<uint8_t const*>(data);
    crc = ~crc;
    for (uint64_t i = 0; i < size; i++)
        crc = CRC32_TABLE.data[(crc ^ bytes[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

inline uint64_t fnv1a64_update(uint64_t h, void const* data, uint64_t size)
{
    auto bytes = static_cast<uint8_t const*>(data);
    for (uint64_t i = 0; i < size; i++)
    {
        h ^= bytes[i];
        h *= 1099511628211ULL;
    }
    return h;
}

struct WalFrameHeader
{
    uint64_t magic;
    epoch_t epoch;
    uint64_t total_pages_count;
    uint64_t diff_pages_count;
    uint64_t checksum;
};

constexpr uint64_t WAL_FRAME_MAGIC = 0x4D45474157414C31ULL;

inline uint64_t compute_wal_frame_checksum(WalFrameHeader const* hdr, void const* payload, uint64_t payload_size)
{
    uint64_t header_bytes = sizeof(WalFrameHeader) - sizeof(uint64_t);
    uint32_t crc = crc32_update(0, hdr, header_bytes);
    crc = crc32_update(crc, payload, payload_size);

    uint64_t fnv = fnv1a64_update(14695981039346656037ULL, hdr, header_bytes);
    fnv = fnv1a64_update(fnv, payload, payload_size);

    return ((uint64_t)crc << 32) | (uint32_t)(fnv ^ (fnv >> 32));
}

struct ThreadLocalOverlappedEvent
{
    HANDLE handle;

    ThreadLocalOverlappedEvent()
        : handle(CreateEventA(NULL, TRUE, FALSE, NULL))
    {
    }

    ~ThreadLocalOverlappedEvent()
    {
        if (handle != NULL)
        {
            CloseHandle(handle);
            handle = NULL;
        }
    }
};

inline HANDLE get_thread_local_io_event()
{
    thread_local ThreadLocalOverlappedEvent event;
    return event.handle;
}

// Keep FILE_FLAG_OVERLAPPED on fd so concurrent TrxR reads don't serialize on the OS handle lock.
// A thread_local manual-reset event avoids CreateEvent/CloseHandle per page while remaining safe
// across concurrent I/O and completing in 1 syscall when buffered I/O finishes synchronously.
bool overlapped_page_io(file_descriptor_t fd, page_index_t page_index, void* buffer, DbConfig const* config, bool is_write)
{
    auto file_offset = page_index * config->page_size;

    OVERLAPPED ov = { 0 };
    ov.Offset = (DWORD)(file_offset);
    ov.OffsetHigh = (DWORD)(file_offset >> 32);
    ov.hEvent = get_thread_local_io_event();
    if (ov.hEvent == NULL)
        return false;

    DWORD bytes = 0;
    BOOL ok = is_write
        ? WriteFile(fd, buffer, (DWORD)config->page_size, &bytes, &ov)
        : ReadFile(fd, buffer, (DWORD)config->page_size, &bytes, &ov);

    if (!ok && GetLastError() == ERROR_IO_PENDING)
        ok = GetOverlappedResult(fd, &ov, &bytes, TRUE);

    return ok && (bytes == config->page_size);
}

bool read_page_from_file(file_descriptor_t fd, page_index_t page_index, void* dest_buffer, DbConfig const* config)
{
    return overlapped_page_io(fd, page_index, dest_buffer, config, false);
}

bool write_page_to_file(file_descriptor_t fd, page_index_t page_index, void const* source_buffer, DbConfig const* config)
{
    return overlapped_page_io(fd, page_index, const_cast<void*>(source_buffer), config, true);
}

bool file_exists(const char* path)
{
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

bool resize_file(file_descriptor_t fd, uint64_t page_count, DbConfig const* config)
{
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)(page_count * config->page_size);
    return SetFilePointerEx(fd, li, NULL, FILE_BEGIN) && SetEndOfFile(fd);
}

bool apply_wal_frame_payload(file_descriptor_t fd, WalFrameHeader const* hdr, uint8_t const* payload, uint64_t payload_size, DbConfig const* config)
{
    if (hdr->magic != WAL_FRAME_MAGIC)
        return false;

    uint64_t entry_size = sizeof(uint64_t) + config->page_size;
    if (entry_size == 0 || hdr->diff_pages_count > payload_size / entry_size)
        return false;

    if (hdr->diff_pages_count * entry_size != payload_size)
        return false;

    if (compute_wal_frame_checksum(hdr, payload, payload_size) != hdr->checksum)
        return false;

    if (!resize_file(fd, hdr->total_pages_count, config))
        return false;

    auto indices = (uint64_t const*)payload;
    auto contents = (uint8_t const*)(&indices[hdr->diff_pages_count]);

    for (uint64_t i = 0; i < hdr->diff_pages_count; i++)
    {
        if (indices[i] < hdr->total_pages_count)
        {
            if (!write_page_to_file(fd, indices[i], &contents[i * config->page_size], config))
                return false;
        }
    }

    return true;
}

template<typename T>
struct Arena
{
    uint64_t count = 0;
    uint64_t capacity = 0;
    T* buffer = nullptr;

    static Arena create(uint64_t initial_capacity)
    {
        return {
            .count = 0,
            .capacity = initial_capacity,
            .buffer = initial_capacity > 0 ? new T[initial_capacity] : nullptr,
        };
    }

    void drop()
    {
        delete[] buffer;
        buffer = nullptr;
        count = 0;
        capacity = 0;
    }

    void enlarge_if_needed(uint64_t incoming_count)
    {
        if (count + incoming_count <= capacity)
            return;

        auto old_buffer = buffer;

        capacity = std::max(capacity * 2, capacity + incoming_count);
        auto new_buffer = new T[capacity];
        std::copy_n(old_buffer, count, new_buffer);
        buffer = new_buffer;

        delete[] old_buffer;
    }

    T* alloc_many(uint64_t requested_count)
    {
        enlarge_if_needed(requested_count);
        auto start = count;
        count += requested_count;
        return &buffer[start];
    }

    void push(T value)
    {
        *alloc_many(1) = value;
    }

    T& operator[](uint64_t index) { return buffer[index]; }
    const T& operator[](uint64_t index) const { return buffer[index]; }
};

template<typename T>
struct RingBuffer
{
    T* entries = nullptr;
    uint64_t head = 0;
    uint64_t count = 0;
    uint64_t capacity = 0;

    static RingBuffer<T> create(uint64_t initial_capacity)
    {
        return {
            .entries = initial_capacity > 0 ? new T[initial_capacity] : nullptr,
            .head = 0,
            .count = 0,
            .capacity = initial_capacity,
        };
    }

    void drop()
    {
        if (entries == nullptr)
            return;

        if constexpr (requires { entries[0].drop(); })
        {
            for (uint64_t i = 0; i < count; i++)
                entries[(head + i) % capacity].drop();
        }

        delete[] entries;
        entries = nullptr;
        head = 0;
        count = 0;
        capacity = 0;
    }

    bool is_empty() const { return count == 0; }
    T& front() { return entries[head]; }
    T const& front() const { return entries[head]; }
    T& at(uint64_t index) { assert(index < count); return entries[(head + index) % capacity]; }
    T const& at(uint64_t index) const { assert(index < count); return entries[(head + index) % capacity]; }

    void pop_front()
    {
        assert(count > 0);
        head = (head + 1) % capacity;
        count--;
    }

    void push_back(T entry)
    {
        if (count == capacity)
        {
            uint64_t new_capacity = std::max<uint64_t>(capacity * 2, 16);
            auto new_entries = new T[new_capacity];
            for (uint64_t i = 0; i < count; i++)
                new_entries[i] = entries[(head + i) % capacity];

            delete[] entries;
            entries = new_entries;
            head = 0;
            capacity = new_capacity;
        }

        entries[(head + count) % capacity] = entry;
        count++;
    }
};

template<typename T>
struct StableArena_BufferNode
{
    PotentiallyAtomic<uint64_t> len;
    T* buffer;
    StableArena_BufferNode* previous_node;
};

template<typename T>
struct StableArena
{
    uint64_t capacity_per_node = 0;
    PotentiallyAtomic<StableArena_BufferNode<T>*> last_node = PotentiallyAtomic<StableArena_BufferNode<T>*>::create(nullptr);

    static StableArena<T> create(uint64_t max_capacity_per_node)
    {
        assert(max_capacity_per_node > 0);
        return {
            .capacity_per_node = max_capacity_per_node,
            .last_node = PotentiallyAtomic<StableArena_BufferNode<T>*>::create(new StableArena_BufferNode<T>{
                .len = 0,
                .buffer = new T[max_capacity_per_node],
                .previous_node = nullptr,
            }),
        };
    }

    void drop()
    {
        if (capacity_per_node == 0)
            return;

        auto* node = last_node.swap_acquire(nullptr);

        while (node)
        {
            if constexpr (requires { node->buffer[0].drop(); }) {
                for (uint64_t i = 0; i < node->len.raw(); i++)
                    node->buffer[i].drop();
            }
            else if constexpr (requires { &T::drop; }) {
                static_assert(dependent_false<T>,
                    "T has a member named 'drop', but it cannot be called as obj.drop()");
            }

            auto* prev = node->previous_node;
            delete[] node->buffer;
            delete node;
            node = prev;
        }
    }

    T* concurrent_alloc_many(uint64_t requested_count)
    {
        assert(requested_count <= capacity_per_node);

        while (true)
        {
            auto node = last_node.acquire();
            auto offset = node->len.load_relaxed();

            while (offset + requested_count <= capacity_per_node)
            {
                if (node->len.cas_weak_relaxed(&offset, offset + requested_count))
                    return &node->buffer[offset];
            }

            auto* new_node = new StableArena_BufferNode<T>{
                .len = 0,
                // TODO: take a per-thread custom allocator for each node's buffer
                .buffer = new T[capacity_per_node],
                .previous_node = node
            };

            if (!last_node.cas_strong(&node, new_node))
            {
                delete[] new_node->buffer;
                delete new_node;
            }
        }
    }

    T* non_concurrent_alloc_many(uint64_t requested_count)
    {
        assert(requested_count <= capacity_per_node);
        assert(last_node.raw() != nullptr);

        if (last_node->len.raw() + requested_count > capacity_per_node)
        {
            last_node = PotentiallyAtomic<StableArena_BufferNode<T>*>::create(new StableArena_BufferNode<T>{
                .len = 0,
                .buffer = new T[capacity_per_node],
                .previous_node = last_node.raw()
                });
        }

        auto ptr = &last_node->buffer[last_node->len.raw()];
        *last_node->len.raw_mut() += requested_count;
        return ptr;
    }
};

struct DirtyPageSlot
{
    page_index_t key;
    page_ref_t value;
};

struct DirtyPageMap
{
    static constexpr page_index_t EMPTY_KEY = (page_index_t)-1;

    DirtyPageSlot* slots = nullptr;
    uint64_t count = 0;
    uint64_t capacity = 0;

    static uint64_t hash_key(page_index_t key)
    {
        uint64_t h = key * 11400714819323198485ULL;
        return h ^ (h >> 32);
    }

    void drop()
    {
        if (slots != nullptr)
        {
            delete[] slots;
            slots = nullptr;
        }
        count = 0;
        capacity = 0;
    }

    void rehash(uint64_t new_capacity)
    {
        auto new_slots = new DirtyPageSlot[new_capacity];
        for (uint64_t i = 0; i < new_capacity; i++)
            new_slots[i].key = EMPTY_KEY;

        uint64_t mask = new_capacity - 1;
        for (uint64_t i = 0; i < capacity; i++)
        {
            if (slots[i].key != EMPTY_KEY)
            {
                uint64_t idx = hash_key(slots[i].key) & mask;
                while (new_slots[idx].key != EMPTY_KEY)
                    idx = (idx + 1) & mask;
                new_slots[idx] = slots[i];
            }
        }

        delete[] slots;
        slots = new_slots;
        capacity = new_capacity;
    }

    page_ref_t* find(page_index_t key) const
    {
        if (count == 0)
            return nullptr;

        uint64_t mask = capacity - 1;
        uint64_t idx = hash_key(key) & mask;
        for (;;)
        {
            if (slots[idx].key == key)
                return &slots[idx].value;
            if (slots[idx].key == EMPTY_KEY)
                return nullptr;
            idx = (idx + 1) & mask;
        }
    }

    void insert(page_index_t key, page_ref_t value)
    {
        assert(key != EMPTY_KEY);
        if (capacity == 0)
            rehash(16);
        else if ((count + 1) * 2 > capacity)
            rehash(capacity * 2);

        uint64_t mask = capacity - 1;
        uint64_t idx = hash_key(key) & mask;
        for (;;)
        {
            if (slots[idx].key == EMPTY_KEY)
            {
                slots[idx] = { .key = key, .value = value };
                count++;
                return;
            }
            if (slots[idx].key == key)
            {
                slots[idx].value = value;
                return;
            }
            idx = (idx + 1) & mask;
        }
    }

    void erase_at(uint64_t pos)
    {
        uint64_t mask = capacity - 1;
        uint64_t next = (pos + 1) & mask;
        while (slots[next].key != EMPTY_KEY)
        {
            uint64_t home = hash_key(slots[next].key) & mask;
            if ((next > pos && (home <= pos || home > next))
                || (next < pos && (home <= pos && home > next)))
            {
                slots[pos] = slots[next];
                pos = next;
            }
            next = (next + 1) & mask;
        }
        slots[pos].key = EMPTY_KEY;
        slots[pos].value = nullptr;
        count--;
    }

    void erase(page_index_t key)
    {
        if (count == 0)
            return;

        uint64_t mask = capacity - 1;
        uint64_t idx = hash_key(key) & mask;
        for (;;)
        {
            if (slots[idx].key == key)
            {
                erase_at(idx);
                return;
            }
            if (slots[idx].key == EMPTY_KEY)
                return;
            idx = (idx + 1) & mask;
        }
    }

    void erase_if_gte(page_index_t threshold)
    {
        if (count == 0)
            return;

        for (uint64_t i = 0; i < capacity; )
        {
            if (slots[i].key != EMPTY_KEY && slots[i].key >= threshold)
                erase_at(i);
            else
                i++;
        }
    }
};

struct DirtyArenaEntry
{
    epoch_t created_epoch;
    epoch_t last_ref_epoch;
    StableArena<uint8_t> arena;

    void drop()
    {
        arena.drop();
    }
};

struct WalCommitEntry
{
    epoch_t epoch;
    uint64_t file_offset;
    uint64_t frame_size;
    uint64_t diff_pages_count;
};

struct Root
{
    epoch_t epoch_stamp = 0;
    uint64_t count = 0;
    page_ref_t* refs = nullptr;
    atomic_page_flag_t* flags = nullptr;
    epoch_t* modified_epochs = nullptr;
    Arena<page_index_t> dirty_indices = {};
    StableArena<uint8_t> clean_arena = {};

    static Root create(epoch_t epoch_stamp, uint64_t file_size, DbConfig const* config)
    {
        uint64_t count = file_size / config->page_size;
        return {
            .epoch_stamp = epoch_stamp,
            .count = count,
            .refs = new page_ref_t[count],
            .flags = new atomic_page_flag_t[count](), // PageFlag::not_loaded == 0
            .modified_epochs = new epoch_t[count],
            .dirty_indices = {},
            .clean_arena = StableArena<uint8_t>::create(config->page_size * config->initial_pages_capacity_reader),
        };
    }

    static Root create_for_commit(epoch_t epoch_stamp, uint64_t pages_count, uint64_t expected_dirty_count, DbConfig const* config)
    {
        return {
            .epoch_stamp = epoch_stamp,
            .count = pages_count,
            .refs = new page_ref_t[pages_count],
            .flags = new atomic_page_flag_t[pages_count](), // PageFlag::not_loaded == 0
            .modified_epochs = new epoch_t[pages_count],
            .dirty_indices = Arena<page_index_t>::create(expected_dirty_count),
            // Clean arena holds only reader-loaded pages; dirty pages live in Db::dirty_arenas
            .clean_arena = StableArena<uint8_t>::create(config->page_size * config->initial_pages_capacity_reader),
        };
    }

    void drop()
    {
        if (refs == nullptr)
            return;

        delete[] refs;
        delete[] flags;
        delete[] modified_epochs;
        dirty_indices.drop();
        clean_arena.drop();
        refs = nullptr;
        flags = nullptr;
        modified_epochs = nullptr;
        count = 0;
    }

    void alloc_clean_page(page_index_t page_index, DbConfig const* config)
    {
        refs[page_index] = (page_ref_t)clean_arena.concurrent_alloc_many(config->page_size);
    }
};


struct Db;

struct TrxR
{
    Root* root;
    Db* db_ref;
    thread_id_t thread_id;

    void load_page(page_index_t page_index);

    uint8_t const* get_page(page_index_t page_index)
    {
        assert(page_index < root->count);
        auto flag = &root->flags[page_index];

        auto current = flag->acquire();
        if (current >= PageFlag::loaded)
            return root->refs[page_index];

        auto expected = PageFlag::not_loaded;
        if (flag->cas_strong_acquire(&expected, PageFlag::loading))
        {
            load_page(page_index);
            flag->release(PageFlag::loaded);
            flag->notify_all();
            return root->refs[page_index];
        }

        while (flag->acquire() == PageFlag::loading)
            flag->wait(PageFlag::loading);

        return root->refs[page_index];
    }

    uint64_t pages_count() const
    {
        return root->count;
    }

    uint64_t page_size() const
    {
        return db_config()->page_size;
    }

    DbConfig const* db_config() const;

    void close();
};

enum struct TrxW_Status { Open, Closed, Aborted };
struct TrxW
{
    TrxW_Status status;
    TrxR trx_r;
    uint64_t current_pages_count;
    DirtyPageMap dirty_pages;
    StableArena<uint8_t> dirty_arena;

    static TrxW create(TrxR trx_r);

    uint64_t pages_count() const
    {
        return current_pages_count;
    }

    uint64_t file_size() const
    {
        return current_pages_count * page_size();
    }

    uint64_t page_size() const
    {
        return db_config()->page_size;
    }

    DbConfig const* db_config() const;

    page_ref_t alloc_dirty_page()
    {
        if (dirty_arena.capacity_per_node == 0)
            dirty_arena = StableArena<uint8_t>::create(page_size() * db_config()->initial_pages_capacity_writer);

        return (page_ref_t)dirty_arena.non_concurrent_alloc_many(page_size());
    }

    uint8_t const* get_page(page_index_t page_index)
    {
        assert(page_index < current_pages_count);
        if (auto dirty_page = dirty_pages.find(page_index))
            return *dirty_page;

        return trx_r.get_page(page_index);
    }

    uint8_t* get_mut_page(page_index_t page_index)
    {
        assert(page_index < current_pages_count);
        if (auto dirty_page = dirty_pages.find(page_index))
            return *dirty_page;

        auto real_page = trx_r.get_page(page_index);
        auto diff_page = alloc_dirty_page();
        std::copy_n(real_page, page_size(), diff_page);
        dirty_pages.insert(page_index, diff_page);
        return diff_page;
    }

    page_index_t push_page()
    {
        modify_file_size(file_size() + page_size());
        return current_pages_count - 1;
    }

    void pop_page()
    {
        assert(current_pages_count > 0);
        modify_file_size(file_size() - page_size());
    }

    void modify_file_size(uint64_t new_file_size)
    {
        assert(new_file_size % page_size() == 0);

        auto previous_pages_count = current_pages_count;
        auto new_pages_count = new_file_size / page_size();
        current_pages_count = new_pages_count;

        if (new_pages_count < previous_pages_count)
        {
            if (previous_pages_count - new_pages_count <= dirty_pages.count)
            {
                for (uint64_t i = new_pages_count; i < previous_pages_count; i++)
                    dirty_pages.erase(i);
            }
            else
            {
                dirty_pages.erase_if_gte(new_pages_count);
            }
        }
        else
        {
            for (uint64_t i = previous_pages_count; i < new_pages_count; i++)
                dirty_pages.insert(i, alloc_dirty_page());
        }
    }

    void abort()
    {
        if (status == TrxW_Status::Open)
        {
            status = TrxW_Status::Aborted;
            trx_r.close();
            dirty_pages.drop();
            dirty_arena.drop();
        }
    }

    void close();
};


// TODO
// test this without alignment as well
// since it might not even compile on hw without 16byte atomic ops
struct AtomicThreadInfo
{
    PotentiallyAtomic<epoch_t> current_epoch;
    PotentiallyAtomic<Root*> root_in_use;
};

#pragma warning(push)
#pragma warning(disable : 4324)
template<typename T>
struct alignas(64) Aligned64
{
    T aligned_value;
};
#pragma warning(pop)

struct ThreadMap
{
    uint64_t count = 0;
    Aligned64<AtomicThreadInfo>* buffer = nullptr;

    static ThreadMap create(DbConfig const* config)
    {
        auto buffer = new Aligned64<AtomicThreadInfo>[config->threads_count];
        for (uint32_t i = 0; i < config->threads_count; i++)
            buffer[i] = {
                .aligned_value = {
                    .current_epoch = PotentiallyAtomic<epoch_t>::create(EPOCH_NONE),
                    .root_in_use = PotentiallyAtomic<Root*>::create(nullptr)
                }
            };

        return {
            .count = config->threads_count,
            .buffer = buffer,
        };
    }

    void drop()
    {
        if (buffer == nullptr)
            return;

        delete[] buffer;
        buffer = nullptr;
        count = 0;
    }
};


// TODO
// as long as only one write transaction is allowed, alloc_root is ok
// but it's not thread safe right now so this must be changed for concurrent writers
struct RootsPool
{
    StableArena<Root> pool;

    static RootsPool create(DbConfig const* config)
    {
        return {
            .pool = StableArena<Root>::create(config->initial_roots_pool_capacity)
        };
    }

    void drop()
    {
        pool.drop();
    }

    Root* alloc_root(ThreadMap const* thread_map_ref, epoch_t* out_min_live_epoch = nullptr)
    {
        Root* reusable_root = nullptr;
        epoch_t min_live_epoch = EPOCH_NONE;

        auto node = pool.last_node.raw();
        while (node != nullptr)
        {
            for (uint64_t i = 0; i < node->len.raw(); i++)
            {
                auto root_ref = &node->buffer[i];

                if (root_ref->refs == nullptr)
                {
                    if (reusable_root == nullptr)
                        reusable_root = root_ref;
                    continue;
                }

                bool root_ref_is_still_in_use = false;
                for (uint64_t j = 0; j < thread_map_ref->count; j++)
                {
                    if (thread_map_ref->buffer[j].aligned_value.root_in_use.load_seq_cst() == root_ref)
                    {
                        root_ref_is_still_in_use = true;
                        break;
                    }
                }

                if (!root_ref_is_still_in_use)
                {
                    root_ref->drop();
                    if (reusable_root == nullptr)
                        reusable_root = root_ref;
                }
                else if (root_ref->epoch_stamp < min_live_epoch)
                {
                    min_live_epoch = root_ref->epoch_stamp;
                }
            }

            node = node->previous_node;
        }

        if (out_min_live_epoch != nullptr)
            *out_min_live_epoch = min_live_epoch;

        if (reusable_root != nullptr)
            return reusable_root;

        return pool.non_concurrent_alloc_many(1);
    }
};


enum struct WalJobKind
{
    Commit = 0,
    Shutdown = 1,
};

struct WalCommitReceipt
{
    bool done = false;
    bool ok = false;
};

struct WalJob
{
    WalJobKind kind = WalJobKind::Commit;
    epoch_t epoch = 0;
    uint64_t total_pages_count = 0;
    DirtyPageMap dirty_pages = {};
    WalCommitReceipt* receipt = nullptr;

    void drop()
    {
        if (receipt == nullptr)
            dirty_pages.drop();
    }
};

struct WalWorker
{
    Db* db_ref = nullptr;
    std::mutex mutex;
    std::condition_variable cv_work;
    std::condition_variable cv_done;
    std::condition_variable cv_space;
    RingBuffer<WalJob> queue = {};
    bool failed = false;
    bool stop_requested = false;
    std::thread thread;

    static WalWorker* create(Db* db_ref, DbConfig const* config);
    void run();

    void enqueue(WalJob job, uint64_t max_pending_jobs)
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (job.kind == WalJobKind::Shutdown)
        {
            stop_requested = true;
        }
        else if (max_pending_jobs > 0)
        {
            cv_space.wait(lock, [&]() {
                return queue.count < max_pending_jobs || stop_requested || failed;
                });
        }
        queue.push_back(job);
        cv_work.notify_one();
    }

    bool wait_for_receipt(WalCommitReceipt* receipt)
    {
        std::unique_lock<std::mutex> lock(mutex);
        cv_done.wait(lock, [&]() {
            return receipt->done;
            });
        return receipt->ok;
    }

    void shutdown_and_destroy();
};

struct Db
{
    DbConfig config;

    char const* filename = nullptr;
    file_descriptor_t fd = INVALID_HANDLE_VALUE;

    char const* wal_filename = nullptr;
    file_descriptor_t wal_fd = INVALID_HANDLE_VALUE;
    uint64_t wal_write_offset = 0;
    RingBuffer<WalCommitEntry> wal_registry = {};
    Arena<uint8_t> wal_io_buffer = {};
    PotentiallyAtomic<epoch_t> checkpointed_epoch = PotentiallyAtomic<epoch_t>::create(0);
    PotentiallyAtomic<bool> wal_failed = PotentiallyAtomic<bool>::create(false);
    uint64_t wal_pending_pages = 0;
    WalWorker* wal_worker = nullptr;

    RootsPool roots_pool = {};
    PotentiallyAtomic<Root*> root = PotentiallyAtomic<Root*>::create(nullptr);
    PotentiallyAtomic<epoch_t> epoch = PotentiallyAtomic<epoch_t>::create(0);

    ThreadMap thread_map = {};
    RingBuffer<DirtyArenaEntry> dirty_arenas = {};

    static Db open(char const* filename, DbConfig config)
    {
        auto master_file_existed_before_opening_fd = file_exists(filename);
        auto fd = CreateFileA(
            filename,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ,
            NULL,
            OPEN_ALWAYS,
            FILE_FLAG_OVERLAPPED,
            NULL
        );

        auto wal_filename_len = strlen(filename) + strlen(config.postfix_for_wal_file);
        auto wal_filename = new char[wal_filename_len + 1];
        snprintf(wal_filename, wal_filename_len + 1, "%s%s", filename, config.postfix_for_wal_file);

        auto wal_io_buffer = Arena<uint8_t>::create(config.page_size * 4);

        if (file_exists(wal_filename))
        {
            if (master_file_existed_before_opening_fd)
            {
                HANDLE recovery_wal_fd = CreateFileA(
                    wal_filename,
                    GENERIC_READ,
                    FILE_SHARE_READ,
                    NULL,
                    OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL,
                    NULL
                );

                if (recovery_wal_fd != INVALID_HANDLE_VALUE)
                {
                    LARGE_INTEGER wal_size_li;
                    uint64_t wal_file_size = GetFileSizeEx(recovery_wal_fd, &wal_size_li) ? (uint64_t)wal_size_li.QuadPart : 0;

                    uint64_t offset = 0;
                    bool replayed_any = false;
                    bool has_prev_epoch = false;
                    epoch_t prev_epoch = 0;
                    uint64_t entry_size = sizeof(uint64_t) + config.page_size;

                    while (offset + sizeof(WalFrameHeader) <= wal_file_size)
                    {
                        WalFrameHeader hdr;
                        if (!read_exact(recovery_wal_fd, &hdr, sizeof(WalFrameHeader)))
                            break;

                        if (hdr.magic != WAL_FRAME_MAGIC)
                            break;

                        if (has_prev_epoch && hdr.epoch != prev_epoch + 1)
                            break;

                        uint64_t remaining = wal_file_size - (offset + sizeof(WalFrameHeader));
                        if (entry_size == 0 || hdr.diff_pages_count > remaining / entry_size)
                            break;

                        uint64_t payload_size = hdr.diff_pages_count * entry_size;
                        wal_io_buffer.count = 0;
                        auto payload = wal_io_buffer.alloc_many(payload_size);
                        if (!read_exact(recovery_wal_fd, payload, payload_size))
                            break;

                        if (!apply_wal_frame_payload(fd, &hdr, payload, payload_size, &config))
                            break;

                        prev_epoch = hdr.epoch;
                        has_prev_epoch = true;
                        replayed_any = true;
                        offset += sizeof(WalFrameHeader) + payload_size;
                    }

                    CloseHandle(recovery_wal_fd);
                    if (replayed_any)
                        FlushFileBuffers(fd);
                }
            }

            DeleteFileA(wal_filename);
        }

        LARGE_INTEGER file_size_result;
        GetFileSizeEx(fd, &file_size_result);
        auto file_size = (uint64_t)file_size_result.QuadPart;

        auto starting_epoch = PotentiallyAtomic<epoch_t>::create(0);
        auto thread_map = ThreadMap::create(&config);
        auto roots_pool = RootsPool::create(&config);
        auto first_root = roots_pool.alloc_root(&thread_map);
        *first_root = Root::create(starting_epoch.increment(), file_size, &config);

        return {
            .config = config,
            .filename = filename,
            .fd = fd,
            .wal_filename = wal_filename,
            .wal_fd = INVALID_HANDLE_VALUE,
            .wal_write_offset = 0,
            .wal_registry = RingBuffer<WalCommitEntry>::create(config.initial_wal_registry_capacity),
            .wal_io_buffer = wal_io_buffer,
            .checkpointed_epoch = PotentiallyAtomic<epoch_t>::create(0),
            .wal_failed = PotentiallyAtomic<bool>::create(false),
            .wal_pending_pages = 0,
            .wal_worker = nullptr,
            .roots_pool = roots_pool,
            .root = PotentiallyAtomic<Root*>::create(first_root),
            .epoch = starting_epoch,
            .thread_map = thread_map,
            .dirty_arenas = RingBuffer<DirtyArenaEntry>::create(config.initial_wal_registry_capacity),
        };
    }

    void ensure_wal_worker_started()
    {
        if (wal_worker == nullptr)
            wal_worker = WalWorker::create(this, &config);
    }

    void reclaim_dirty_arenas(epoch_t min_live_root_epoch, epoch_t observed_checkpointed)
    {
        while (!dirty_arenas.is_empty())
        {
            auto& front = dirty_arenas.front();
            if (front.created_epoch > observed_checkpointed || front.last_ref_epoch >= min_live_root_epoch)
                break;

            front.drop();
            dirty_arenas.pop_front();
        }
    }

    void bump_uncheckpointed_dirty_arenas(epoch_t new_epoch, epoch_t observed_checkpointed)
    {
        for (uint64_t i = dirty_arenas.count; i > 0; i--)
        {
            auto& entry = dirty_arenas.at(i - 1);
            if (entry.created_epoch <= observed_checkpointed)
                break;

            entry.last_ref_epoch = new_epoch;
        }
    }

    bool should_checkpoint_wal() const
    {
        return wal_registry.count >= config.wal_checkpoint_threshold_commits
            || wal_pending_pages >= config.wal_checkpoint_threshold_pages;
    }

    uint64_t file_size()
    {
        return root.acquire()->count * config.page_size;
    }

    void close()
    {
        if (wal_worker != nullptr)
        {
            wal_worker->shutdown_and_destroy();
            wal_worker = nullptr;
        }
        else if (is_filedescriptor_valid() && !wal_failed.acquire())
        {
            checkpoint_wal(true);
        }

        if (is_filedescriptor_valid())
        {
            FlushFileBuffers(fd);
            CloseHandle(fd);
            fd = INVALID_HANDLE_VALUE;
        }

        bool wal_clean = wal_registry.is_empty() && !wal_failed.acquire();

        root.store_relaxed(nullptr);
        roots_pool.drop();
        dirty_arenas.drop();
        thread_map.drop();
        wal_registry.drop();
        wal_io_buffer.drop();

        if (wal_fd != INVALID_HANDLE_VALUE)
        {
            CloseHandle(wal_fd);
            wal_fd = INVALID_HANDLE_VALUE;
        }

        if (wal_filename != nullptr)
        {
            if (wal_clean)
                DeleteFileA(wal_filename);
            delete[] wal_filename;
            wal_filename = nullptr;
        }
    }

    bool is_filedescriptor_valid() const
    {
        return fd != INVALID_HANDLE_VALUE;
    }

    epoch_t min_active_epoch()
    {
        epoch_t min_epoch = EPOCH_NONE;
        for (uint64_t i = 0; i < thread_map.count; i++)
        {
            epoch_t e = thread_map.buffer[i].aligned_value.current_epoch.load_seq_cst();
            if (e < min_epoch)
                min_epoch = e;
        }
        return min_epoch;
    }

    bool ensure_wal_fd()
    {
        if (wal_fd != INVALID_HANDLE_VALUE)
            return true;

        wal_fd = CreateFileA(
            wal_filename,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ,
            NULL,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            NULL
        );
        wal_write_offset = 0;
        return wal_fd != INVALID_HANDLE_VALUE;
    }

    bool reset_wal_file()
    {
        if (wal_fd == INVALID_HANDLE_VALUE)
            return true;

        if (!seek_file(wal_fd, 0) || !SetEndOfFile(wal_fd))
            return false;

        wal_write_offset = 0;
        return true;
    }

    bool append_wal_commit(epoch_t commit_epoch, uint64_t total_pages_count, DirtyPageMap const* dirty_pages)
    {
        if (!ensure_wal_fd())
            return false;

        uint64_t diff_pages_count = dirty_pages->count;
        uint64_t payload_size = diff_pages_count * (sizeof(uint64_t) + config.page_size);
        uint64_t frame_size = sizeof(WalFrameHeader) + payload_size;

        wal_io_buffer.count = 0;
        auto frame_buf = wal_io_buffer.alloc_many(frame_size);

        auto hdr = (WalFrameHeader*)frame_buf;
        hdr->magic = WAL_FRAME_MAGIC;
        hdr->epoch = commit_epoch;
        hdr->total_pages_count = total_pages_count;
        hdr->diff_pages_count = diff_pages_count;

        auto payload = frame_buf + sizeof(WalFrameHeader);
        auto indices = (uint64_t*)payload;
        auto contents = (uint8_t*)(&indices[diff_pages_count]);

        if (diff_pages_count > 0)
        {
            uint64_t write_idx = 0;
            for (uint64_t s = 0; s < dirty_pages->capacity; s++)
            {
                auto const& slot = dirty_pages->slots[s];
                if (slot.key != DirtyPageMap::EMPTY_KEY)
                {
                    indices[write_idx] = slot.key;
                    std::copy_n(slot.value, config.page_size, &contents[write_idx * config.page_size]);
                    write_idx++;
                }
            }
            assert(write_idx == diff_pages_count);
        }

        hdr->checksum = compute_wal_frame_checksum(hdr, payload, payload_size);

        uint64_t frame_offset = wal_write_offset;
        if (!seek_file(wal_fd, frame_offset) || !write_exact(wal_fd, frame_buf, frame_size))
        {
            seek_file(wal_fd, wal_write_offset);
            SetEndOfFile(wal_fd);
            return false;
        }

        if (config.enforce_commit_durability)
            FlushFileBuffers(wal_fd);

        wal_write_offset += frame_size;
        wal_pending_pages += diff_pages_count;
        wal_registry.push_back({
            .epoch = commit_epoch,
            .file_offset = frame_offset,
            .frame_size = frame_size,
            .diff_pages_count = diff_pages_count,
            });

        return true;
    }

    void checkpoint_wal(bool force_all = false)
    {
        if (wal_registry.is_empty())
            return;

        epoch_t limit = force_all ? EPOCH_NONE : min_active_epoch();

        uint64_t batch_count = 0;
        uint64_t batch_bytes = 0;
        uint64_t batch_start_offset = wal_registry.front().file_offset;

        for (uint64_t i = 0; i < wal_registry.count; i++)
        {
            auto const& entry = wal_registry.at(i);
            if (entry.epoch > limit)
                break;

            batch_count++;
            batch_bytes += entry.frame_size;
        }

        if (batch_count == 0)
            return;

        // Single contiguous read for all frames in the batch
        wal_io_buffer.count = 0;
        auto batch_buf = wal_io_buffer.alloc_many(batch_bytes);

        if (!seek_file(wal_fd, batch_start_offset) || !read_exact(wal_fd, batch_buf, batch_bytes))
            return;

        uint64_t cursor = 0;
        for (uint64_t i = 0; i < batch_count; i++)
        {
            auto entry = wal_registry.front();
            auto frame_buf = batch_buf + cursor;
            cursor += entry.frame_size;

            if (entry.frame_size < sizeof(WalFrameHeader))
                break;

            auto hdr = (WalFrameHeader const*)frame_buf;
            if (hdr->epoch != entry.epoch)
                break;

            auto payload = frame_buf + sizeof(WalFrameHeader);
            uint64_t payload_size = entry.frame_size - sizeof(WalFrameHeader);
            if (!apply_wal_frame_payload(fd, hdr, payload, payload_size, &config))
                break;

            wal_pending_pages -= entry.diff_pages_count;
            wal_registry.pop_front();
            checkpointed_epoch.release(entry.epoch);
        }

        if (wal_registry.is_empty() && wal_write_offset > 0)
        {
            if (config.enforce_commit_durability)
                FlushFileBuffers(fd);

            reset_wal_file();
        }
    }

    TrxR trx_r(thread_id_t thread_id)
    {
        auto slot = &thread_map.buffer[thread_id].aligned_value;
        assert(slot->root_in_use.load_relaxed() == nullptr); // catch overlapping txns on same thread_id

        // Pin root_in_use and guard current_epoch=0 BEFORE reading current_root->epoch_stamp
        // so RootsPool::alloc_root cannot drop/recycle current_root (ABA) mid-read.
        Root* current_root;
        for (;;)
        {
            current_root = root.acquire();
            slot->current_epoch.store_seq_cst(0);
            slot->root_in_use.store_seq_cst(current_root);
            if (root.load_seq_cst() == current_root)
            {
                slot->current_epoch.store_seq_cst(current_root->epoch_stamp);
                break;
            }
        }

        return {
            .root = current_root,
            .db_ref = this,
            .thread_id = thread_id
        };
    }

    TrxW trx_w(thread_id_t thread_id)
    {
        return TrxW::create(trx_r(thread_id));
    }
};


WalWorker* WalWorker::create(Db* db_ref, DbConfig const* config)
{
    auto worker = new WalWorker();
    worker->db_ref = db_ref;
    worker->queue = RingBuffer<WalJob>::create(config->initial_wal_registry_capacity);
    worker->thread = std::thread(&WalWorker::run, worker);
    return worker;
}

void WalWorker::run()
{
    for (;;)
    {
        WalJob job;
        {
            std::unique_lock<std::mutex> lock(mutex);
            cv_work.wait(lock, [&]() {
                return !queue.is_empty();
                });

            job = queue.front();
            queue.pop_front();
            cv_space.notify_all();
        }

        if (job.kind == WalJobKind::Shutdown)
        {
            if (!failed)
                db_ref->checkpoint_wal(true);
            break;
        }

        bool is_sync = (job.receipt != nullptr);
        bool ok = false;
        if (!failed)
            ok = db_ref->append_wal_commit(job.epoch, job.total_pages_count, &job.dirty_pages);

        if (!is_sync)
            job.dirty_pages.drop();

        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!ok && !is_sync)
            {
                failed = true;
                db_ref->wal_failed.release(true);
            }
            if (is_sync)
            {
                job.receipt->ok = ok;
                job.receipt->done = true;
                cv_done.notify_all();
            }
        }

        if (ok && db_ref->should_checkpoint_wal())
            db_ref->checkpoint_wal(false);
    }
}

void WalWorker::shutdown_and_destroy()
{
    enqueue({ .kind = WalJobKind::Shutdown }, 0);
    if (thread.joinable())
        thread.join();
    queue.drop();
    delete this;
}


void TrxR::load_page(page_index_t page_index)
{
    root->alloc_clean_page(page_index, db_config());
    read_page_from_file(db_ref->fd, page_index, (void*)root->refs[page_index], db_config());
}

DbConfig const* TrxR::db_config() const
{
    return &db_ref->config;
}

void TrxR::close()
{
    if (root == nullptr)
        return;

    root = nullptr;
    auto slot = &db_ref->thread_map.buffer[thread_id].aligned_value;
    slot->current_epoch.release(EPOCH_NONE);
    slot->root_in_use.release(nullptr);
}

TrxW TrxW::create(TrxR trx_r)
{
    return {
        .status = TrxW_Status::Open,
        .trx_r = trx_r,
        .current_pages_count = trx_r.pages_count(),
        .dirty_pages = {},
        .dirty_arena = {},
    };
}

DbConfig const* TrxW::db_config() const
{
    return &trx_r.db_ref->config;
}

void TrxW::close()
{
    if (status != TrxW_Status::Open)
        return;

    status = TrxW_Status::Closed;

    auto db = trx_r.db_ref;

    if (db->wal_failed.acquire())
    {
        trx_r.close();
        dirty_pages.drop();
        dirty_arena.drop();
        return;
    }

    db->ensure_wal_worker_started();

    auto base_root = trx_r.root;
    auto new_epoch = db->epoch.increment();

    if (db->config.enforce_commit_durability)
    {
        WalCommitReceipt receipt = { .done = false, .ok = false };
        db->wal_worker->enqueue({
            .kind = WalJobKind::Commit,
            .epoch = new_epoch,
            .total_pages_count = current_pages_count,
            .dirty_pages = dirty_pages,
            .receipt = &receipt,
            }, db->config.max_pending_wal_jobs);

        if (!db->wal_worker->wait_for_receipt(&receipt))
        {
            db->epoch.store_relaxed(new_epoch - 1);
            trx_r.close();
            dirty_pages.drop();
            dirty_arena.drop();
            return;
        }
    }

    epoch_t observed_checkpointed = db->checkpointed_epoch.acquire();
    epoch_t min_live_epoch = EPOCH_NONE;
    auto new_root = db->roots_pool.alloc_root(&db->thread_map, &min_live_epoch);
    db->reclaim_dirty_arenas(min_live_epoch, observed_checkpointed);

    uint64_t expected_dirty = base_root->dirty_indices.count + dirty_pages.count;
    *new_root = Root::create_for_commit(new_epoch, current_pages_count, expected_dirty, &db->config);

    // 1. Inherit uncheckpointed modified pages from base_root via pointer copy (no memcpy)
    for (uint64_t k = 0; k < base_root->dirty_indices.count; k++)
    {
        page_index_t i = base_root->dirty_indices[k];
        if (i >= current_pages_count)
            continue;

        if (dirty_pages.find(i) != nullptr)
            continue;

        if (base_root->flags[i].acquire() != PageFlag::modified)
            continue;

        if (base_root->modified_epochs[i] <= observed_checkpointed)
            continue;

        new_root->refs[i] = base_root->refs[i];
        *new_root->flags[i].raw_mut() = PageFlag::modified;
        new_root->modified_epochs[i] = base_root->modified_epochs[i];
        new_root->dirty_indices.push(i);
    }

    // 2. Apply pages modified by this transaction
    for (uint64_t s = 0; s < dirty_pages.capacity; s++)
    {
        auto const& slot = dirty_pages.slots[s];
        if (slot.key == DirtyPageMap::EMPTY_KEY)
            continue;

        new_root->refs[slot.key] = slot.value;
        *new_root->flags[slot.key].raw_mut() = PageFlag::modified;
        new_root->modified_epochs[slot.key] = new_epoch;
        new_root->dirty_indices.push(slot.key);
    }

    db->bump_uncheckpointed_dirty_arenas(new_epoch, observed_checkpointed);
    if (dirty_pages.count > 0)
    {
        db->dirty_arenas.push_back({
            .created_epoch = new_epoch,
            .last_ref_epoch = new_epoch,
            .arena = dirty_arena,
            });
    }
    else
    {
        dirty_arena.drop();
    }

    // 3. Publish new_root and unpin base_root
    db->root.swap_seq_cst(new_root);
    trx_r.close();

    if (db->config.enforce_commit_durability)
    {
        dirty_pages.drop();
    }
    else
    {
        DirtyPageMap job_dirty_pages = dirty_pages;
        dirty_pages = {};
        db->wal_worker->enqueue({
            .kind = WalJobKind::Commit,
            .epoch = new_epoch,
            .total_pages_count = current_pages_count,
            .dirty_pages = job_dirty_pages,
            .receipt = nullptr,
            }, db->config.max_pending_wal_jobs);
    }
}