#pragma once
#include "cpu.h"
#define A64_DTLB_ENTRIES 4096
#define A64_ITLB_ENTRIES 2048
/* Each pair holds a complemented page number and the host address bias.
 * A write tag admits both reads and writes, including mixed runs. Write-only
 * mappings use the checked helpers. A zero tag always misses. */
typedef struct FastPage { u64 read_tag, read_bias, write_tag, write_bias; } FastPage;
typedef struct FastSet { FastPage first, second; } FastSet;
typedef struct DataTLB { const FastSet *sets; u64 mask; } DataTLB;
typedef enum { ACC_READ, ACC_WRITE, ACC_EXEC } AccType;
bool mem_read(CPU *c, u64 va, unsigned size, u64 *out);
bool mem_write(CPU *c, u64 va, unsigned size, u64 val);
bool mem_read128(CPU *c, u64 va, V128 *out);
bool mem_write128(CPU *c, u64 va, const V128 *val);
void *mem_host_ptr(CPU *c, u64 va, unsigned size, AccType acc);
const u8 *mem_cached_code(CPU *c, u64 pc);
static inline void tlb_flush_all(void) {}
