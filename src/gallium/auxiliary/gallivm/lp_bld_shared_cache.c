/*
 * PROJECT:     LiberNT Mesa Gallivm Shared Shader Cache
 * LICENSE:     MIT
 * PURPOSE:     Cross-process read-only NT Section shader cache with zero-LLVM hit path
 */

#include "lp_bld_shared_cache.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/crc32.h"
#include "util/detect.h"
#include "util/hex.h"
#include "util/mesa-blake3.h"
#include "util/os_memory.h"
#include "util/os_time.h"
#include "util/u_cpu_detect.h"
#include "util/u_debug.h"
#include "util/u_memory.h"

#include "lp_bld_init.h"
#include "lp_bld_type.h"

#if DETECT_OS_WINDOWS

#include <windows.h>

#define LP_SHCACHE_MAGIC          0x4348534Cu
#define LP_SHCACHE_VERSION        1u
#define LP_SHCACHE_PAGE_SIZE      4096u
#define LP_SHCACHE_MAX_FILE_BYTES (16u * 1024u * 1024u)

#define LP_SHCACHE_KIND_DIRECT_EXEC 1u
#define LP_SHCACHE_KIND_RELOC_ELF   2u

#define LP_ELF_CLASS32 1u
#define LP_ELF_CLASS64 2u
#define LP_ELF_DATA2LSB 1u

#define LP_EM_386     3u
#define LP_EM_X86_64  62u
#define LP_EM_AARCH64 183u
#define LP_EM_RISCV   243u

#define LP_SHT_SYMTAB 2u
#define LP_SHT_STRTAB 3u
#define LP_SHT_RELA   4u
#define LP_SHT_NOBITS 8u
#define LP_SHT_REL    9u

#define LP_SHF_WRITE     0x1u
#define LP_SHF_ALLOC     0x2u
#define LP_SHF_EXECINSTR 0x4u

#define LP_SHN_UNDEF     0u
#define LP_SHN_LORESERVE 0xff00u

/* x86_64 relocations */
#define LP_R_X86_64_NONE  0u
#define LP_R_X86_64_64    1u
#define LP_R_X86_64_PC32  2u
#define LP_R_X86_64_PLT32 4u
#define LP_R_X86_64_32    10u
#define LP_R_X86_64_32S   11u
#define LP_R_X86_64_PC64  24u

/* i386 relocations */
#define LP_R_386_NONE  0u
#define LP_R_386_32    1u
#define LP_R_386_PC32  2u
#define LP_R_386_PLT32 4u

/* AArch64 relocations */
#define LP_R_AARCH64_NONE                0u
#define LP_R_AARCH64_ABS64               257u
#define LP_R_AARCH64_PREL32              261u
#define LP_R_AARCH64_ADR_PREL_PG_HI21    275u
#define LP_R_AARCH64_ADD_ABS_LO12_NC     277u
#define LP_R_AARCH64_LDST8_ABS_LO12_NC   278u
#define LP_R_AARCH64_JUMP26              282u
#define LP_R_AARCH64_CALL26              283u
#define LP_R_AARCH64_LDST16_ABS_LO12_NC  284u
#define LP_R_AARCH64_LDST32_ABS_LO12_NC  285u
#define LP_R_AARCH64_LDST64_ABS_LO12_NC  286u
#define LP_R_AARCH64_LDST128_ABS_LO12_NC 299u

/* RISC-V relocations */
#define LP_R_RISCV_NONE        0u
#define LP_R_RISCV_64          2u
#define LP_R_RISCV_BRANCH      16u
#define LP_R_RISCV_JAL         17u
#define LP_R_RISCV_CALL        18u
#define LP_R_RISCV_CALL_PLT    19u
#define LP_R_RISCV_PCREL_HI20  23u
#define LP_R_RISCV_PCREL_LO12_I 24u
#define LP_R_RISCV_PCREL_LO12_S 25u
#define LP_R_RISCV_RELAX       51u

struct lp_elf64_ehdr {
   uint8_t  e_ident[16];
   uint16_t e_type;
   uint16_t e_machine;
   uint32_t e_version;
   uint64_t e_entry;
   uint64_t e_phoff;
   uint64_t e_shoff;
   uint32_t e_flags;
   uint16_t e_ehsize;
   uint16_t e_phentsize;
   uint16_t e_phnum;
   uint16_t e_shentsize;
   uint16_t e_shnum;
   uint16_t e_shstrndx;
};

struct lp_elf64_shdr {
   uint32_t sh_name;
   uint32_t sh_type;
   uint64_t sh_flags;
   uint64_t sh_addr;
   uint64_t sh_offset;
   uint64_t sh_size;
   uint32_t sh_link;
   uint32_t sh_info;
   uint64_t sh_addralign;
   uint64_t sh_entsize;
};

struct lp_elf64_sym {
   uint32_t st_name;
   uint8_t  st_info;
   uint8_t  st_other;
   uint16_t st_shndx;
   uint64_t st_value;
   uint64_t st_size;
};

struct lp_elf64_rela {
   uint64_t r_offset;
   uint64_t r_info;
   int64_t  r_addend;
};

struct lp_elf32_ehdr {
   uint8_t  e_ident[16];
   uint16_t e_type;
   uint16_t e_machine;
   uint32_t e_version;
   uint32_t e_entry;
   uint32_t e_phoff;
   uint32_t e_shoff;
   uint32_t e_flags;
   uint16_t e_ehsize;
   uint16_t e_phentsize;
   uint16_t e_phnum;
   uint16_t e_shentsize;
   uint16_t e_shnum;
   uint16_t e_shstrndx;
};

struct lp_elf32_shdr {
   uint32_t sh_name;
   uint32_t sh_type;
   uint32_t sh_flags;
   uint32_t sh_addr;
   uint32_t sh_offset;
   uint32_t sh_size;
   uint32_t sh_link;
   uint32_t sh_info;
   uint32_t sh_addralign;
   uint32_t sh_entsize;
};

struct lp_elf32_sym {
   uint32_t st_name;
   uint32_t st_value;
   uint32_t st_size;
   uint8_t  st_info;
   uint8_t  st_other;
   uint16_t st_shndx;
};

struct lp_elf32_rel {
   uint32_t r_offset;
   uint32_t r_info;
};

struct lp_elf32_rela {
   uint32_t r_offset;
   uint32_t r_info;
   int32_t  r_addend;
};

struct lp_shcache_header {
   uint32_t magic;
   uint32_t version;
   uint32_t kind;
   uint32_t machine;
   uint8_t  key[32];
   uint32_t num_entries;
   uint32_t payload_offset;
   uint32_t payload_size;
   uint32_t payload_crc32;
   uint32_t entry_offsets[LP_SHARED_CACHE_MAX_ENTRIES];
   uint32_t entry_sym_idx[LP_SHARED_CACHE_MAX_ENTRIES];
};

struct lp_shared_cache {
   WCHAR system_dir[MAX_PATH];
   WCHAR user_dir[MAX_PATH];
   bool has_system_dir;
   bool has_user_dir;
   uint8_t driver_key[BLAKE3_KEY_LEN];
   uint32_t machine;
   volatile LONG temp_seq;
   volatile LONG stat_hits_direct;
   volatile LONG stat_hits_reloc;
   volatile LONG stat_misses;
   volatile LONG stat_stores_direct;
   volatile LONG stat_stores_reloc;
   bool show_stats;
};

struct lp_shared_code {
   void *mapping;
   size_t size;
   bool is_section_view;
};

struct lp_elf_section_view {
   uint32_t type;
   uint64_t flags;
   uint64_t offset;
   uint64_t size;
   uint32_t link;
   uint32_t info;
   uint64_t addralign;
   uint64_t entsize;
   const char *name;
};

struct lp_elf_sym_view {
   const char *name;
   uint16_t shndx;
   uint64_t value;
};

struct lp_elf_reloc_view {
   uint64_t offset;
   uint32_t sym_idx;
   uint32_t type;
   int64_t  addend;
   bool     has_explicit_addend;
};

struct lp_elf_parsed {
   const uint8_t *data;
   size_t size;
   bool is64;
   uint32_t machine;
   uint32_t shnum;
   struct lp_elf_section_view *sections;
   uint32_t symtab_idx;
   uint32_t num_syms;
   struct lp_elf_sym_view *syms;
};

