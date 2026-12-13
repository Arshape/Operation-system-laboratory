#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <time.h>

#define MIN_BLOCK_SHIFT 4   
#define MAX_BLOCK_SHIFT 11  
#define NUM_CLASSES (MAX_BLOCK_SHIFT - MIN_BLOCK_SHIFT + 1)

#define PAGE_SIZE 4096      
#define PAGE_SHIFT 12       


#define PAGE_FREE  0       
#define PAGE_CONT -1        

typedef struct FreeNode {
    struct FreeNode *next;
} FreeNode;

typedef struct Allocator {
    void *pages_start;                  
    size_t num_pages;                   
    int16_t *kmemsizes;                                                    
    FreeNode *free_lists[NUM_CLASSES];  
    size_t page_search_hint;            
    size_t user_allocated_bytes;        
    size_t internal_committed_bytes;    
} Allocator;


static inline int get_order(size_t size) {
    int order = MIN_BLOCK_SHIFT;
    size_t block_size = (size_t)1 << order;
    while (block_size < size && order <= MAX_BLOCK_SHIFT) {
        order++;
        block_size <<= 1;
    }
    return (order <= MAX_BLOCK_SHIFT) ? order : -1;
}

static ssize_t find_contiguous_pages(Allocator *allocator, size_t count) {
    size_t found = 0;
    size_t start_idx = 0;
    size_t n = allocator->num_pages;
    size_t start_search = (count == 1) ? allocator->page_search_hint : 0;

    for (size_t i = start_search; i < n; i++) {
        if (allocator->kmemsizes[i] == PAGE_FREE) {
            if (found == 0) start_idx = i;
            found++;
            if (found == count) {
                if (count == 1) allocator->page_search_hint = i + 1;
                return (ssize_t)start_idx;
            }
        } else {
            found = 0;
        }
    }

    if (start_search > 0) {
        found = 0;
        for (size_t i = 0; i < start_search; i++) {
            if (allocator->kmemsizes[i] == PAGE_FREE) {
                if (found == 0) start_idx = i;
                found++;
                if (found == count) {
                    if (count == 1) allocator->page_search_hint = i + 1;
                    return (ssize_t)start_idx;
                }
            } else {
                found = 0;
            }
        }
    }

    return -1;
}

Allocator* createMemoryAllocator(void *realMemory, size_t memory_size) {
    if (!realMemory || memory_size < PAGE_SIZE * 4) {
        return NULL;
    }

    Allocator *allocator = (Allocator *)realMemory;
    memset(allocator, 0, sizeof(Allocator));

    size_t max_possible_pages = memory_size / PAGE_SIZE;
    allocator->kmemsizes = (int16_t *)((uint8_t *)realMemory + sizeof(Allocator));

    
    uintptr_t raw_pages_start = (uintptr_t)allocator->kmemsizes + max_possible_pages * sizeof(int16_t);
    uintptr_t aligned_pages_start = (raw_pages_start + PAGE_SIZE - 1) & ~((uintptr_t)PAGE_SIZE - 1);

    size_t metadata_overhead = aligned_pages_start - (uintptr_t)realMemory;
    if (metadata_overhead >= memory_size) {
        return NULL;
    }

    allocator->pages_start = (void *)aligned_pages_start;
    allocator->num_pages = (memory_size - metadata_overhead) / PAGE_SIZE;
    memset(allocator->kmemsizes, PAGE_FREE, allocator->num_pages * sizeof(int16_t));

    return allocator;
}

void* alloc(Allocator *allocator, size_t block_size) {
    if (!allocator || block_size == 0) {
        return NULL;
    }

    if (block_size <= (PAGE_SIZE >> 1)) {
        int order = get_order(block_size);
        int idx = order - MIN_BLOCK_SHIFT;
        size_t actual_block_size = (size_t)1 << order;

        if (allocator->free_lists[idx] == NULL) {
            ssize_t page_idx = find_contiguous_pages(allocator, 1);
            if (page_idx < 0) {
                return NULL;
            }

            allocator->kmemsizes[page_idx] = (int16_t)order;

            uint8_t *page_ptr = (uint8_t *)allocator->pages_start + ((size_t)page_idx << PAGE_SHIFT);
            size_t blocks_per_page = PAGE_SIZE / actual_block_size;
            for (size_t i = blocks_per_page; i > 0; i--) {
                FreeNode *node = (FreeNode *)(page_ptr + (i - 1) * actual_block_size);
                node->next = allocator->free_lists[idx];
                allocator->free_lists[idx] = node;
            }
        }

        FreeNode *res = allocator->free_lists[idx];
        allocator->free_lists[idx] = res->next;

        allocator->user_allocated_bytes += block_size;
        allocator->internal_committed_bytes += actual_block_size;

        return (void *)res;
    }
    else {
        size_t pages_needed = (block_size + PAGE_SIZE - 1) >> PAGE_SHIFT;
        ssize_t start_page = find_contiguous_pages(allocator, pages_needed);
        if (start_page < 0) {
            return NULL;
        }

        allocator->kmemsizes[start_page] = (int16_t)(-(int)pages_needed - 1);
        for (size_t i = 1; i < pages_needed; i++) {
            allocator->kmemsizes[start_page + i] = PAGE_CONT;
        }

        allocator->user_allocated_bytes += block_size;
        allocator->internal_committed_bytes += (pages_needed << PAGE_SHIFT);

        return (uint8_t *)allocator->pages_start + ((size_t)start_page << PAGE_SHIFT);
    }
}

