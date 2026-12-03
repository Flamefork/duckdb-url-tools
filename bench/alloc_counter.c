// LD_PRELOAD library for profile_driver.py --count-allocations. The driver wraps the timed SQL loop with
// alloc_counter_enable and alloc_counter_stop. A call that sees counting enabled can still update counters
// after alloc_counter_stop closes the window. The stop function reads the counters separately without waiting
// for those updates. In a multithreaded run, the snapshot can include only some of a call's updates.
// This overlap does not occur in the single-threaded timed SQL loop.
//
// Built for the glibc stand image: each wrapper calls glibc's own __libc_* entry point instead of dlsym(RTLD_NEXT),
// which allocates itself and would recurse into the wrapper before it resolved anything.
//
// An allocation is a successful call of an allocating function, counted with the usable size of the returned block.
// A successful realloc is one allocation of the whole returned block plus a free of the old one. Live bytes start at
// zero when the window opens and drop on every free, a block allocated before the window included, so the live
// figures are the growth of the heap over the window's start and may go negative. Counters are atomics: threads of
// a DuckDB query allocate concurrently, and a global lock would serialize them.
#define _GNU_SOURCE
#include <errno.h>
#include <malloc.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern void *__libc_malloc(size_t size);
extern void *__libc_calloc(size_t count, size_t size);
extern void *__libc_realloc(void *block, size_t size);
extern void __libc_free(void *block);
extern void *__libc_memalign(size_t alignment, size_t size);
extern void *__libc_valloc(size_t size);

struct alloc_counts {
    uint64_t allocations;
    uint64_t bytes;
    int64_t live_peak;
    int64_t live_end;
};

static atomic_bool counting;
static atomic_uint_fast64_t allocations;
static atomic_uint_fast64_t bytes;
static atomic_int_fast64_t live;
static atomic_int_fast64_t live_peak;

static void count_allocation(void *block) {
    if (block == NULL || !atomic_load_explicit(&counting, memory_order_relaxed)) {
        return;
    }
    int64_t size = (int64_t)malloc_usable_size(block);
    atomic_fetch_add_explicit(&allocations, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&bytes, (uint64_t)size, memory_order_relaxed);
    int64_t now = atomic_fetch_add_explicit(&live, size, memory_order_relaxed) + size;
    int64_t peak = atomic_load_explicit(&live_peak, memory_order_relaxed);
    while (now > peak && !atomic_compare_exchange_weak_explicit(&live_peak, &peak, now, memory_order_relaxed,
                                                                memory_order_relaxed)) {
    }
}

// Takes the size of a block about to be freed: after the free malloc_usable_size cannot read it.
static void count_free(size_t size) {
    atomic_fetch_sub_explicit(&live, (int64_t)size, memory_order_relaxed);
}

static size_t counted_size(void *block) {
    return block != NULL && atomic_load_explicit(&counting, memory_order_relaxed) ? malloc_usable_size(block) : 0;
}

void alloc_counter_enable(void) {
    atomic_store(&allocations, 0);
    atomic_store(&bytes, 0);
    atomic_store(&live, 0);
    atomic_store(&live_peak, 0);
    atomic_store(&counting, true);
}

struct alloc_counts alloc_counter_stop(void) {
    atomic_store(&counting, false);
    return (struct alloc_counts){
        .allocations = atomic_load(&allocations),
        .bytes = atomic_load(&bytes),
        .live_peak = atomic_load(&live_peak),
        .live_end = atomic_load(&live),
    };
}

void *malloc(size_t size) {
    void *block = __libc_malloc(size);
    count_allocation(block);
    return block;
}

void *calloc(size_t count, size_t size) {
    void *block = __libc_calloc(count, size);
    count_allocation(block);
    return block;
}

void free(void *block) {
    count_free(counted_size(block));
    __libc_free(block);
}

void *realloc(void *block, size_t size) {
    size_t old_size = counted_size(block);
    // glibc's realloc(block, 0) frees the block and returns NULL; any other NULL leaves the block in place.
    bool frees_on_null = size == 0 && block != NULL;
    void *moved = __libc_realloc(block, size);
    if (moved != NULL || frees_on_null) {
        count_free(old_size);
    }
    count_allocation(moved);
    return moved;
}

void *memalign(size_t alignment, size_t size) {
    void *block = __libc_memalign(alignment, size);
    count_allocation(block);
    return block;
}

void *aligned_alloc(size_t alignment, size_t size) {
    return memalign(alignment, size);
}

int posix_memalign(void **result, size_t alignment, size_t size) {
    if (alignment % sizeof(void *) != 0 || (alignment & (alignment - 1)) != 0 || alignment == 0) {
        return EINVAL;
    }
    void *block = memalign(alignment, size);
    if (block == NULL) {
        return ENOMEM;
    }
    *result = block;
    return 0;
}

void *valloc(size_t size) {
    void *block = __libc_valloc(size);
    count_allocation(block);
    return block;
}