static uint32_t
lp_current_elf_machine(void)
{
#if DETECT_ARCH_X86_64
   return LP_EM_X86_64;
#elif DETECT_ARCH_X86
   return LP_EM_386;
#elif DETECT_ARCH_AARCH64
   return LP_EM_AARCH64;
#elif DETECT_ARCH_RISCV64
   return LP_EM_RISCV;
#else
   return 0;
#endif
}

static size_t
lp_align_up(size_t value, size_t align)
{
   if (align <= 1)
      return value;
   return (value + align - 1) & ~(align - 1);
}

static bool
lp_ensure_dir_tree_w(const WCHAR *path)
{
   WCHAR buf[MAX_PATH];
   size_t len = wcslen(path);

   if (len == 0 || len >= MAX_PATH)
      return false;

   memcpy(buf, path, (len + 1) * sizeof(WCHAR));
   for (size_t i = 0; i < len; ++i) {
      if (buf[i] == L'/' || buf[i] == L'\\') {
         if (i == 0 || (i == 2 && buf[1] == L':'))
            continue;
         WCHAR saved = buf[i];
         buf[i] = L'\0';
         CreateDirectoryW(buf, NULL);
         buf[i] = saved;
      }
   }
   if (!CreateDirectoryW(buf, NULL)) {
      DWORD err = GetLastError();
      if (err != ERROR_ALREADY_EXISTS) {
         DWORD attrs = GetFileAttributesW(buf);
         if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
            return false;
      }
   }
   return true;
}

static char *
lp_shared_coro_malloc(int size)
{
   return (char *)os_malloc_aligned((size_t)size, 4096);
}

static void
lp_shared_coro_free(char *ptr)
{
   os_free_aligned(ptr);
}

static void *
lp_shared_resolve_external(const char *name)
{
   if (!name || !name[0])
      return NULL;

   /* Strip leading underscore emitted by i386 C calling convention when needed. */
   const char *canonical = name;
   if (sizeof(void *) == 4 && canonical[0] == '_')
      canonical++;

   if (strcmp(canonical, "debug_printf") == 0)
      return (void *)debug_printf;
   if (strcmp(canonical, "get_time_hook") == 0 ||
       strcmp(canonical, "os_time_get_nano") == 0)
      return (void *)os_time_get_nano;
   if (strcmp(canonical, "coro_malloc") == 0)
      return (void *)lp_shared_coro_malloc;
   if (strcmp(canonical, "coro_free") == 0)
      return (void *)lp_shared_coro_free;

   if (strcmp(canonical, "memcpy") == 0)
      return (void *)memcpy;
   if (strcmp(canonical, "memset") == 0)
      return (void *)memset;
   if (strcmp(canonical, "memmove") == 0)
      return (void *)memmove;
   if (strcmp(canonical, "memcmp") == 0)
      return (void *)memcmp;

   if (strcmp(canonical, "sinf") == 0) return (void *)(float (*)(float))sinf;
   if (strcmp(canonical, "cosf") == 0) return (void *)(float (*)(float))cosf;
   if (strcmp(canonical, "tanf") == 0) return (void *)(float (*)(float))tanf;
   if (strcmp(canonical, "asinf") == 0) return (void *)(float (*)(float))asinf;
   if (strcmp(canonical, "acosf") == 0) return (void *)(float (*)(float))acosf;
   if (strcmp(canonical, "atanf") == 0) return (void *)(float (*)(float))atanf;
   if (strcmp(canonical, "atan2f") == 0) return (void *)(float (*)(float, float))atan2f;
   if (strcmp(canonical, "expf") == 0) return (void *)(float (*)(float))expf;
   if (strcmp(canonical, "exp2f") == 0) return (void *)(float (*)(float))exp2f;
   if (strcmp(canonical, "logf") == 0) return (void *)(float (*)(float))logf;
   if (strcmp(canonical, "log2f") == 0) return (void *)(float (*)(float))log2f;
   if (strcmp(canonical, "powf") == 0) return (void *)(float (*)(float, float))powf;
   if (strcmp(canonical, "floorf") == 0) return (void *)(float (*)(float))floorf;
   if (strcmp(canonical, "ceilf") == 0) return (void *)(float (*)(float))ceilf;
   if (strcmp(canonical, "truncf") == 0) return (void *)(float (*)(float))truncf;
   if (strcmp(canonical, "roundf") == 0) return (void *)(float (*)(float))roundf;
   if (strcmp(canonical, "fmodf") == 0) return (void *)(float (*)(float, float))fmodf;
   if (strcmp(canonical, "sqrtf") == 0) return (void *)(float (*)(float))sqrtf;
   if (strcmp(canonical, "ldexpf") == 0) return (void *)(float (*)(float, int))ldexpf;

   if (strcmp(canonical, "sin") == 0) return (void *)(double (*)(double))sin;
   if (strcmp(canonical, "cos") == 0) return (void *)(double (*)(double))cos;
   if (strcmp(canonical, "tan") == 0) return (void *)(double (*)(double))tan;
   if (strcmp(canonical, "pow") == 0) return (void *)(double (*)(double, double))pow;
   if (strcmp(canonical, "exp") == 0) return (void *)(double (*)(double))exp;
   if (strcmp(canonical, "exp2") == 0) return (void *)(double (*)(double))exp2;
   if (strcmp(canonical, "log") == 0) return (void *)(double (*)(double))log;
   if (strcmp(canonical, "log2") == 0) return (void *)(double (*)(double))log2;
   if (strcmp(canonical, "floor") == 0) return (void *)(double (*)(double))floor;
   if (strcmp(canonical, "ceil") == 0) return (void *)(double (*)(double))ceil;
   if (strcmp(canonical, "trunc") == 0) return (void *)(double (*)(double))trunc;
   if (strcmp(canonical, "round") == 0) return (void *)(double (*)(double))round;
   if (strcmp(canonical, "fmod") == 0) return (void *)(double (*)(double, double))fmod;
   if (strcmp(canonical, "sqrt") == 0) return (void *)(double (*)(double))sqrt;

   if (sizeof(void *) == 8 &&
       (strcmp(name, "___chkstk_ms") == 0 || strcmp(name, "__chkstk") == 0)) {
      HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
      if (ntdll)
         return (void *)GetProcAddress(ntdll, "__chkstk");
   }

   return NULL;
}

static void
lp_elf_free(struct lp_elf_parsed *elf)
{
   free(elf->sections);
   free(elf->syms);
   memset(elf, 0, sizeof(*elf));
}

static bool
lp_elf_parse(const void *raw, size_t size, uint32_t expected_machine,
             struct lp_elf_parsed *out)
{
   memset(out, 0, sizeof(*out));
   if (!raw || size < 64)
      return false;

   const uint8_t *data = (const uint8_t *)raw;
   if (data[0] != 0x7fu || data[1] != 'E' || data[2] != 'L' || data[3] != 'F')
      return false;
   if (data[5] != LP_ELF_DATA2LSB)
      return false;

   bool is64 = (sizeof(void *) == 8);
   if (data[4] != (is64 ? LP_ELF_CLASS64 : LP_ELF_CLASS32))
      return false;

   uint64_t shoff = 0;
   uint16_t shentsize = 0, shnum = 0, shstrndx = 0, machine = 0;
   if (is64) {
      if (size < sizeof(struct lp_elf64_ehdr))
         return false;
      struct lp_elf64_ehdr eh;
      memcpy(&eh, data, sizeof(eh));
      machine = eh.e_machine;
      shoff = eh.e_shoff;
      shentsize = eh.e_shentsize;
      shnum = eh.e_shnum;
      shstrndx = eh.e_shstrndx;
      if (shentsize < sizeof(struct lp_elf64_shdr))
         return false;
   } else {
      if (size < sizeof(struct lp_elf32_ehdr))
         return false;
      struct lp_elf32_ehdr eh;
      memcpy(&eh, data, sizeof(eh));
      machine = eh.e_machine;
      shoff = eh.e_shoff;
      shentsize = eh.e_shentsize;
      shnum = eh.e_shnum;
      shstrndx = eh.e_shstrndx;
      if (shentsize < sizeof(struct lp_elf32_shdr))
         return false;
   }

   if (machine != expected_machine || shnum == 0 || shnum > 4096 || shstrndx >= shnum)
      return false;
   if (shoff > size || (uint64_t)shnum * shentsize > size - shoff)
      return false;

