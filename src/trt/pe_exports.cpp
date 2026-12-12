// tiramisu/src/trt/pe_exports.cpp
// PE32/PE64 export directory parsing.
//
// Two callers need this:
//   1. GetProcAddress on a DLL the guest loaded itself
//   2. binding an import from another guest DLL (engine.dll -> utils.dll)
// M7 Phase 1: the export directory offset differs by width (PE32 dirs at
// optional + 96, PE32+ at + 112), so the directory is located through
// trt_pe_directories() after reading the magic. The export directory
// itself is width-agnostic (all RVAs are u32).
//
// Structure (IMAGE_EXPORT_DIRECTORY, 40 bytes):
//   +0  Characteristics          +12 Name              (RVA of the DLL name)
//   +4  TimeDateStamp            +16 Base              (ordinal base)
//   +8  Major/MinorVersion       +20 NumberOfFunctions
//   +10 (pad)                    +24 NumberOfNames
//   +28 AddressOfFunctions       +32 AddressOfNames
//   +36 AddressOfNameOrdinals
// A function RVA that points back into the export directory is a
// FORWARDER ("KERNEL32.Sleep"): we resolve it through the normal resolver.
#include "pe_exports.h"

#include <stdio.h>
#include <string.h>

namespace {

u32 rd32(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }
u16 rd16(const u8* p) { u16 v; memcpy(&v, p, 2); return v; }

struct export_dir {
  u32 rva;
  u32 size;
  u32 base;
  u32 num_functions;
  u32 num_names;
  u32 addr_functions;
  u32 addr_names;
  u32 addr_name_ordinals;
};

bool read_export_dir(const trt_image* img, export_dir* out) {
  if (!img || !img->base || img->size_of_image < 0x40) return false;
  const u8* base = img->base;
  const u32 lfanew = rd32(base + 0x3C);
  if ((u64)lfanew + 24 + 2 > img->size_of_image) return false;
  const u8* opt = base + lfanew + 24;
  const u16 magic = rd16(opt);
  if (magic != TRT_PE_OPT64_MAGIC && magic != TRT_PE_OPT32_MAGIC) return false;
  const u32 off = magic == TRT_PE_OPT32_MAGIC ? TRT_PE32_OPT_DIRS_OFF
                                               : TRT_PE64_OPT_DIRS_OFF;
  if ((u64)lfanew + 24 + off + 8 > img->size_of_image) return false;
  out->rva = rd32(opt + off);
  out->size = rd32(opt + off + 4);
  if (!out->rva || out->size < 40 ||
      (u64)out->rva + out->size > img->size_of_image) return false;
  const u8* ed = base + out->rva;
  out->base = rd32(ed + 16);
  out->num_functions = rd32(ed + 20);
  out->num_names = rd32(ed + 24);
  out->addr_functions = rd32(ed + 28);
  out->addr_names = rd32(ed + 32);
  out->addr_name_ordinals = rd32(ed + 36);
  auto table_fits = [&](u32 rva, u32 count, u32 width) {
    return !count || (rva && count <= (1u << 20) &&
                      (u64)rva + (u64)count * width <= img->size_of_image);
  };
  return table_fits(out->addr_functions, out->num_functions, 4) &&
         table_fits(out->addr_names, out->num_names, 4) &&
         table_fits(out->addr_name_ordinals, out->num_names, 2);
}

// A forwarded export may resolve back to itself via a different DLL or
// ordinal. Track slots, not module spelling, on the current call chain.
struct forward_chain {
  const u8* slots[32];
  unsigned depth;
};
thread_local forward_chain forwarding{};

int compare_name(const trt_image* img, u32 rva, const char* name) {
  if (!rva || rva >= img->size_of_image) return 1;
  const char* text = (const char*)img->base + rva;
  const size_t remaining = (size_t)(img->size_of_image - rva);
  const size_t length = strlen(name);
  if (length >= remaining) {
    const int cmp = strncmp(text, name, remaining);
    return cmp ? cmp : 1;
  }
  return strncmp(text, name, length + 1);
}

} // namespace

extern "C" {

int trt_pe_has_export(const trt_image* img, const char* name) {
  export_dir ed;
  if (!name || !read_export_dir(img, &ed)) return 0;
  const u8* base = img->base;
  for (u32 i = 0; i < ed.num_names; ++i) {
    const u32 name_rva = rd32(base + ed.addr_names + i * 4);
    if (compare_name(img, name_rva, name) == 0) return 1;
  }
  return 0;
}

void* trt_pe_find_export(const trt_backend* be, const trt_resolver* rs,
                         const trt_image* img, const char* name, u16 ordinal) {
  (void)be;
  export_dir ed;
  if (!read_export_dir(img, &ed)) return nullptr;
  const u8* base = img->base;

  u32 index = 0;
  bool have_index = false;

  if (name && *name) {
    // the name table is sorted: binary search
    u32 lo = 0, hi = ed.num_names;
    while (lo < hi) {
      const u32 mid = lo + (hi - lo) / 2;
      const u32 name_rva = rd32(base + ed.addr_names + mid * 4);
      const int cmp = compare_name(img, name_rva, name);
      if (cmp == 0) {
        const u16 ord = rd16(base + ed.addr_name_ordinals + mid * 2);
        index = ord;
        have_index = true;
        break;
      }
      if (cmp < 0) lo = mid + 1; else hi = mid;
    }
    if (!have_index) return nullptr;
  } else {
    if (ordinal < ed.base) return nullptr;
    index = (u32)ordinal - ed.base;
    have_index = true;
  }
  if (!have_index || index >= ed.num_functions) return nullptr;

  const u32 func_rva = rd32(base + ed.addr_functions + index * 4);
  if (func_rva == 0) return nullptr;
  if (func_rva >= img->size_of_image) return nullptr;

  // forwarder? (the RVA points into the export directory itself)
  if (func_rva >= ed.rva && func_rva < (u64)ed.rva + ed.size) {
    const char* fwd = (const char*)(base + func_rva);
    if (!rs || !rs->resolve || forwarding.depth >= 32 ||
        !memchr(fwd, 0, ed.size - (func_rva - ed.rva))) return nullptr;
    const char* dot = strchr(fwd, '.');
    if (!dot || dot == fwd || !dot[1]) return nullptr;
    for (unsigned i = 0; i < forwarding.depth; ++i)
      if (forwarding.slots[i] == base + func_rva) return nullptr;
    char mod[128];
    size_t mod_len = (size_t)(dot - fwd);
    if (mod_len >= sizeof(mod)) return nullptr;
    memcpy(mod, fwd, mod_len);
    mod[mod_len] = 0;
    const char* symbol = dot + 1;
    u32 target = 0;
    if (*symbol == '#') {
      for (const char* p = symbol + 1; *p; ++p) {
        if (*p < '0' || *p > '9') return nullptr;
        target = target * 10 + (*p - '0');
        if (target > 65535) return nullptr;
      }
      if (!target) return nullptr;
      symbol = nullptr;
    }
    forwarding.slots[forwarding.depth++] = base + func_rva;
    void* result = rs->resolve(rs->user, mod, symbol, (u16)target);
    --forwarding.depth;
    return result;
  }

  return (void*)(base + func_rva);
}

} // extern "C"