void* my_free(Allocator *allocator, void *block) {
    if (!allocator || !block) {
        return NULL;
    }

    uintptr_t offset = (uintptr_t)block - (uintptr_t)allocator->pages_start;
    size_t page_idx = offset >> PAGE_SHIFT;

    if (page_idx >= allocator->num_pages) {
        return NULL;
    }

    int16_t desc = allocator->kmemsizes[page_idx];

    if (desc > 0) {
        int order = desc;
        int idx = order - MIN_BLOCK_SHIFT;
        size_t actual_block_size = (size_t)1 << order;

        FreeNode *node = (FreeNode *)block;
        node->next = allocator->free_lists[idx];
        allocator->free_lists[idx] = node;

        allocator->internal_committed_bytes -= actual_block_size;
    }
    else if (desc <= -2) {
        size_t pages_count = (size_t)(-(desc + 1));
        for (size_t i = 0; i < pages_count; i++) {
            allocator->kmemsizes[page_idx + i] = PAGE_FREE;
        }
        if (page_idx < allocator->page_search_hint) {
            allocator->page_search_hint = page_idx;
        }
        allocator->internal_committed_bytes -= (pages_count << PAGE_SHIFT);
    }

    return NULL;
}

static inline uint64_t get_time_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void* request_kernel_memory(size_t size) {
    void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr == MAP_FAILED) {
        perror("mmap failed");
        exit(EXIT_FAILURE);
    }
    return ptr;
}

void run_test(const char *test_name, const size_t *sizes, size_t count, size_t pool_size) {
    void *pool_mem = request_kernel_memory(pool_size);
    size_t ptrs_bytes = count * sizeof(void *);
    void **ptrs = (void **)request_kernel_memory(ptrs_bytes);

    Allocator *allocator = createMemoryAllocator(pool_mem, pool_size);

    size_t allocated_count = 0;
    uint64_t t1 = get_time_ns();
    for (size_t i = 0; i < count; i++) {
        ptrs[i] = alloc(allocator, sizes[i]);
        if (ptrs[i] != NULL) {
            allocated_count++;
        }
    }
    uint64_t t2 = get_time_ns();

    double utilization = 0.0;
    if (allocator->internal_committed_bytes > 0) {
        utilization = ((double)allocator->user_allocated_bytes / (double)allocator->internal_committed_bytes) * 100.0;
    }

    uint64_t t3 = get_time_ns();
    for (size_t i = 0; i < count; i++) {
        if (ptrs[i] != NULL) {
            my_free(allocator, ptrs[i]);
        }
    }
    uint64_t t4 = get_time_ns();

    double avg_alloc_ns = (double)(t2 - t1) / (double)count;
    double avg_free_ns = (double)(t4 - t3) / (double)count;

    printf("Тест: %-42s\n", test_name);
    printf("  Успешно выделено : %zu / %zu блоков\n", allocated_count, count);
    printf("  Фактор исп.      : %.2f%%\n", utilization);
    printf("  Скорость alloc   : %.2f нс/оп\n", avg_alloc_ns);
    printf("  Скорость free    : %.2f нс/оп\n\n", avg_free_ns);

    munmap(ptrs, ptrs_bytes);
    munmap(pool_mem, pool_size);
}

int main(void) {
    const size_t POOL_SIZE = 64 * 1024 * 1024; 
    const size_t N = 50000;                    

    size_t sizes_bytes = N * sizeof(size_t);
    size_t *sizes = (size_t *)request_kernel_memory(sizes_bytes);

    printf("=== АЛЛОКАТОР: МАК-КЬЮЗИК — КЭРЕЛС (macOS mmap) ===\n\n");

    for (size_t i = 0; i < N; i++) {
        sizes[i] = (size_t)1 << (5 + (i % 4));
    }
    run_test("1. Размеры ровно 2^k (32..256 байт)", sizes, N, POOL_SIZE);

    srand(42);
    for (size_t i = 0; i < N; i++) {
        sizes[i] = 10 + (rand() % 991);
    }
    run_test("2. Случайные мелкие (10..1000 байт)", sizes, N, POOL_SIZE);

    srand(42);
    for (size_t i = 0; i < N; i++) {
        if (i % 20 == 0) {
            sizes[i] = 3000 + (rand() % 13000); 
        } else {
            sizes[i] = 16 + (rand() % 500);   
        }
    }
    run_test("3. Смешанные (мелкие + крупные)", sizes, N, POOL_SIZE);

    munmap(sizes, sizes_bytes);
    return 0;
}
