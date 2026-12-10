#include "shim/resolver.h"

#include "common/log.h"
#include "common/util.h"

#include <errno.h>
#include <inttypes.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static wtrap_table *g_traps = NULL;
static sigjmp_buf *g_recovery_jump;
static const char *g_recovery_symbol;

void trap_set_recovery(sigjmp_buf *jump)
{
    g_recovery_jump = jump;
    g_recovery_symbol = NULL;
}

void trap_clear_recovery(void)
{
    g_recovery_jump = NULL;
}

const char *trap_last_symbol(void)
{
    return g_recovery_symbol;
}

void trap_common(void);
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl trap_common\n"
    ".type trap_common,@function\n"
    "trap_common:\n\t"
    "endbr64\n\t"
    "movq %r10, %rdi\n\t"
    "jmp trap_dispatch\n\t"
    ".size trap_common, .-trap_common\n");

static void put_u64le(uint8_t *out, uint64_t value)
{
    size_t i;

    for (i = 0; i < 8; i++) {
        out[i] = (uint8_t)(value >> (i * 8));
    }
}

void trap_dispatch(uint64_t index)
{
    const wtrap_entry *entry = NULL;
    const char *dylib = "unknown";
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);

    if (g_traps != NULL && index < g_traps->count) {
        entry = &g_traps->entries[index];
    }
    if (entry == NULL) {
        fprintf(stderr, "TRAP symbol=<unknown> lib=0 index=%" PRIu64
                " caller=0x%" PRIxPTR "\n", index, caller);
        if (g_recovery_jump != NULL) {
            g_recovery_symbol = "<unknown>";
            siglongjmp(*g_recovery_jump, 1);
        }
        fflush(stderr);
        _exit(WERR_TRAP);
    }
    if (g_traps != NULL && g_traps->macho != NULL && entry->lib >= 1
        && (size_t)entry->lib <= g_traps->macho->ndylibs) {
        dylib = g_traps->macho->dylibs[entry->lib - 1];
    }
    fprintf(stderr, "TRAP symbol=%s lib=%d dylib=\"%s\" index=%" PRIu64
            " caller=0x%" PRIxPTR "\n",
            entry->symbol, entry->lib, dylib, index, caller);
    if (g_recovery_jump != NULL) {
        g_recovery_symbol = entry->symbol;
        siglongjmp(*g_recovery_jump, 1);
    }
    fflush(stderr);
    _exit(WERR_TRAP);
}

int trap_init(wtrap_table *table, size_t capacity)
{
    size_t page;
    uint64_t bytes;
    uint64_t mapped_size;
    void *region;

    if (table == NULL) {
        return WERR_BIND;
    }
    memset(table, 0, sizeof(*table));
    if (capacity == 0) {
        g_traps = table;
        return WERR_OK;
    }
    if (capacity > SIZE_MAX / WTRAP_STUB_SIZE) {
        wlog_error("phase=trap capacity=%zu detail=\"stub table overflow\"",
                   capacity);
        return WERR_BIND;
    }
    bytes = (uint64_t)capacity * WTRAP_STUB_SIZE;
    page = util_page_size();
    if (!util_u64_round_up(bytes, (uint64_t)page, &mapped_size)
        || mapped_size > (uint64_t)SIZE_MAX) {
        wlog_error("phase=trap bytes=%" PRIu64
                   " detail=\"stub region size overflow\"", bytes);
        return WERR_BIND;
    }
    table->capacity = capacity;

    region = mmap(NULL, (size_t)mapped_size,
                  PROT_READ | PROT_WRITE | PROT_EXEC,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (region == MAP_FAILED) {
        int saved = errno;

        wlog_verbose("phase=trap rwx_failed=1 errno=%d detail=\"%s\";"
                     " falling back to rw + mprotect", saved,
                     strerror(saved));
        region = mmap(NULL, (size_t)mapped_size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (region == MAP_FAILED) {
            saved = errno;
            wlog_error("phase=trap syscall=mmap size=%" PRIu64
                       " errno=%d detail=\"%s\"", mapped_size, saved,
                       strerror(saved));
            return WERR_BIND;
        }
        table->wx = false;
    } else {
        table->wx = true;
    }
    table->writable = true;
    table->entries = calloc(capacity, sizeof(wtrap_entry));
    if (table->entries == NULL) {
        wlog_error("phase=trap capacity=%zu detail=\"cannot allocate entries\"",
                   capacity);
        munmap(region, (size_t)mapped_size);
        return WERR_BIND;
    }
    table->region = region;
    table->region_size = (size_t)mapped_size;
    g_traps = table;
    wlog_verbose("phase=trap region=0x%" PRIxPTR " size=%" PRIu64
                 " capacity=%zu", (uintptr_t)region, mapped_size, capacity);
    return WERR_OK;
}

int trap_seal(wtrap_table *table)
{
    if (table == NULL) {
        return WERR_BIND;
    }
    if (table->region == NULL || table->wx) {
        return WERR_OK;
    }
    if (mprotect(table->region, table->region_size,
                 PROT_READ | PROT_EXEC) != 0) {
        int saved = errno;

        wlog_error("phase=trap syscall=mprotect size=%zu errno=%d"
                   " detail=\"%s\"", table->region_size, saved,
                   strerror(saved));
        return WERR_BIND;
    }
    table->wx = true;
    table->writable = false;
    return WERR_OK;
}

int trap_install(wtrap_table *table, const char *symbol, uint64_t *out_address)
{
    uint8_t *stub;
    uint64_t address;

    if (table == NULL || symbol == NULL || out_address == NULL
        || table->region == NULL || table->count >= table->capacity
        || !table->writable) {
        wlog_error("phase=trap detail=\"stub table is full or invalid\"");
        return WERR_BIND;
    }
    address = (uint64_t)(uintptr_t)(table->region
                                    + table->count * WTRAP_STUB_SIZE);
    stub = (uint8_t *)(uintptr_t)address;

    /*
     * movabs $index, %r10     49 BA imm64
     * movabs $trap_common, %rax 48 B8 imm64
     * jmp *%rax               FF E0
     */
    stub[0] = 0x49;
    stub[1] = 0xba;
    put_u64le(stub + 2, (uint64_t)table->count);
    stub[10] = 0x48;
    stub[11] = 0xb8;
    put_u64le(stub + 12, (uint64_t)(uintptr_t)&trap_common);
    stub[20] = 0xff;
    stub[21] = 0xe0;
    memset(stub + 22, 0x90, WTRAP_STUB_SIZE - 22);

    table->entries[table->count].symbol = symbol;
    table->entries[table->count].lib = 0;
    table->entries[table->count].address = address;
    table->count++;
    *out_address = address;
    return WERR_OK;
}

void trap_set_lib(wtrap_table *table, size_t index, int lib)
{
    if (table != NULL && index < table->count) {
        table->entries[index].lib = lib;
    }
}

void trap_set_macho(wtrap_table *table, const wmacho *macho)
{
    if (table != NULL) {
        table->macho = macho;
    }
}

void trap_free(wtrap_table *table)
{
    if (table == NULL) {
        return;
    }
    if (g_traps == table) {
        g_traps = NULL;
    }
    if (table->region != NULL && table->region_size > 0) {
        munmap(table->region, table->region_size);
    }
    free(table->entries);
    memset(table, 0, sizeof(*table));
}
