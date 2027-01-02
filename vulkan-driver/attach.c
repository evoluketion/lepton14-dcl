/* Points one loaded library's calls at the shim by rewriting its table of imported functions.
 *
 * Some apps rewrite that table themselves, for instance to tune KGSL, and then call libc instead of us. So the
 * stubs that jump through the table are rewritten too, to jump to the shim directly. */
#include "shim.h"

#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static const struct {
    const char *name;
    void *replacement;
} hooks[] = {
    {"open", shim_open},   {"openat", shim_openat}, {"close", shim_close},
    {"ioctl", shim_ioctl}, {"mmap", shim_mmap},     {"mmap64", shim_mmap},
};

struct search {
    uintptr_t address;
    int found, count;
};

static int patch(struct dl_phdr_info *info, const ElfW(Phdr) *relro, uintptr_t slot, void *value)
{
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE), start = slot & ~(page - 1);
    uintptr_t relro_start = relro ? info->dlpi_addr + relro->p_vaddr : 0;
    int read_only = relro && slot >= relro_start && slot < relro_start + relro->p_memsz;
    if (mprotect((void *)start, page, PROT_READ | PROT_WRITE))
        return 0;
    *(void **)slot = value;
    if (read_only)
        mprotect((void *)start, page, PROT_READ);
    return 1;
}

#ifdef __aarch64__
/* Finds the 16-byte stub "adrp x16, page; ldr x17, [x16, offset]; add x16, ...; br x17" for a slot. */
static void patch_stub(struct dl_phdr_info *info, uintptr_t slot, void *value)
{
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *header = &info->dlpi_phdr[i];
        if (header->p_type != PT_LOAD || !(header->p_flags & PF_X))
            continue;
        uint32_t *code = (uint32_t *)(info->dlpi_addr + header->p_vaddr), *end = code + header->p_filesz / 4;
        for (; code + 4 <= end; code++) {
            if ((code[0] & 0x9f00001f) != 0x90000010 || (code[1] & 0xffc003ff) != 0xf9400211 || code[3] != 0xd61f0220)
                continue;
            int64_t pages = (int64_t)((uint64_t)(code[0] >> 5 & 0x7ffff) << 45) >> 43 | (code[0] >> 29 & 3);
            uintptr_t target = ((uintptr_t)code & ~(uintptr_t)4095) + pages * 4096 + (code[1] >> 10 & 0xfff) * 8;
            if (target != slot)
                continue;
            uintptr_t start = (uintptr_t)code & ~(page - 1), stop = ((uintptr_t)code + 16 + page - 1) & ~(page - 1);
            /* Stays executable throughout: other threads may be running code on this page. */
            if (mprotect((void *)start, stop - start, PROT_READ | PROT_WRITE | PROT_EXEC))
                return;
            memcpy(code + 2, &value, sizeof(value));
            code[1] = 0xd61f0220; /* br x17 */
            code[0] = 0x58000051; /* ldr x17, [pc, 8] */
            __builtin___clear_cache((char *)code, (char *)(code + 4));
            mprotect((void *)start, stop - start, PROT_READ | PROT_EXEC);
            return;
        }
    }
}
#endif

static int visit(struct dl_phdr_info *info, size_t size, void *data)
{
    struct search *search = data;
    const ElfW(Phdr) *dynamic = NULL, *relro = NULL;
    int inside = 0;
    (void)size;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *header = &info->dlpi_phdr[i];
        uintptr_t start = info->dlpi_addr + header->p_vaddr;
        if (header->p_type == PT_LOAD && search->address >= start && search->address < start + header->p_memsz)
            inside = 1;
        if (header->p_type == PT_DYNAMIC)
            dynamic = header;
        if (header->p_type == PT_GNU_RELRO)
            relro = header;
    }
    if (!inside || !dynamic)
        return 0;
    search->found = 1;
    uintptr_t tables[2] = {0}, symbols = 0, strings = 0;
    size_t sizes[2] = {0};
    for (const ElfW(Dyn) *d = (void *)(info->dlpi_addr + dynamic->p_vaddr); d->d_tag != DT_NULL; d++) {
        uintptr_t value = d->d_un.d_ptr;
        /* glibc has already made these absolute, bionic has not. */
        uintptr_t pointer = value < info->dlpi_addr ? value + info->dlpi_addr : value;
        switch (d->d_tag) {
        case DT_JMPREL: tables[0] = pointer; break;
        case DT_PLTRELSZ: sizes[0] = value; break;
        case DT_RELA: tables[1] = pointer; break;
        case DT_RELASZ: sizes[1] = value; break;
        case DT_SYMTAB: symbols = pointer; break;
        case DT_STRTAB: strings = pointer; break;
        }
    }
    for (int t = 0; t < 2; t++) {
        const ElfW(Rela) *relocation = (void *)tables[t];
        for (size_t i = 0; relocation && i < sizes[t] / sizeof(*relocation); i++) {
            uint32_t index = ELF64_R_SYM(relocation[i].r_info);
            const ElfW(Sym) *symbol = (const ElfW(Sym) *)symbols + index;
            if (!index || symbol->st_shndx != SHN_UNDEF)
                continue;
            for (size_t h = 0; h < sizeof(hooks) / sizeof(*hooks); h++)
                if (!strcmp((const char *)strings + symbol->st_name, hooks[h].name)) {
                    uintptr_t slot = info->dlpi_addr + relocation[i].r_offset;
                    search->count += patch(info, relro, slot, hooks[h].replacement);
#ifdef __aarch64__
                    patch_stub(info, slot, hooks[h].replacement);
#endif
                }
        }
    }
    return 1;
}

int shim_attach(const void *symbol)
{
    struct search search = {.address = (uintptr_t)symbol};
    dl_iterate_phdr(visit, &search);
    return search.count;
}