   out->data = data;
   out->size = size;
   out->is64 = is64;
   out->machine = machine;
   out->shnum = shnum;
   out->sections = (struct lp_elf_section_view *)calloc(shnum, sizeof(*out->sections));
   if (!out->sections)
      return false;

   for (uint32_t i = 0; i < shnum; ++i) {
      const uint8_t *sp = data + shoff + (size_t)i * shentsize;
      struct lp_elf_section_view *sv = &out->sections[i];
      if (is64) {
         struct lp_elf64_shdr sh;
         memcpy(&sh, sp, sizeof(sh));
         sv->type = sh.sh_type;
         sv->flags = sh.sh_flags;
         sv->offset = sh.sh_offset;
         sv->size = sh.sh_size;
         sv->link = sh.sh_link;
         sv->info = sh.sh_info;
         sv->addralign = sh.sh_addralign;
         sv->entsize = sh.sh_entsize;
         sv->name = (const char *)(uintptr_t)sh.sh_name;
      } else {
         struct lp_elf32_shdr sh;
         memcpy(&sh, sp, sizeof(sh));
         sv->type = sh.sh_type;
         sv->flags = sh.sh_flags;
         sv->offset = sh.sh_offset;
         sv->size = sh.sh_size;
         sv->link = sh.sh_link;
         sv->info = sh.sh_info;
         sv->addralign = sh.sh_addralign;
         sv->entsize = sh.sh_entsize;
         sv->name = (const char *)(uintptr_t)sh.sh_name;
      }
      if (sv->type != LP_SHT_NOBITS && (sv->offset > size || sv->size > size - sv->offset))
         goto fail;
   }

   struct lp_elf_section_view *shstr = &out->sections[shstrndx];
   if (shstr->type != LP_SHT_STRTAB || shstr->size == 0)
      goto fail;
   const char *shstr_data = (const char *)(data + shstr->offset);
   if (shstr_data[shstr->size - 1] != '\0')
      goto fail;

   out->symtab_idx = UINT32_MAX;
   for (uint32_t i = 0; i < shnum; ++i) {
      uint32_t name_off = (uint32_t)(uintptr_t)out->sections[i].name;
      if (name_off >= shstr->size)
         goto fail;
      out->sections[i].name = shstr_data + name_off;
      if (out->sections[i].type == LP_SHT_SYMTAB)
         out->symtab_idx = i;
   }

   if (out->symtab_idx == UINT32_MAX)
      goto fail;

   struct lp_elf_section_view *symsec = &out->sections[out->symtab_idx];
   if (symsec->link >= shnum || out->sections[symsec->link].type != LP_SHT_STRTAB)
      goto fail;
   struct lp_elf_section_view *strsec = &out->sections[symsec->link];
   if (strsec->size == 0)
      goto fail;
   const char *str_data = (const char *)(data + strsec->offset);
   if (str_data[strsec->size - 1] != '\0')
      goto fail;

   size_t sym_stride = is64 ? sizeof(struct lp_elf64_sym) : sizeof(struct lp_elf32_sym);
   if (symsec->entsize < sym_stride || (symsec->size % symsec->entsize) != 0)
      goto fail;
   uint64_t num_syms = symsec->size / symsec->entsize;
   if (num_syms == 0 || num_syms > 65536)
      goto fail;

   out->num_syms = (uint32_t)num_syms;
   out->syms = (struct lp_elf_sym_view *)calloc(out->num_syms, sizeof(*out->syms));
   if (!out->syms)
      goto fail;

   for (uint32_t i = 0; i < out->num_syms; ++i) {
      const uint8_t *p = data + symsec->offset + (size_t)i * symsec->entsize;
      uint32_t name_off = 0;
      if (is64) {
         struct lp_elf64_sym sym;
         memcpy(&sym, p, sizeof(sym));
         name_off = sym.st_name;
         out->syms[i].shndx = sym.st_shndx;
         out->syms[i].value = sym.st_value;
      } else {
         struct lp_elf32_sym sym;
         memcpy(&sym, p, sizeof(sym));
         name_off = sym.st_name;
         out->syms[i].shndx = sym.st_shndx;
         out->syms[i].value = sym.st_value;
      }
      if (name_off >= strsec->size)
         goto fail;
      out->syms[i].name = str_data + name_off;
   }

   return true;

fail:
   lp_elf_free(out);
   return false;
}

static bool
lp_elf_section_is_included(const struct lp_elf_section_view *sv)
{
   if (!(sv->flags & LP_SHF_ALLOC) || sv->size == 0)
      return false;
   if (strcmp(sv->name, ".eh_frame") == 0 ||
       strcmp(sv->name, ".pdata") == 0 ||
       strcmp(sv->name, ".xdata") == 0)
      return false;
   return true;
}

static bool
lp_elf_read_reloc(const struct lp_elf_parsed *elf,
                  const struct lp_elf_section_view *rsec,
                  uint32_t index,
                  struct lp_elf_reloc_view *out)
{
   const uint8_t *p = elf->data + rsec->offset + (size_t)index * rsec->entsize;
   if (elf->is64) {
      if (rsec->type != LP_SHT_RELA || rsec->entsize < sizeof(struct lp_elf64_rela))
         return false;
      struct lp_elf64_rela r;
      memcpy(&r, p, sizeof(r));
      out->offset = r.r_offset;
      out->sym_idx = (uint32_t)(r.r_info >> 32);
      out->type = (uint32_t)(r.r_info & 0xffffffffu);
      out->addend = r.r_addend;
      out->has_explicit_addend = true;
      return true;
   } else if (rsec->type == LP_SHT_RELA) {
      if (rsec->entsize < sizeof(struct lp_elf32_rela))
         return false;
      struct lp_elf32_rela r;
      memcpy(&r, p, sizeof(r));
      out->offset = r.r_offset;
      out->sym_idx = r.r_info >> 8;
      out->type = r.r_info & 0xffu;
      out->addend = r.r_addend;
      out->has_explicit_addend = true;
      return true;
   } else if (rsec->type == LP_SHT_REL) {
      if (rsec->entsize < sizeof(struct lp_elf32_rel))
         return false;
      struct lp_elf32_rel r;
      memcpy(&r, p, sizeof(r));
      out->offset = r.r_offset;
      out->sym_idx = r.r_info >> 8;
      out->type = r.r_info & 0xffu;
      out->addend = 0;
      out->has_explicit_addend = false;
      return true;
   }
   return false;
}

static size_t
lp_veneer_size(uint32_t machine)
{
   switch (machine) {
   case LP_EM_X86_64:  return 16;
   case LP_EM_AARCH64: return 16;
   case LP_EM_RISCV:   return 16;
   default:            return 0;
   }
}

static void
lp_write_veneer(uint32_t machine, uint8_t *dst, uintptr_t target)
{
   if (machine == LP_EM_X86_64) {
      static const uint8_t stub[6] = { 0xff, 0x25, 0x00, 0x00, 0x00, 0x00 };
      uint64_t addr64 = (uint64_t)target;
      memcpy(dst, stub, 6);
      memcpy(dst + 6, &addr64, 8);
      dst[14] = 0x90;
      dst[15] = 0x90;
   } else if (machine == LP_EM_AARCH64) {
      uint32_t insn0 = 0x58000050u; /* ldr x16, #8 */
      uint32_t insn1 = 0xd61f0200u; /* br x16 */
      uint64_t addr64 = (uint64_t)target;
      memcpy(dst + 0, &insn0, 4);
      memcpy(dst + 4, &insn1, 4);
      memcpy(dst + 8, &addr64, 8);
   } else if (machine == LP_EM_RISCV) {
      uint32_t insn0 = 0x00000317u; /* auipc t1, 0 */
      uint32_t insn1 = 0x00c33303u; /* ld t1, 12(t1) */
      uint32_t insn2 = 0x00030067u; /* jr t1 */
      uint64_t addr64 = (uint64_t)target;
      memcpy(dst + 0, &insn0, 4);
      memcpy(dst + 4, &insn1, 4);
      memcpy(dst + 8, &insn2, 4);
      memcpy(dst + 12, &addr64, 4); /* unreachable fallback; riscv veneer uses 20 bytes if needed */
   }
}

