#pragma once

#include "guest_abi/memory.h"
#include "exec_guard_test_support.h"

// Leave fast mappings empty so scalar accesses use each harness's bounded store.
namespace MemoryInline {
PageEntry g_pageTable[kPageCount]{};
uintptr_t g_fullPageBias[kPageCount]{};
uintptr_t g_fullReadablePageBias[kPageCount]{};
uintptr_t g_fullWritablePageBias[kPageCount]{};
uint8_t g_heldPages[kPageCount * kWritableSubPagesPerPage]{};
const SparseWritablePageTable* g_sparseWritablePageTables[kPageCount]{};
uint8_t g_heldCoarsePages[kPageCount]{};
}
