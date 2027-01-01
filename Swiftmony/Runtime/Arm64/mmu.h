#pragma once
#include "cpu.h"
typedef enum { ACC_READ, ACC_WRITE, ACC_EXEC } AccType;
bool mem_read(CPU *c, u64 va, unsigned size, u64 *out);
bool mem_write(CPU *c, u64 va, unsigned size, u64 val);
bool mem_read128(CPU *c, u64 va, V128 *out);
bool mem_write128(CPU *c, u64 va, const V128 *val);
void *mem_host_ptr(CPU *c, u64 va, unsigned size, AccType acc);
static inline void tlb_flush_all(void) {}