static bool
lp_apply_reloc(uint32_t machine, uint8_t *image, size_t image_size,
               uintptr_t runtime_base, size_t patch_off,
               uint32_t rtype, uintptr_t S, int64_t A, bool explicit_addend,
               bool *out_requires_runtime_reloc)
{
   uintptr_t P = runtime_base + patch_off;

   if (machine == LP_EM_X86_64) {
      switch (rtype) {
      case LP_R_X86_64_NONE:
         return true;
      case LP_R_X86_64_PC32:
      case LP_R_X86_64_PLT32: {
         if (patch_off + 4 > image_size)
            return false;
         int64_t val = (int64_t)(S - P) + A;
         if (val < INT32_MIN || val > INT32_MAX)
            return false;
         int32_t v32 = (int32_t)val;
         memcpy(image + patch_off, &v32, 4);
         return true;
      }
      case LP_R_X86_64_PC64: {
         if (patch_off + 8 > image_size)
            return false;
         int64_t val = (int64_t)(S - P) + A;
         memcpy(image + patch_off, &val, 8);
         return true;
      }
      case LP_R_X86_64_64: {
         *out_requires_runtime_reloc = true;
         if (patch_off + 8 > image_size)
            return false;
         uint64_t val = (uint64_t)S + (uint64_t)A;
         memcpy(image + patch_off, &val, 8);
         return true;
      }
      case LP_R_X86_64_32: {
         *out_requires_runtime_reloc = true;
         if (patch_off + 4 > image_size)
            return false;
         uint64_t val = (uint64_t)S + (uint64_t)A;
         if (val > UINT32_MAX)
            return false;
         uint32_t v32 = (uint32_t)val;
         memcpy(image + patch_off, &v32, 4);
         return true;
      }
      case LP_R_X86_64_32S: {
         *out_requires_runtime_reloc = true;
         if (patch_off + 4 > image_size)
            return false;
         int64_t val = (int64_t)S + A;
         if (val < INT32_MIN || val > INT32_MAX)
            return false;
         int32_t v32 = (int32_t)val;
         memcpy(image + patch_off, &v32, 4);
         return true;
      }
      default:
         return false;
      }
   } else if (machine == LP_EM_386) {
      if (rtype == LP_R_386_NONE)
         return true;
      if (patch_off + 4 > image_size)
         return false;
      int64_t addend = A;
      if (!explicit_addend) {
         int32_t cur = 0;
         memcpy(&cur, image + patch_off, 4);
         addend = cur;
      }
      if (rtype == LP_R_386_PC32 || rtype == LP_R_386_PLT32) {
         uint32_t v32 = (uint32_t)((int64_t)S + addend - (int64_t)P);
         memcpy(image + patch_off, &v32, 4);
         return true;
      }
      if (rtype == LP_R_386_32) {
         *out_requires_runtime_reloc = true;
         uint32_t v32 = (uint32_t)((int64_t)S + addend);
         memcpy(image + patch_off, &v32, 4);
         return true;
      }
      return false;
   } else if (machine == LP_EM_AARCH64) {
      switch (rtype) {
      case LP_R_AARCH64_NONE:
         return true;
      case LP_R_AARCH64_ABS64: {
         *out_requires_runtime_reloc = true;
         if (patch_off + 8 > image_size)
            return false;
         uint64_t val = (uint64_t)S + (uint64_t)A;
         memcpy(image + patch_off, &val, 8);
         return true;
      }
      case LP_R_AARCH64_PREL32: {
         if (patch_off + 4 > image_size)
            return false;
         int64_t val = (int64_t)(S - P) + A;
         if (val < INT32_MIN || val > INT32_MAX)
            return false;
         int32_t v32 = (int32_t)val;
         memcpy(image + patch_off, &v32, 4);
         return true;
      }
      case LP_R_AARCH64_ADR_PREL_PG_HI21: {
         if (patch_off + 4 > image_size)
            return false;
         uint64_t target_pg = ((uint64_t)S + (uint64_t)A) & ~4095ULL;
         uint64_t pc_pg = (uint64_t)P & ~4095ULL;
         int64_t delta_pg = (int64_t)(target_pg - pc_pg) >> 12;
         if (delta_pg < -(1LL << 20) || delta_pg >= (1LL << 20))
            return false;
         uint32_t insn = 0;
         memcpy(&insn, image + patch_off, 4);
         uint32_t udelta_pg = (uint32_t)delta_pg;
         uint32_t immlo = (udelta_pg & 0x3u) << 29;
         uint32_t immhi = ((udelta_pg >> 2) & 0x7ffffu) << 5;
         insn = (insn & ~((0x3u << 29) | (0x7ffffu << 5))) | immlo | immhi;
         memcpy(image + patch_off, &insn, 4);
         return true;
      }
      case LP_R_AARCH64_ADD_ABS_LO12_NC:
      case LP_R_AARCH64_LDST8_ABS_LO12_NC:
      case LP_R_AARCH64_LDST16_ABS_LO12_NC:
      case LP_R_AARCH64_LDST32_ABS_LO12_NC:
      case LP_R_AARCH64_LDST64_ABS_LO12_NC:
      case LP_R_AARCH64_LDST128_ABS_LO12_NC: {
         if (patch_off + 4 > image_size)
            return false;
         unsigned shift = 0;
         if (rtype == LP_R_AARCH64_LDST16_ABS_LO12_NC) shift = 1;
         else if (rtype == LP_R_AARCH64_LDST32_ABS_LO12_NC) shift = 2;
         else if (rtype == LP_R_AARCH64_LDST64_ABS_LO12_NC) shift = 3;
         else if (rtype == LP_R_AARCH64_LDST128_ABS_LO12_NC) shift = 4;
         uint32_t imm12 = (uint32_t)((((uint64_t)S + (uint64_t)A) & 0xfffu) >> shift);
         uint32_t insn = 0;
         memcpy(&insn, image + patch_off, 4);
         insn = (insn & ~(0xfffu << 10)) | (imm12 << 10);
         memcpy(image + patch_off, &insn, 4);
         return true;
      }
      case LP_R_AARCH64_JUMP26:
      case LP_R_AARCH64_CALL26: {
         if (patch_off + 4 > image_size)
            return false;
         int64_t delta = (int64_t)(S - P) + A;
         if ((delta & 3) != 0 || delta < -(1LL << 27) || delta >= (1LL << 27))
            return false;
         uint32_t insn = 0;
         memcpy(&insn, image + patch_off, 4);
         insn = (insn & ~0x03ffffffu) | (((uint32_t)delta >> 2) & 0x03ffffffu);
         memcpy(image + patch_off, &insn, 4);
         return true;
      }
      default:
         return false;
      }
   } else if (machine == LP_EM_RISCV) {
      switch (rtype) {
      case LP_R_RISCV_NONE:
      case LP_R_RISCV_RELAX:
         return true;
      case LP_R_RISCV_64: {
         *out_requires_runtime_reloc = true;
         if (patch_off + 8 > image_size)
            return false;
         uint64_t val = (uint64_t)S + (uint64_t)A;
         memcpy(image + patch_off, &val, 8);
         return true;
      }
      case LP_R_RISCV_CALL:
      case LP_R_RISCV_CALL_PLT: {
         if (patch_off + 8 > image_size)
            return false;
         int64_t delta = (int64_t)(S - P) + A;
         if (delta < -(1LL << 31) || delta >= (1LL << 31))
            return false;
         uint32_t hi = (uint32_t)((delta + 0x800) & ~0xfffLL);
         uint32_t lo = (uint32_t)(delta - (int32_t)hi);
         uint32_t i0 = 0, i1 = 0;
         memcpy(&i0, image + patch_off, 4);
         memcpy(&i1, image + patch_off + 4, 4);
         i0 = (i0 & 0xfffu) | (hi & ~0xfffu);
         i1 = (i1 & 0x000fffffu) | ((lo & 0xfffu) << 20);
         memcpy(image + patch_off, &i0, 4);
         memcpy(image + patch_off + 4, &i1, 4);
         return true;
      }
      default:
         return false;
      }
   }
   return false;
}

/*
 * Attempts to link an ELF relocatable object into either:
 *   - pic_only=true: a 100% position-independent image (runtime_base=0) with
 *     zero external symbols and zero base-dependent relocations.
 *   - pic_only=false: a runtime-relocated image at runtime_base, resolving
 *     allowlisted external symbols (using veneers on 64-bit targets).
 */
