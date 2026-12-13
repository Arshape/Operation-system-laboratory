#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#define MIN_BLOCK_SHIFT 4   
#define MAX_BLOCK_SHIFT 24  
#define NUM_CLASSES (MAX_BLOCK_SHIFT - MIN_BLOCK_SHIFT + 1)

typedef struct FreeNode {
    struct FreeNode *next;
} FreeNode;

typedef struct __attribute__((aligned(16))) {
    int order;          
    size_t req_size;    
} BlockHeader;

typedef struct Allocator {
    void *memory_start;                
    size_t total_size;                  
    size_t bump_offset;                
    FreeNode *free_lists[NUM_CLASSES];  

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

Allocator* createMemoryAllocator(void *realMemory, size_t memory_size) {
    if (!realMemory || memory_size < sizeof(Allocator)) {
        return NULL;
    }

    Allocator *allocator = (Allocator *)realMemory;
    memset(allocator, 0, sizeof(Allocator));

    size_t meta_size = (sizeof(Allocator) + 15) & ~((size_t)15);
    allocator->memory_start = (uint8_t *)realMemory + meta_size;
    allocator->total_size = memory_size - meta_size;
    allocator->bump_offset = 0;

    return allocator;
}

void* alloc(Allocator *allocator, size_t block_size) {
    if (!allocator || block_size == 0) {
        return NULL;
    }

    size_t total_needed = block_size + sizeof(BlockHeader);
    int order = get_order(total_needed);
    if (order < 0) {
        return NULL;
    }

    int idx = order - MIN_BLOCK_SHIFT;
    size_t actual_block_size = (size_t)1 << order;
    BlockHeader *header = NULL;

    if (allocator->free_lists[idx] != NULL) {
        FreeNode *node = allocator->free_lists[idx];
        allocator->free_lists[idx] = node->next;
        header = (BlockHeader *)((uint8_t *)node - sizeof(BlockHeader));
    }
    else {
        if (allocator->bump_offset + actual_block_size > allocator->total_size) {
            return NULL;
        }
        header = (BlockHeader *)((uint8_t *)allocator->memory_start + allocator->bump_offset);
        allocator->bump_offset += actual_block_size;
    }

    header->order = order;
    header->req_size = block_size;

    allocator->user_allocated_bytes += block_size;
    allocator->internal_committed_bytes += actual_block_size;

    return (uint8_t *)header + sizeof(BlockHeader);
}

void* my_free(Allocator *allocator, void *block) {
    if (!allocator || !block) {
        return NULL;
    }

    BlockHeader *header = (BlockHeader *)((uint8_t *)block - sizeof(BlockHeader));
    int order = header->order;
    int idx = order - MIN_BLOCK_SHIFT;
    size_t actual_block_size = (size_t)1 << order;

    allocator->user_allocated_bytes -= header->req_size;
    allocator->internal_committed_bytes -= actual_block_size;

    FreeNode *node = (FreeNode *)block;
    node->next = allocator->free_lists[idx];
    allocator->free_lists[idx] = node;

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

    printf("=== АЛЛОКАТОР: БЛОКИ ПО 2^N (macOS mmap) ===\n\n");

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