static bool
lp_elf_link(const struct lp_elf_parsed *elf,
            bool pic_only,
            uint8_t **out_image,
            size_t *out_image_size,
            bool *out_need_runtime_reloc,
            unsigned num_entries,
            const uint32_t entry_sym_idx[LP_SHARED_CACHE_MAX_ENTRIES],
            uint32_t out_entry_offsets[LP_SHARED_CACHE_MAX_ENTRIES])
{
   *out_image = NULL;
   *out_image_size = 0;
   if (out_need_runtime_reloc)
      *out_need_runtime_reloc = false;

   if (num_entries == 0 || num_entries > LP_SHARED_CACHE_MAX_ENTRIES)
      return false;

   size_t *sec_off = (size_t *)calloc(elf->shnum, sizeof(size_t));
   bool *sec_inc = (bool *)calloc(elf->shnum, sizeof(bool));
   uint32_t *ext_sym_list = NULL;
   void **ext_sym_addr = NULL;
   size_t *ext_veneer_off = NULL;
   uint32_t ext_count = 0;
   size_t veneer_stride = lp_veneer_size(elf->machine);
   bool has_external = false;
   bool requires_runtime = false;
   if (!sec_off || !sec_inc) {
      free(sec_off);
      free(sec_inc);
      return false;
   }

   size_t total = 0;
   for (uint32_t i = 0; i < elf->shnum; ++i) {
      const struct lp_elf_section_view *sv = &elf->sections[i];
      if (!lp_elf_section_is_included(sv))
         continue;
      /* Unreferenced mutable globals stay out; a reference to one fails below */
      if (sv->flags & LP_SHF_WRITE)
         continue;
      size_t align = (size_t)sv->addralign;
      if (align < 16) align = 16;
      if (align > LP_SHCACHE_PAGE_SIZE) align = LP_SHCACHE_PAGE_SIZE;
      total = lp_align_up(total, align);
      sec_off[i] = total;
      sec_inc[i] = true;
      if (sv->size > LP_SHCACHE_MAX_FILE_BYTES || total > LP_SHCACHE_MAX_FILE_BYTES - (size_t)sv->size)
         goto fail;
      total += (size_t)sv->size;
   }
   if (total == 0)
      goto fail;

   for (uint32_t i = 0; i < elf->shnum; ++i) {
      const struct lp_elf_section_view *rsec = &elf->sections[i];
      if (rsec->type != LP_SHT_RELA && rsec->type != LP_SHT_REL)
         continue;
      if (rsec->info >= elf->shnum || !sec_inc[rsec->info])
         continue;
      if (rsec->entsize == 0 || (rsec->size % rsec->entsize) != 0)
         goto fail;
      uint32_t count = (uint32_t)(rsec->size / rsec->entsize);
      for (uint32_t r = 0; r < count; ++r) {
         struct lp_elf_reloc_view rv;
         if (!lp_elf_read_reloc(elf, rsec, r, &rv))
            goto fail;
         if (rv.sym_idx >= elf->num_syms)
            goto fail;
         const struct lp_elf_sym_view *sym = &elf->syms[rv.sym_idx];
         if (sym->shndx == LP_SHN_UNDEF) {
            has_external = true;
            if (pic_only) {
               if (out_need_runtime_reloc)
                  *out_need_runtime_reloc = true;
               goto fail;
            }
            bool seen = false;
            for (uint32_t k = 0; k < ext_count; ++k) {
               if (ext_sym_list[k] == rv.sym_idx) {
                  seen = true;
                  break;
               }
            }
            if (!seen) {
               void *addr = lp_shared_resolve_external(sym->name);
               if (!addr)
                  goto fail;
               uint32_t *nl = (uint32_t *)realloc(ext_sym_list, (ext_count + 1) * sizeof(*nl));
               void **na = (void **)realloc(ext_sym_addr, (ext_count + 1) * sizeof(*na));
               size_t *nv = (size_t *)realloc(ext_veneer_off, (ext_count + 1) * sizeof(*nv));
               if (!nl || !na || !nv) {
                  free(nl ? nl : ext_sym_list);
                  free(na ? na : ext_sym_addr);
                  free(nv ? nv : ext_veneer_off);
                  ext_sym_list = NULL;
                  ext_sym_addr = NULL;
                  ext_veneer_off = NULL;
                  goto fail;
               }
               ext_sym_list = nl;
               ext_sym_addr = na;
               ext_veneer_off = nv;
               ext_sym_list[ext_count] = rv.sym_idx;
               ext_sym_addr[ext_count] = addr;
               ext_veneer_off[ext_count] = 0;
               ext_count++;
            }
         } else if (sym->shndx >= elf->shnum || !sec_inc[sym->shndx]) {
            goto fail;
         }
      }
   }

   size_t veneer_base = lp_align_up(total, 16);
   size_t alloc_size = total;
   if (!pic_only && ext_count > 0 && veneer_stride > 0) {
      if (elf->machine == LP_EM_RISCV)
         goto fail; /* RISCV external veneer requires 20 bytes; fall back cleanly. */
      alloc_size = veneer_base + (size_t)ext_count * veneer_stride;
   }
   alloc_size = lp_align_up(alloc_size, LP_SHCACHE_PAGE_SIZE);

   uint8_t *image = NULL;
   if (pic_only) {
      image = (uint8_t *)calloc(1, alloc_size);
   } else {
      image = (uint8_t *)VirtualAlloc(NULL, alloc_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
   }
   if (!image)
      goto fail;

   for (uint32_t i = 0; i < elf->shnum; ++i) {
      if (!sec_inc[i])
         continue;
      const struct lp_elf_section_view *sv = &elf->sections[i];
      if (sv->type != LP_SHT_NOBITS)
         memcpy(image + sec_off[i], elf->data + sv->offset, (size_t)sv->size);
   }

   uintptr_t runtime_base = pic_only ? 0 : (uintptr_t)image;
   if (!pic_only && ext_count > 0 && veneer_stride > 0) {
      for (uint32_t k = 0; k < ext_count; ++k) {
         ext_veneer_off[k] = veneer_base + (size_t)k * veneer_stride;
         lp_write_veneer(elf->machine, image + ext_veneer_off[k], (uintptr_t)ext_sym_addr[k]);
      }
   }

   for (uint32_t i = 0; i < elf->shnum; ++i) {
      const struct lp_elf_section_view *rsec = &elf->sections[i];
      if (rsec->type != LP_SHT_RELA && rsec->type != LP_SHT_REL)
         continue;
      if (rsec->info >= elf->shnum || !sec_inc[rsec->info])
         continue;
      uint32_t count = (uint32_t)(rsec->size / rsec->entsize);
      for (uint32_t r = 0; r < count; ++r) {
         struct lp_elf_reloc_view rv;
         if (!lp_elf_read_reloc(elf, rsec, r, &rv))
            goto fail_image;
         if (rv.offset >= elf->sections[rsec->info].size)
            goto fail_image;
         size_t patch_off = sec_off[rsec->info] + (size_t)rv.offset;
         const struct lp_elf_sym_view *sym = &elf->syms[rv.sym_idx];
         uintptr_t S = 0;
         if (sym->shndx == LP_SHN_UNDEF) {
            for (uint32_t k = 0; k < ext_count; ++k) {
               if (ext_sym_list[k] == rv.sym_idx) {
                  if (veneer_stride > 0 &&
                      ((elf->machine == LP_EM_X86_64 && (rv.type == LP_R_X86_64_PC32 || rv.type == LP_R_X86_64_PLT32)) ||
                       (elf->machine == LP_EM_AARCH64 && (rv.type == LP_R_AARCH64_CALL26 || rv.type == LP_R_AARCH64_JUMP26)))) {
                     S = runtime_base + ext_veneer_off[k];
                  } else {
                     S = (uintptr_t)ext_sym_addr[k];
                  }
                  break;
               }
            }
         } else {
            S = runtime_base + sec_off[sym->shndx] + (uintptr_t)sym->value;
         }

         if (!lp_apply_reloc(elf->machine, image, alloc_size, runtime_base,
                             patch_off, rv.type, S, rv.addend,
                             rv.has_explicit_addend, &requires_runtime))
            goto fail_image;
         if (pic_only && requires_runtime) {
            if (out_need_runtime_reloc)
               *out_need_runtime_reloc = true;
            goto fail_image;
         }
      }
   }

   for (unsigned e = 0; e < num_entries; ++e) {
      uint32_t sidx = entry_sym_idx[e];
      if (sidx == UINT32_MAX) {
         out_entry_offsets[e] = UINT32_MAX;
         continue;
      }
      if (sidx >= elf->num_syms)
         goto fail_image;
      const struct lp_elf_sym_view *sym = &elf->syms[sidx];
      if (sym->shndx >= elf->shnum || !sec_inc[sym->shndx])
         goto fail_image;
      size_t off = sec_off[sym->shndx] + (size_t)sym->value;
      if (off >= alloc_size)
         goto fail_image;
      out_entry_offsets[e] = (uint32_t)off;
   }

   if (out_need_runtime_reloc)
      *out_need_runtime_reloc = has_external || requires_runtime;

   free(ext_sym_list);
   free(ext_sym_addr);
   free(ext_veneer_off);
   free(sec_off);
   free(sec_inc);
   *out_image = image;
   *out_image_size = alloc_size;
   return true;

fail_image:
   if (pic_only)
      free(image);
   else
      VirtualFree(image, 0, MEM_RELEASE);
fail:
   free(ext_sym_list);
   free(ext_sym_addr);
   free(ext_veneer_off);
   free(sec_off);
   free(sec_inc);
   return false;
}

static bool
lp_elf_validate_relocatable(const struct lp_elf_parsed *elf,
                            unsigned num_entries,
                            const uint32_t entry_sym_idx[LP_SHARED_CACHE_MAX_ENTRIES])
{
   uint8_t *test_img = NULL;
   size_t test_sz = 0;
   uint32_t dummy_off[LP_SHARED_CACHE_MAX_ENTRIES];
   bool ok = lp_elf_link(elf, false, &test_img, &test_sz, NULL,
                         num_entries, entry_sym_idx, dummy_off);
   if (test_img)
      VirtualFree(test_img, 0, MEM_RELEASE);
   return ok;
}

static void
lp_compute_entry_key(const struct lp_shared_cache *cache,
                     uint32_t stage_tag,
                     const uint8_t ir_key[32],
                     uint8_t out_key[BLAKE3_KEY_LEN])
{
   blake3_hasher ctx;
   _mesa_blake3_init(&ctx);
   _mesa_blake3_update(&ctx, cache->driver_key, sizeof(cache->driver_key));
   _mesa_blake3_update(&ctx, &stage_tag, sizeof(stage_tag));
   _mesa_blake3_update(&ctx, ir_key, 32);
   _mesa_blake3_final(&ctx, out_key);
}

static bool
lp_build_cache_path(const WCHAR *root_dir,
                    const uint8_t key[BLAKE3_KEY_LEN],
                    WCHAR out_sub[MAX_PATH],
                    WCHAR out_file[MAX_PATH])
{
   char hex[BLAKE3_HEX_LEN];
   WCHAR whex[BLAKE3_HEX_LEN];
   mesa_bytes_to_hex(hex, key, BLAKE3_KEY_LEN);
   for (size_t i = 0; i < BLAKE3_HEX_LEN; ++i)
      whex[i] = (WCHAR)(unsigned char)hex[i];

   int n1 = _snwprintf(out_sub, MAX_PATH, L"%ls\\%c%c", root_dir, whex[0], whex[1]);
   int n2 = _snwprintf(out_file, MAX_PATH, L"%ls\\%c%c\\%ls.lshc", root_dir, whex[0], whex[1], whex);
   if (n1 <= 0 || n1 >= MAX_PATH || n2 <= 0 || n2 >= MAX_PATH)
      return false;
   return true;
}

static struct lp_shared_code *
lp_try_open_from_dir(struct lp_shared_cache *cache,
                     const WCHAR *root_dir,
                     const uint8_t full_key[BLAKE3_KEY_LEN],
                     unsigned num_entries,
                     void *out_entries[LP_SHARED_CACHE_MAX_ENTRIES])
{
   WCHAR sub_dir[MAX_PATH];
   WCHAR file_path[MAX_PATH];
   if (!lp_build_cache_path(root_dir, full_key, sub_dir, file_path))
      return NULL;

   HANDLE hFile = CreateFileW(file_path,
                              GENERIC_READ | GENERIC_EXECUTE,
                              FILE_SHARE_READ | FILE_SHARE_DELETE,
                              NULL,
                              OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL,
                              NULL);
   if (hFile == INVALID_HANDLE_VALUE) {
      hFile = CreateFileW(file_path,
                          GENERIC_READ,
                          FILE_SHARE_READ | FILE_SHARE_DELETE,
                          NULL,
                          OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL,
                          NULL);
      if (hFile == INVALID_HANDLE_VALUE)
         return NULL;
   }

   LARGE_INTEGER file_size_li;
   if (!GetFileSizeEx(hFile, &file_size_li) ||
       file_size_li.QuadPart < (LONGLONG)sizeof(struct lp_shcache_header) ||
       file_size_li.QuadPart > (LONGLONG)LP_SHCACHE_MAX_FILE_BYTES) {
      CloseHandle(hFile);
      return NULL;
   }
   size_t file_size = (size_t)file_size_li.QuadPart;

   HANDLE hMap = CreateFileMappingW(hFile, NULL, PAGE_EXECUTE_READ, 0, 0, NULL);
   bool exec_mapping = true;
   if (!hMap) {
      exec_mapping = false;
      hMap = CreateFileMappingW(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
   }
   CloseHandle(hFile);
   if (!hMap)
      return NULL;

   uint8_t *view = (uint8_t *)MapViewOfFile(
      hMap,
      exec_mapping ? (FILE_MAP_READ | FILE_MAP_EXECUTE) : FILE_MAP_READ,
      0, 0, 0);
   CloseHandle(hMap);
   if (!view)
      return NULL;

   struct lp_shcache_header hdr;
   memcpy(&hdr, view, sizeof(hdr));
   if (hdr.magic != LP_SHCACHE_MAGIC ||
       hdr.version != LP_SHCACHE_VERSION ||
       hdr.machine != cache->machine ||
       hdr.num_entries != num_entries ||
       memcmp(hdr.key, full_key, sizeof(hdr.key)) != 0 ||
       hdr.payload_offset < sizeof(hdr) ||
       hdr.payload_offset > file_size ||
       hdr.payload_size == 0 ||
       hdr.payload_size > file_size - hdr.payload_offset) {
      UnmapViewOfFile(view);
      return NULL;
   }

   if (hdr.kind == LP_SHCACHE_KIND_DIRECT_EXEC) {
      if (!exec_mapping || (hdr.payload_offset & (LP_SHCACHE_PAGE_SIZE - 1)) != 0) {
         UnmapViewOfFile(view);
         return NULL;
      }
      for (unsigned e = 0; e < num_entries; ++e) {
         if (hdr.entry_offsets[e] == UINT32_MAX) {
            out_entries[e] = NULL;
         } else if (hdr.entry_offsets[e] >= hdr.payload_size) {
            UnmapViewOfFile(view);
            return NULL;
         } else {
            out_entries[e] = view + hdr.payload_offset + hdr.entry_offsets[e];
         }
      }
      struct lp_shared_code *code = (struct lp_shared_code *)calloc(1, sizeof(*code));
      if (!code) {
         UnmapViewOfFile(view);
         return NULL;
      }
      code->mapping = view;
      code->size = file_size;
      code->is_section_view = true;
      InterlockedIncrement(&cache->stat_hits_direct);
      return code;
   }

   if (hdr.kind == LP_SHCACHE_KIND_RELOC_ELF) {
      const uint8_t *payload = view + hdr.payload_offset;
      if (util_hash_crc32(payload, hdr.payload_size) != hdr.payload_crc32) {
         UnmapViewOfFile(view);
         return NULL;
      }

      struct lp_elf_parsed elf;
      if (!lp_elf_parse(payload, hdr.payload_size, cache->machine, &elf)) {
         UnmapViewOfFile(view);
         return NULL;
      }

      uint8_t *exec_buf = NULL;
      size_t exec_size = 0;
      uint32_t entry_offsets[LP_SHARED_CACHE_MAX_ENTRIES];
      bool ok = lp_elf_link(&elf, false, &exec_buf, &exec_size, NULL,
                            num_entries, hdr.entry_sym_idx, entry_offsets);
      lp_elf_free(&elf);
      UnmapViewOfFile(view);
      if (!ok || !exec_buf)
         return NULL;

      DWORD old_prot = 0;
      if (!VirtualProtect(exec_buf, exec_size, PAGE_EXECUTE_READ, &old_prot)) {
         VirtualFree(exec_buf, 0, MEM_RELEASE);
         return NULL;
      }
      FlushInstructionCache(GetCurrentProcess(), exec_buf, exec_size);

      for (unsigned e = 0; e < num_entries; ++e) {
         out_entries[e] = (entry_offsets[e] == UINT32_MAX) ? NULL : (exec_buf + entry_offsets[e]);
      }

      struct lp_shared_code *code = (struct lp_shared_code *)calloc(1, sizeof(*code));
      if (!code) {
         VirtualFree(exec_buf, 0, MEM_RELEASE);
         return NULL;
      }
      code->mapping = exec_buf;
      code->size = exec_size;
      code->is_section_view = false;
      InterlockedIncrement(&cache->stat_hits_reloc);
      return code;
   }

   UnmapViewOfFile(view);
   return NULL;
}

static bool
lp_write_file_atomic(struct lp_shared_cache *cache,
                     const WCHAR *root_dir,
                     const uint8_t full_key[BLAKE3_KEY_LEN],
                     const struct lp_shcache_header *hdr,
                     const void *payload,
                     size_t payload_size)
{
   WCHAR sub_dir[MAX_PATH];
   WCHAR dst_path[MAX_PATH];
   WCHAR tmp_path[MAX_PATH];
   if (!lp_build_cache_path(root_dir, full_key, sub_dir, dst_path))
      return false;

   if (GetFileAttributesW(dst_path) != INVALID_FILE_ATTRIBUTES)
      return true;

   if (!lp_ensure_dir_tree_w(sub_dir))
      return false;

   LONG seq = InterlockedIncrement(&cache->temp_seq);
   int n = _snwprintf(tmp_path, MAX_PATH, L"%ls\\tmp_%lu_%lu_%ld.lshc",
                      sub_dir, (unsigned long)GetCurrentProcessId(),
                      (unsigned long)GetCurrentThreadId(), (long)seq);
   if (n <= 0 || n >= MAX_PATH)
      return false;

   HANDLE hFile = CreateFileW(tmp_path,
                              GENERIC_WRITE,
                              0,
                              NULL,
                              CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL,
                              NULL);
   if (hFile == INVALID_HANDLE_VALUE)
      return false;

   DWORD written = 0;
   bool ok = WriteFile(hFile, hdr, sizeof(*hdr), &written, NULL) && written == sizeof(*hdr);
   if (ok && hdr->payload_offset > sizeof(*hdr)) {
      uint8_t zeros[256];
      memset(zeros, 0, sizeof(zeros));
      size_t pad = hdr->payload_offset - sizeof(*hdr);
      while (ok && pad > 0) {
         DWORD chunk = (DWORD)(pad > sizeof(zeros) ? sizeof(zeros) : pad);
         ok = WriteFile(hFile, zeros, chunk, &written, NULL) && written == chunk;
         pad -= chunk;
      }
   }
   if (ok) {
      const uint8_t *p = (const uint8_t *)payload;
      size_t rem = payload_size;
      while (ok && rem > 0) {
         DWORD chunk = (DWORD)(rem > (1u << 20) ? (1u << 20) : rem);
         ok = WriteFile(hFile, p, chunk, &written, NULL) && written == chunk;
         p += chunk;
         rem -= chunk;
      }
   }
   CloseHandle(hFile);

   if (!ok) {
      DeleteFileW(tmp_path);
      return false;
   }

   if (!MoveFileExW(tmp_path, dst_path, 0)) {
      DWORD err = GetLastError();
      DeleteFileW(tmp_path);
      return err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS;
   }
   return true;
}

static void
lp_init_driver_key(struct lp_shared_cache *cache)
{
   static const char build_tag[] =
      "LiberNT-LP-SharedCache-v1|" PACKAGE_VERSION "|" MESA_LLVM_VERSION_STRING "|" __DATE__ "|" __TIME__;
   const struct util_cpu_caps_t *cpu_caps = util_get_cpu_caps();
   unsigned gallivm_perf = gallivm_get_perf_flags();
   unsigned vec_width = lp_native_vector_width;
   uint32_t ptr_size = (uint32_t)sizeof(void *);
   uint32_t orc_flag = (uint32_t)GALLIVM_USE_ORCJIT;
   uint32_t machine = cache->machine;

   blake3_hasher ctx;
   _mesa_blake3_init(&ctx);
   _mesa_blake3_update(&ctx, build_tag, sizeof(build_tag));
   _mesa_blake3_update(&ctx, &machine, sizeof(machine));
   _mesa_blake3_update(&ctx, &ptr_size, sizeof(ptr_size));
   _mesa_blake3_update(&ctx, &orc_flag, sizeof(orc_flag));
   _mesa_blake3_update(&ctx, &gallivm_perf, sizeof(gallivm_perf));
   _mesa_blake3_update(&ctx, &vec_width, sizeof(vec_width));
   _mesa_blake3_update(&ctx, cpu_caps, 5 * sizeof(uint32_t));
   _mesa_blake3_final(&ctx, cache->driver_key);
}

struct lp_shared_cache *
lp_shared_cache_create(void)
{
   if (debug_get_bool_option("MESA_SHADER_CACHE_DISABLE", false))
      return NULL;

   uint32_t machine = lp_current_elf_machine();
   if (machine == 0)
      return NULL;

   struct lp_shared_cache *cache = (struct lp_shared_cache *)calloc(1, sizeof(*cache));
   if (!cache)
      return NULL;

   cache->machine = machine;
   cache->show_stats = debug_get_bool_option("MESA_SHADER_CACHE_SHOW_STATS", false);
   lp_init_driver_key(cache);

   char drv_hex[BLAKE3_HEX_LEN];
   WCHAR wdrv[17];
   mesa_bytes_to_hex(drv_hex, cache->driver_key, BLAKE3_KEY_LEN);
   for (size_t i = 0; i < 16; ++i)
      wdrv[i] = (WCHAR)(unsigned char)drv_hex[i];
   wdrv[16] = L'\0';

   WCHAR env_dir[MAX_PATH];
   DWORD env_len = GetEnvironmentVariableW(L"MESA_SHADER_CACHE_DIR", env_dir, MAX_PATH);
   if (env_len == 0 || env_len >= MAX_PATH)
      env_len = GetEnvironmentVariableW(L"LIBERNT_SHADER_CACHE_DIR", env_dir, MAX_PATH);

   if (env_len > 0 && env_len < MAX_PATH) {
      int n = _snwprintf(cache->system_dir, MAX_PATH, L"%ls\\llvmpipe\\%ls", env_dir, wdrv);
      if (n > 0 && n < MAX_PATH) {
         lp_ensure_dir_tree_w(cache->system_dir);
         cache->has_system_dir = true;
      }
      return cache;
   }

   WCHAR progdata[MAX_PATH];
   DWORD pd_len = GetEnvironmentVariableW(L"ProgramData", progdata, MAX_PATH);
   if (pd_len == 0 || pd_len >= MAX_PATH) {
      WCHAR windir[MAX_PATH];
      DWORD wd_len = GetWindowsDirectoryW(windir, MAX_PATH);
      if (wd_len >= 2 && windir[1] == L':') {
         _snwprintf(progdata, MAX_PATH, L"%c:\\ProgramData", windir[0]);
         pd_len = (DWORD)wcslen(progdata);
      }
   }
   if (pd_len > 0 && pd_len < MAX_PATH) {
      int n = _snwprintf(cache->system_dir, MAX_PATH,
                         L"%ls\\LiberNT\\ShaderCache\\llvmpipe\\%ls", progdata, wdrv);
      if (n > 0 && n < MAX_PATH) {
         lp_ensure_dir_tree_w(cache->system_dir);
         cache->has_system_dir = true;
      }
   }

   WCHAR localapp[MAX_PATH];
   DWORD la_len = GetEnvironmentVariableW(L"LOCALAPPDATA", localapp, MAX_PATH);
   if (la_len > 0 && la_len < MAX_PATH) {
      int n = _snwprintf(cache->user_dir, MAX_PATH,
                         L"%ls\\LiberNT\\ShaderCache\\llvmpipe\\%ls", localapp, wdrv);
      if (n > 0 && n < MAX_PATH) {
         cache->has_user_dir = true;
      }
   }

   if (!cache->has_system_dir && !cache->has_user_dir) {
      free(cache);
      return NULL;
   }
   return cache;
}

void
lp_shared_cache_destroy(struct lp_shared_cache *cache)
{
   if (!cache)
      return;
   if (cache->show_stats) {
      char msg[192];
      snprintf(msg, sizeof(msg),
               "llvmpipe shared cache: direct_hit=%ld reloc_hit=%ld miss=%ld store_direct=%ld store_reloc=%ld\n",
               (long)cache->stat_hits_direct, (long)cache->stat_hits_reloc,
               (long)cache->stat_misses, (long)cache->stat_stores_direct,
               (long)cache->stat_stores_reloc);
      OutputDebugStringA(msg);
      fprintf(stderr, "%s", msg);
      fflush(stderr);
   }
   free(cache);
}

struct lp_shared_code *
lp_shared_cache_lookup(struct lp_shared_cache *cache,
                       uint32_t stage_tag,
                       const uint8_t ir_key[32],
                       unsigned num_entries,
                       void *out_entries[LP_SHARED_CACHE_MAX_ENTRIES])
{
   if (!cache || !ir_key || num_entries == 0 || num_entries > LP_SHARED_CACHE_MAX_ENTRIES)
      return NULL;

   uint8_t full_key[BLAKE3_KEY_LEN];
   lp_compute_entry_key(cache, stage_tag, ir_key, full_key);

   if (cache->has_system_dir) {
      struct lp_shared_code *code =
         lp_try_open_from_dir(cache, cache->system_dir, full_key, num_entries, out_entries);
      if (code)
         return code;
   }
   if (cache->has_user_dir) {
      struct lp_shared_code *code =
         lp_try_open_from_dir(cache, cache->user_dir, full_key, num_entries, out_entries);
      if (code)
         return code;
   }

   InterlockedIncrement(&cache->stat_misses);
   return NULL;
}

bool
lp_shared_cache_store(struct lp_shared_cache *cache,
                      uint32_t stage_tag,
                      const uint8_t ir_key[32],
                      const void *elf_data,
                      size_t elf_size,
                      unsigned num_entries,
                      const char *const entry_names[LP_SHARED_CACHE_MAX_ENTRIES])
{
   if (!cache || !ir_key || !elf_data || elf_size < 64 ||
       elf_size > LP_SHCACHE_MAX_FILE_BYTES ||
       num_entries == 0 || num_entries > LP_SHARED_CACHE_MAX_ENTRIES)
      return false;

   struct lp_elf_parsed elf;
   if (!lp_elf_parse(elf_data, elf_size, cache->machine, &elf))
      return false;

   uint32_t entry_sym_idx[LP_SHARED_CACHE_MAX_ENTRIES];
   for (unsigned e = 0; e < LP_SHARED_CACHE_MAX_ENTRIES; ++e)
      entry_sym_idx[e] = UINT32_MAX;

   for (unsigned e = 0; e < num_entries; ++e) {
      if (!entry_names[e])
         continue;
      const char *want = entry_names[e];
      uint32_t found = UINT32_MAX;
      for (uint32_t s = 0; s < elf.num_syms; ++s) {
         if (elf.syms[s].shndx == LP_SHN_UNDEF)
            continue;
         if (strcmp(elf.syms[s].name, want) == 0 ||
             (sizeof(void *) == 4 && elf.syms[s].name[0] == '_' &&
              strcmp(elf.syms[s].name + 1, want) == 0)) {
            found = s;
            break;
         }
      }
      if (found == UINT32_MAX) {
         lp_elf_free(&elf);
         return false;
      }
      entry_sym_idx[e] = found;
   }

   uint8_t full_key[BLAKE3_KEY_LEN];
   lp_compute_entry_key(cache, stage_tag, ir_key, full_key);

   struct lp_shcache_header hdr;
   memset(&hdr, 0, sizeof(hdr));
   hdr.magic = LP_SHCACHE_MAGIC;
   hdr.version = LP_SHCACHE_VERSION;
   hdr.machine = cache->machine;
   memcpy(hdr.key, full_key, sizeof(hdr.key));
   hdr.num_entries = num_entries;
   for (unsigned e = 0; e < LP_SHARED_CACHE_MAX_ENTRIES; ++e) {
      hdr.entry_offsets[e] = UINT32_MAX;
      hdr.entry_sym_idx[e] = entry_sym_idx[e];
   }

   uint8_t *pic_image = NULL;
   size_t pic_size = 0;
   bool need_runtime = false;
   bool stored = false;

   if (lp_elf_link(&elf, true, &pic_image, &pic_size, &need_runtime,
                   num_entries, entry_sym_idx, hdr.entry_offsets)) {
      hdr.kind = LP_SHCACHE_KIND_DIRECT_EXEC;
      hdr.payload_offset = LP_SHCACHE_PAGE_SIZE;
      hdr.payload_size = (uint32_t)pic_size;
      hdr.payload_crc32 = util_hash_crc32(pic_image, pic_size);
      if (cache->has_system_dir)
         stored = lp_write_file_atomic(cache, cache->system_dir, full_key, &hdr, pic_image, pic_size);
      if (!stored && cache->has_user_dir)
         stored = lp_write_file_atomic(cache, cache->user_dir, full_key, &hdr, pic_image, pic_size);
      free(pic_image);
      if (stored)
         InterlockedIncrement(&cache->stat_stores_direct);
   } else if (lp_elf_validate_relocatable(&elf, num_entries, entry_sym_idx)) {
      hdr.kind = LP_SHCACHE_KIND_RELOC_ELF;
      hdr.payload_offset = (uint32_t)lp_align_up(sizeof(hdr), 64);
      hdr.payload_size = (uint32_t)elf_size;
      hdr.payload_crc32 = util_hash_crc32(elf_data, elf_size);
      if (cache->has_system_dir)
         stored = lp_write_file_atomic(cache, cache->system_dir, full_key, &hdr, elf_data, elf_size);
      if (!stored && cache->has_user_dir)
         stored = lp_write_file_atomic(cache, cache->user_dir, full_key, &hdr, elf_data, elf_size);
      if (stored)
         InterlockedIncrement(&cache->stat_stores_reloc);
   }

   lp_elf_free(&elf);
   return stored;
}

bool
lp_shared_code_is_direct_exec(const struct lp_shared_code *code)
{
   return code != NULL && code->is_section_view;
}

void
lp_shared_code_destroy(struct lp_shared_code *code)
{
   if (!code)
      return;
   if (code->mapping) {
      if (code->is_section_view)
         UnmapViewOfFile(code->mapping);
      else
         VirtualFree(code->mapping, 0, MEM_RELEASE);
   }
   free(code);
}

#else /* !DETECT_OS_WINDOWS */

struct lp_shared_cache *
lp_shared_cache_create(void)
{
   return NULL;
}

void
lp_shared_cache_destroy(struct lp_shared_cache *cache)
{
   (void)cache;
}

struct lp_shared_code *
lp_shared_cache_lookup(struct lp_shared_cache *cache,
                       uint32_t stage_tag,
                       const uint8_t ir_key[32],
                       unsigned num_entries,
                       void *out_entries[LP_SHARED_CACHE_MAX_ENTRIES])
{
   (void)cache; (void)stage_tag; (void)ir_key; (void)num_entries; (void)out_entries;
   return NULL;
}

bool
lp_shared_cache_store(struct lp_shared_cache *cache,
                      uint32_t stage_tag,
                      const uint8_t ir_key[32],
                      const void *elf_data,
                      size_t elf_size,
                      unsigned num_entries,
                      const char *const entry_names[LP_SHARED_CACHE_MAX_ENTRIES])
{
   (void)cache; (void)stage_tag; (void)ir_key; (void)elf_data; (void)elf_size;
   (void)num_entries; (void)entry_names;
   return false;
}

bool
lp_shared_code_is_direct_exec(const struct lp_shared_code *code)
{
   (void)code;
   return false;
}

void
lp_shared_code_destroy(struct lp_shared_code *code)
{
   (void)code;
}

#endif
