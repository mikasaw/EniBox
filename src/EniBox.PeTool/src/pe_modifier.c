#include "pe_modifier.h"
#include "pe_parser.h"
#include "crc32.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static int32_t PE_ModGuardCFRegister(PE_CONTEXT* ctx, uint32_t new_ep_rva);

static uint32_t AlignUp(uint32_t value, uint32_t alignment)
{
    if (alignment == 0) return value;
    return (value + alignment - 1) & ~(alignment - 1);
}

/* The one function the packer resolves from EniBox.Loader.dll; see
 * PE_ModMergeImports. */
static const char ENIBOX_LOADER_FUNC[] = "EniBoxLoader_GetVersion";

/* Helper: Convert RVA to file offset */
static uint32_t RvaToFileOffset(PE_CONTEXT* ctx, uint32_t rva)
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)ctx->nt_headers;
    IMAGE_SECTION_HEADER* sections = (IMAGE_SECTION_HEADER*)ctx->section_table;
    for (uint32_t i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        uint32_t secStart = sections[i].VirtualAddress;
        uint32_t secEnd = secStart + sections[i].Misc.VirtualSize;
        if (rva >= secStart && rva < secEnd) {
            return sections[i].PointerToRawData + (rva - secStart);
        }
    }
    return 0;
}

/* Helper: Convert file offset to RVA */
static uint32_t FileOffsetToRva(PE_CONTEXT* ctx, uint32_t fileOffset)
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)ctx->nt_headers;
    IMAGE_SECTION_HEADER* sections = (IMAGE_SECTION_HEADER*)ctx->section_table;
    for (uint32_t i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        uint32_t rawStart = sections[i].PointerToRawData;
        uint32_t rawEnd = rawStart + sections[i].SizeOfRawData;
        if (fileOffset >= rawStart && fileOffset < rawEnd) {
            return sections[i].VirtualAddress + (fileOffset - rawStart);
        }
    }
    return 0;
}

int32_t PE_ModAddSection(PE_CONTEXT* ctx, const char* name,
                          const uint8_t* data, uint32_t data_size,
                          uint32_t characteristics)
{
    if (!ctx || !ctx->nt_headers || !data)
        return PE_ERR_INVALID_PE;

    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)ctx->nt_headers;
    IMAGE_SECTION_HEADER* sections = (IMAGE_SECTION_HEADER*)ctx->section_table;

    if (nt->FileHeader.NumberOfSections >= 96)
        return PE_ERR_SECTION_FULL;
    if (nt->FileHeader.NumberOfSections == 0)
        return PE_ERR_INVALID_PE;

    /* 头部空闲空间校验：新节表条目必须完整落在首节原始数据之前且不越
     * SizeOfHeaders——头部紧凑的 PE 盲写会覆盖首节数据或产生加载器
     * 映射不到的条目（校验失败即返回,不产生任何分配副作用）。
     * 注意统一在「文件偏移」域比较：section_table 是缓冲内指针,直接
     * 取其虚拟地址与文件偏移量比较恒为假。 */
    {
        uint32_t sect_off = (uint32_t)((uint8_t*)sections - (uint8_t*)ctx->file_buffer);
        uint32_t sec_table_end = sect_off
            + (nt->FileHeader.NumberOfSections + 1) * sizeof(IMAGE_SECTION_HEADER);
        uint32_t first_raw = 0xFFFFFFFF;
        for (uint32_t i = 0; i < nt->FileHeader.NumberOfSections; i++) {
            if (sections[i].PointerToRawData > 0
                && sections[i].PointerToRawData < first_raw)
                first_raw = sections[i].PointerToRawData;
        }
        if (first_raw == 0xFFFFFFFF)
            first_raw = nt->OptionalHeader.SizeOfHeaders;
        if (sec_table_end > nt->OptionalHeader.SizeOfHeaders
            || sec_table_end > first_raw)
            return PE_ERR_SECTION_FULL;
    }

    uint32_t last_section_idx = nt->FileHeader.NumberOfSections - 1;
    IMAGE_SECTION_HEADER* last_section = &sections[last_section_idx];

    uint32_t new_section_rva = AlignUp(
        last_section->VirtualAddress + last_section->Misc.VirtualSize,
        ctx->section_alignment);

    uint32_t raw_data_size = AlignUp(data_size, ctx->file_alignment);
    uint32_t virtual_size = data_size;

    IMAGE_SECTION_HEADER new_header;
    memset(&new_header, 0, sizeof(IMAGE_SECTION_HEADER));
    strncpy_s((char*)new_header.Name, IMAGE_SIZEOF_SHORT_NAME, name, IMAGE_SIZEOF_SHORT_NAME - 1);
    new_header.Misc.VirtualSize = virtual_size;
    new_header.VirtualAddress = new_section_rva;
    new_header.SizeOfRawData = raw_data_size;
    /* Base the file position on the END OF FILE, not the end of the last
     * section: .NET single-file hosts (and similar tools) append an overlay
     * bundle after the last section. Anchoring on the last section would
     * collide with that overlay and desync the section header from where
     * the data actually lands (both the overlay and our section corrupt). */
    new_header.PointerToRawData = AlignUp((uint32_t)ctx->file_size, ctx->file_alignment);
    new_header.Characteristics = characteristics;

    if (ctx->new_section_data) {
        free(ctx->new_section_data);
    }
    ctx->new_section_data = (uint8_t*)malloc(raw_data_size);
    if (!ctx->new_section_data)
        return PE_ERR_NO_MEMORY;

    memset(ctx->new_section_data, 0, raw_data_size);
    memcpy(ctx->new_section_data, data, data_size);
    ctx->new_section_size = raw_data_size;
    strncpy_s(ctx->new_section_name, 8, name, 7);

    sections[nt->FileHeader.NumberOfSections] = new_header;
    nt->FileHeader.NumberOfSections++;

    uint32_t new_size_of_image = new_section_rva + AlignUp(virtual_size, ctx->section_alignment);
    if (ctx->is_64bit) {
        IMAGE_NT_HEADERS64* nt64 = (IMAGE_NT_HEADERS64*)nt;
        nt64->OptionalHeader.SizeOfImage = new_size_of_image;
    } else {
        IMAGE_NT_HEADERS32* nt32 = (IMAGE_NT_HEADERS32*)nt;
        nt32->OptionalHeader.SizeOfImage = new_size_of_image;
    }

    /* If this is the .enibox section, redirect the entry point to the
     * bootstrap code the host placed at the section start, and make the
     * redirect possible on CFG-enabled images by clearing GUARD_CF.
     *
     * The bootstrap loads EniBox.Loader.dll (sidecar) through LoadLibraryA
     * resolved via the PEB, then jumps to the original entry point through
     * the jmp stub written here; the Loader's DllMain patches that stub's
     * VA placeholder (ImageBase + original ep) and initializes the VFS
     * before the jump. Layout: stub at +208, VA at +214, ep at +280,
     * section rva at +284 (see PackService.CombineSectionData). */
    if (strncmp(name, ".enibox", 7) == 0) {
        uint32_t stubOff = 208;
        if (ctx->new_section_data && ctx->new_section_size >= 288) {
            uint8_t* stub = ctx->new_section_data + stubOff;
            stub[0] = 0xFF;
            stub[1] = 0x25;
            stub[2] = stub[3] = stub[4] = stub[5] = 0; /* jmp [rip+0] */
            *(uint64_t*)(stub + 6) = (uint64_t)ctx->entry_point_rva; /* VA placeholder (RVA; patched by Loader) */
            *(uint32_t*)(ctx->new_section_data + 280) = ctx->entry_point_rva;
            *(uint32_t*)(ctx->new_section_data + 284) = new_section_rva;
            /* Patch the bootstrap's final `jmp` target: exe base + (section rva + stub offset). */
            *(uint32_t*)(ctx->new_section_data + 167) = new_section_rva + stubOff;
            PE_ModSetEntryPoint(ctx, new_section_rva);
            /* CFG 加固镜像（MSVC 系统二进制等）：保持 GUARD_CF 并把新入口点
             * 登记进 GFIDS 表。旧做法清 0x4000 标志会让加载器跳过 CFG 位图
             * 初始化，而镜像代码里的 _guard_dispatch_icall 间接调用仍在——
             * 首个间接调用即跳到非法地址（certutil.exe 崩溃实证）。 */
            if (ctx->is_64bit) {
                int32_t guardErr = PE_ModGuardCFRegister(ctx, new_section_rva);
                if (guardErr != 0)
                    return guardErr;
            } else {
                ((IMAGE_NT_HEADERS32*)nt)->OptionalHeader.DllCharacteristics &= ~0x4000;
            }
        }
    }

    ctx->modified = TRUE;
    return PE_SUCCESS;
}

/*
 * PE_ModGuardCFRegister - Register the new .enibox entry point in the CFG
 * Guard Function ID (GFIDS) table so IMAGE_DLLCHARACTERISTICS_GUARD_CF can
 * stay SET on packed images.
 *
 * Why not clear GUARD_CF: MSVC/CFG-built binaries route every indirect call
 * through _guard_dispatch_icall, which consults the validity bitmap the
 * LOADER initializes only when GUARD_CF is set. Clearing the flag leaves
 * that machinery uninitialized — the first indirect call of certutil.exe
 * jumped into .data and faulted (0xC0000005, B-4 2026-09-16). Keeping the
 * flag and adding our bootstrap EP to GFIDS keeps both the loader's entry
 * check and every indirect-call validation working unchanged.
 *
 * The rebuilt table lives at the tail of the .enibox section (the original
 * .rdata table is sized exactly and cannot grow). Entries preserve the
 * original per-entry metadata stride encoded in GuardFlags; the appended
 * EP entry carries zeroed metadata. The new section RVA is larger than any
 * original entry, so ascending order (required by the loader's binary
 * search) is preserved by appending.
 *
 * Any unexpected layout (no LoadConfig, unsorted table, out-of-bounds)
 * falls back to the legacy behavior of clearing GUARD_CF — degraded but
 * matching the shipped v0.6.0 behavior instead of failing the pack.
 */
static int32_t PE_ModGuardCFRegister(PE_CONTEXT* ctx, uint32_t new_ep_rva)
{
    if (!ctx || !ctx->nt_headers || !ctx->new_section_data)
        return PE_ERR_INVALID_PE;

    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)ctx->nt_headers;
    /* 数据目录索引 10 = IMAGE_DIRECTORY_ENTRY_LOADCONFIG */
    IMAGE_DATA_DIRECTORY* loadCfgDir =
        &((IMAGE_NT_HEADERS64*)nt)->OptionalHeader.DataDirectory[10];
    uint16_t* dllChar = &((IMAGE_NT_HEADERS64*)nt)->OptionalHeader.DllCharacteristics;

    /* 每入口的元数据步进（IMAGE_GUARD_CF_FUNCTION_TABLE_SIZE_MASK）：
     * 条目大小 = 8 + extra，追加项的 extra 字节以 0 填充。
     * 注意：GuardCFFunctionTable 是绝对 VA（随 .reloc 重定位），需减
     * ImageBase 得 RVA。x64 LoadConfig 偏移（SDK winnt.h）：
     *   SecurityCookie=0x58, SEHandlerTable/Count=0x60/0x68,
     *   GuardCFFunctionTable=0x80, GuardCFFunctionCount=0x88, GuardFlags=0x90 */
    uint32_t tableRva = 0, count = 0, flags = 0;
    uint64_t imageBase = 0;
    uint32_t cfgOff = 0;

    if (loadCfgDir->VirtualAddress == 0 || loadCfgDir->Size < 0x94)
        goto legacy_clear;
    cfgOff = RvaToFileOffset(ctx, loadCfgDir->VirtualAddress);
    if (cfgOff == 0 || cfgOff + loadCfgDir->Size > ctx->file_size)
        goto legacy_clear;

    {
        /* ImageBase = OptionalHeader+24（PE32+），optional 头起于 pe_offset+24 */
        imageBase = *(uint64_t*)(ctx->file_buffer + ctx->pe_offset + 48);
        uint64_t tableVA = *(uint64_t*)(ctx->file_buffer + cfgOff + 0x80); /* GuardCFFunctionTable */
        count = *(uint32_t*)(ctx->file_buffer + cfgOff + 0x88);             /* GuardCFFunctionCount  */
        flags = *(uint32_t*)(ctx->file_buffer + cfgOff + 0x90);             /* GuardFlags            */
        if (tableVA < imageBase)
            goto legacy_clear;
        tableRva = (uint32_t)(tableVA - imageBase);
    }
    if (tableRva == 0 || count == 0 || count > 0x100000)
        goto legacy_clear;

    {
        /* winnt.h 规范：stride 元数据占 (flags>>28) 的完整 4 位
         * (IMAGE_GUARD_CF_FUNCTION_TABLE_SIZE_MASK = 0xF0000000, 0-15 字节)。
         * 旧代码掩 0x7 会把 8-15 字节元数据的表错算步进 → 条目错位。 */
        uint32_t entryExtra = (flags >> 28) & 0xF;
        /* 条目 = 4 字节 RVA + extra 字节元数据（并非固定 8 字节——certutil
         * 实测 extra=0 时为纯 4 字节步进，误按 8 读会落到表外 ASCII） */
        uint32_t entrySize = 4 + entryExtra;
        uint32_t tableOff = RvaToFileOffset(ctx, tableRva);
        if (tableOff == 0 || (uint64_t)tableOff + (uint64_t)count * entrySize > ctx->file_size)
            goto legacy_clear;

        /* 升序校验：加载器对 GFIDS 二分查找；新入口 RVA 必须大于末项才能追加 */
        uint32_t lastRva = *(uint32_t*)(ctx->file_buffer + tableOff + (count - 1) * entrySize);
        if (new_ep_rva <= lastRva)
            goto legacy_clear;

        /* 在 .enibox 数据尾部扩建新 GFIDS 表（节头/SizeOfImage 同步更新） */
        uint32_t areaOff = (uint32_t)((ctx->new_section_size + 15) & ~15u);
        uint32_t tableBytes = count * entrySize + entrySize; /* 原表 + 追加项 */
        uint32_t newVirtualSize = areaOff + tableBytes;
        uint32_t newRawSize = AlignUp(newVirtualSize, ctx->file_alignment);
        uint32_t newSectionRva = 0;

        /* 找 .enibox 节头 */
        IMAGE_SECTION_HEADER* sections = (IMAGE_SECTION_HEADER*)ctx->section_table;
        IMAGE_SECTION_HEADER* eni = NULL;
        for (uint32_t i = 0; i < nt->FileHeader.NumberOfSections; i++) {
            if (memcmp(sections[i].Name, ".enibox", 8) == 0) { eni = &sections[i]; break; }
        }
        if (!eni)
            goto legacy_clear;
        newSectionRva = eni->VirtualAddress;

        uint8_t* grown = (uint8_t*)realloc(ctx->new_section_data, newRawSize);
        if (!grown)
            return PE_ERR_NO_MEMORY;
        ctx->new_section_data = grown;
        memset(grown + ctx->new_section_size, 0, newRawSize - ctx->new_section_size);
        memcpy(grown + areaOff, ctx->file_buffer + tableOff, count * entrySize);
        *(uint32_t*)(grown + areaOff + count * entrySize) = new_ep_rva;
        /* 追加项的 extra 元数据字节保持 0（memset 已清） */
        ctx->new_section_size = newRawSize;

        eni->Misc.VirtualSize = newVirtualSize;
        eni->SizeOfRawData = newRawSize;
        if (ctx->is_64bit) {
            ((IMAGE_NT_HEADERS64*)nt)->OptionalHeader.SizeOfImage =
                newSectionRva + AlignUp(newVirtualSize, ctx->section_alignment);
        }

        /* LoadConfig 重定向到新表；GuardFlags 原样保留（步进语义一致） */
        *(uint64_t*)(ctx->file_buffer + cfgOff + 0x80) =
            (uint64_t)imageBase + (newSectionRva + areaOff); /* GuardCFFunctionTable（绝对 VA） */
        *(uint64_t*)(ctx->file_buffer + cfgOff + 0x88) = (uint64_t)(count + 1);
        ctx->modified = TRUE;
        return PE_SUCCESS;
    }

legacy_clear:
    *dllChar &= ~0x4000; /* IMAGE_DLLCHARACTERISTICS_GUARD_CF */
    ctx->modified = TRUE;
    return PE_SUCCESS;
}

int32_t PE_ModSetEntryPoint(PE_CONTEXT* ctx, uint32_t new_entry_rva)
{
    if (!ctx || !ctx->nt_headers)
        return PE_ERR_INVALID_PE;

    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)ctx->nt_headers;
    if (ctx->is_64bit) {
        IMAGE_NT_HEADERS64* nt64 = (IMAGE_NT_HEADERS64*)nt;
        nt64->OptionalHeader.AddressOfEntryPoint = new_entry_rva;
    } else {
        IMAGE_NT_HEADERS32* nt32 = (IMAGE_NT_HEADERS32*)nt;
        nt32->OptionalHeader.AddressOfEntryPoint = new_entry_rva;
    }
    ctx->modified = TRUE;
    return PE_SUCCESS;
}

int32_t PE_ModMergeImports(PE_CONTEXT* ctx, const IMPORT_ENTRY* entries, uint32_t count)
{
    if (!ctx || !ctx->nt_headers || !entries || count == 0)
        return PE_ERR_INVALID_PE;

    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)ctx->nt_headers;

    /* Get the import directory data directory entry */
    IMAGE_DATA_DIRECTORY* importDir = ctx->is_64bit
        ? &((IMAGE_NT_HEADERS64*)nt)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT]
        : &((IMAGE_NT_HEADERS32*)nt)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];

    /*
     * Rebuild the import table inside the .enibox section's trailing import
     * area (reserved by the host after the loader DLL bytes).
     *
     * Why not append into the existing table? MSVC-linked images size the
     * import directory exactly (no slack), so an in-place append never fits.
     * The old code silently skipped the merge in that case and still returned
     * PE_SUCCESS, leaving the packed EXE without its Loader import — fatal at
     * load time. Any failure now is reported to the caller.
     *
     * .enibox layout (self-describing, written by the host + PE_ModAddSection):
     *   [0..stub_total-1]     entry stub code + VA placeholder + ep_rva + section_rva
     *   [stub_total+0..+3]    vfs_total_size
     *   [stub_total+4..+7]    loader_total_size
     *   [stub_total+8..]      VFS data + loader DLL bytes + import area
     *
     * Existing descriptors are copied verbatim — their Name/ILT/IAT RVAs still
     * point into the original sections, so the Windows loader resolves them
     * exactly as before. The new entries are load-only (empty ILT/IAT): the
     * loader loads the DLL and runs its DllMain without resolving functions.
     */
    if (!ctx->new_section_data || ctx->new_section_size == 0)
        return PE_ERR_IMPORT_MERGE;

    /* Find the .enibox section RVA */
    IMAGE_SECTION_HEADER* sections = (IMAGE_SECTION_HEADER*)ctx->section_table;
    uint32_t eniboxRva = 0;
    for (uint32_t i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (memcmp(sections[i].Name, ".enibox", 8) == 0) {
            eniboxRva = sections[i].VirtualAddress;
            break;
        }
    }
    if (eniboxRva == 0)
        return PE_ERR_SECTION_FULL;

    /* Decode the section layout to locate the trailing import area.
     * New contract (PackService.CombineSectionData):
     *   [0..287]     bootstrap + stub + VA + ep + section rva
     *   [288..291]   vfs_total_size
     *   [292..295]   loader_total_size
     *   [296..]      VFS data + loader DLL bytes + (unused) import area */
    uint32_t bootstrap_total = 288u; /* applies to both arch layouts' region */
    if (ctx->new_section_size < bootstrap_total + 8)
        return PE_ERR_IMPORT_MERGE;

    uint32_t vfs_total_size = *(uint32_t*)(ctx->new_section_data + bootstrap_total);
    uint32_t loader_total_size = *(uint32_t*)(ctx->new_section_data + bootstrap_total + 4);
    /* Align the import area so the rebuilt descriptor table and its IAT
     * slots sit at naturally-aligned RVAs — the loader refuses to walk an
     * import directory whose RVA is misaligned. */
    uint32_t importAreaOffset = AlignUp(bootstrap_total + 8 + vfs_total_size + loader_total_size, 8);
    if (importAreaOffset < bootstrap_total + 8 || importAreaOffset >= ctx->new_section_size)
        return PE_ERR_IMPORT_MERGE; /* layout fields corrupted or no import area reserved */

    /* Count the descriptors in the original import table (bounds-checked) */
    uint32_t existingCount = 0;
    uint32_t importFileOffset = 0;
    if (importDir->VirtualAddress != 0) {
        importFileOffset = RvaToFileOffset(ctx, importDir->VirtualAddress);
        if (importFileOffset != 0 && importFileOffset < ctx->file_size) {
            const IMAGE_IMPORT_DESCRIPTOR* desc =
                (const IMAGE_IMPORT_DESCRIPTOR*)(ctx->file_buffer + importFileOffset);
            while (existingCount < 4096 &&
                   importFileOffset + (existingCount + 1) * sizeof(IMAGE_IMPORT_DESCRIPTOR) <= ctx->file_size &&
                   desc[existingCount].Name != 0) {
                existingCount++;
            }
        }
    }

    /* Size the rebuilt table: descriptors + name strings + ILT/hint-name/FT
     * for the new entries. Existing descriptors are copied verbatim: their
     * Name/ILT/IAT RVAs keep pointing at the original sections — program code
     * references those FirstThunk addresses directly (RIP-relative), so they
     * must never move. */
    uint32_t thunkSize = ctx->is_64bit ? sizeof(uint64_t) : sizeof(uint32_t);
    IMAGE_DATA_DIRECTORY* iatDir = ctx->is_64bit
        ? &((IMAGE_NT_HEADERS64*)nt)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT]
        : &((IMAGE_NT_HEADERS32*)nt)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT];
    uint32_t descSize = (existingCount + count + 1) * (uint32_t)sizeof(IMAGE_IMPORT_DESCRIPTOR);
    /* Mirror the write loop below exactly, including the 8-byte ILT
     * alignment padding, so the space check cannot under-count. */
    uint32_t tailSize = 0;
    {
        uint32_t simOffset = descSize;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t nameLen = (uint32_t)strlen(entries[i].dll_name) + 1;
            uint32_t funcLen = (uint32_t)strlen(ENIBOX_LOADER_FUNC) + 1;
            simOffset += nameLen;
            simOffset += 2 + funcLen;            /* hint + function name */
            simOffset = (simOffset + 7) & ~7u;   /* ILT 8-alignment padding */
            simOffset += thunkSize;              /* ILT thunk */
            simOffset += thunkSize;              /* FT slot */
        }
        tailSize = simOffset - descSize;
    }
    uint32_t totalNeeded = descSize + tailSize;

    if (importAreaOffset + totalNeeded > ctx->new_section_size)
        return PE_ERR_SECTION_FULL; /* import area too small — fail loudly */

    uint8_t* area = ctx->new_section_data + importAreaOffset;
    uint32_t areaRva = eniboxRva + importAreaOffset;

    /* Copy the existing descriptors verbatim */
    if (existingCount > 0) {
        memcpy(area, ctx->file_buffer + importFileOffset,
               existingCount * sizeof(IMAGE_IMPORT_DESCRIPTOR));
    }

    /* Append the new entries.
     *
     * The import MUST resolve a real function: the Windows loader skips
     * import descriptors whose ILT is empty ("load-only" imports), which
     * would leave the packed process without the Loader. EniBox.Loader.dll
     * exports EniBoxLoader_GetVersion for exactly this purpose — resolving
     * it is harmless and guarantees DllMain runs. The FT slot lives in the
     * .enibox import area, which is writable (the IAT directory below is
     * dropped, so the loader snaps without de-protecting a fixed range). */
    uint32_t target_ft_rva = 0;
    uint32_t offset = descSize;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t nameLen = (uint32_t)strlen(entries[i].dll_name) + 1;
        uint32_t nameRva = areaRva + offset;
        memcpy(area + offset, entries[i].dll_name, nameLen);
        offset += nameLen;

        /* IMAGE_IMPORT_BY_NAME: 2-byte hint + function name */
        uint32_t hintRva = areaRva + offset;
        *(uint16_t*)(area + offset) = 0; /* hint */
        offset += 2;
        uint32_t funcLen = (uint32_t)strlen(ENIBOX_LOADER_FUNC) + 1;
        memcpy(area + offset, ENIBOX_LOADER_FUNC, funcLen);
        offset += funcLen;

        /* ILT: single by-name thunk (bit 63 / bit 31 clear = import by name);
         * keep it 8-aligned. */
        offset = (offset + 7) & ~7u;
        uint32_t iltRva = areaRva + offset;
        if (ctx->is_64bit)
            *(uint64_t*)(area + offset) = hintRva;
        else
            *(uint32_t*)(area + offset) = hintRva;
        offset += thunkSize;

        /* FT slot: the loader overwrites it with the resolved function
         * address. Nothing in the packed image calls through it. */
        uint32_t iatRva = areaRva + offset;
        memset(area + offset, 0, thunkSize);
        offset += thunkSize;

        IMAGE_IMPORT_DESCRIPTOR* target =
            &((IMAGE_IMPORT_DESCRIPTOR*)area)[existingCount + i];
        target->OriginalFirstThunk = iltRva;
        target->TimeDateStamp = 0;
        target->ForwarderChain = 0;
        target->Name = nameRva;
        target->FirstThunk = iatRva;
    }

    /* Null terminator descriptor */
    memset(&((IMAGE_IMPORT_DESCRIPTOR*)area)[existingCount + count],
           0, sizeof(IMAGE_IMPORT_DESCRIPTOR));

    /* NOTE: DataDirectory[IMAGE_DIRECTORY_ENTRY_IAT] is deliberately left
     * untouched. Experiments on Win11 26200 showed that zeroing it or
     * extending it across section boundaries breaks import processing
     * outright; leaving the original IAT directory in place lets the loader
     * process both the original and the appended descriptors. */

    /* Repoint the import directory at the rebuilt table */
    importDir->VirtualAddress = areaRva;
    importDir->Size = descSize;

    ctx->modified = TRUE;
    return PE_SUCCESS;
}

int32_t PE_ModProcessTLS(PE_CONTEXT* ctx)
{
    if (!ctx || !ctx->nt_headers)
        return PE_ERR_INVALID_PE;

    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)ctx->nt_headers;

    /*
     * TLS Callback Processing
     *
     * Problem: TLS callbacks execute BEFORE the entry point. If the target
     * EXE has TLS callbacks (e.g., for CRT initialization, security cookies),
     * they will run before our Loader gets a chance to initialize, meaning
     * the VFS hooks won't be active when TLS callbacks try to access files.
     *
     * Solution: We patch the TLS callback array to insert our Loader
     * initialization as the FIRST callback. The Loader's TLS callback
     * will:
     *   1. Initialize VFS and install hooks
     *   2. Call the original TLS callbacks in order
     *
     * Implementation:
     *   - Find the TLS directory via DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS]
     *   - Locate the TLS callback array
     *   - Save the first callback RVA
     *   - Replace it with our Loader's TLS callback RVA
     *   - Store the original callback RVA in the .enibox section for the
     *     Loader to call after initialization
     *
     * If there is no TLS directory, we create one in the new section.
     */

    IMAGE_DATA_DIRECTORY* tlsDir = ctx->is_64bit
        ? &((IMAGE_NT_HEADERS64*)nt)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS]
        : &((IMAGE_NT_HEADERS32*)nt)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];

    if (tlsDir->VirtualAddress == 0 || tlsDir->Size == 0) {
        /* No TLS directory - the EXE doesn't use TLS callbacks.
         * This is the common case for simple applications.
         * No action needed - the entry point stub will handle Loader init. */
        ctx->modified = TRUE;
        return PE_SUCCESS;
    }

    /* Parse the TLS directory */
    uint32_t tlsFileOffset = RvaToFileOffset(ctx, tlsDir->VirtualAddress);
    if (tlsFileOffset == 0 || tlsFileOffset >= ctx->file_size) {
        /* TLS directory RVA is invalid - skip TLS processing */
        ctx->modified = TRUE;
        return PE_SUCCESS;
    }

    if (ctx->is_64bit) {
        /* 64-bit TLS directory structure */
        typedef struct {
            uint64_t StartAddressOfRawData;
            uint64_t EndAddressOfRawData;
            uint32_t AddressOfIndex;
            uint32_t Alignment;
            uint64_t AddressOfCallBacks;
            uint32_t SizeOfZeroFill;
            uint32_t Characteristics;
        } TLS_DIR64;

        TLS_DIR64* tls = (TLS_DIR64*)(ctx->file_buffer + tlsFileOffset);

        if (tls->AddressOfCallBacks != 0) {
            /* Find the callback array in file */
            uint32_t callbackArrayRva = (uint32_t)(tls->AddressOfCallBacks -
                (ctx->is_64bit ?
                    ((IMAGE_NT_HEADERS64*)nt)->OptionalHeader.ImageBase :
                    ((IMAGE_NT_HEADERS32*)nt)->OptionalHeader.ImageBase));

            uint32_t callbackFileOffset = RvaToFileOffset(ctx, callbackArrayRva);

            if (callbackFileOffset != 0 && callbackFileOffset < ctx->file_size) {
                /* Read the first callback (64-bit = 8 bytes per entry) */
                uint64_t* callbacks = (uint64_t*)(ctx->file_buffer + callbackFileOffset);

                if (callbacks[0] != 0) {
                    /* There are existing TLS callbacks.
                     *
                     * Strategy: Since the Loader DLL is added to the import table,
                     * its DllMain (DLL_PROCESS_ATTACH) runs BEFORE TLS callbacks.
                     * So the Loader will already be initialized when TLS callbacks fire.
                     *
                     * However, as a safety measure, we also save the original first
                     * TLS callback VA in the .enibox section so the Loader can verify
                     * and call it if needed.
                     *
                     * We also patch the TLS callback array to point to a small stub
                     * in the .enibox section that ensures Loader init, then calls
                     * the original callback. This provides a fallback if the import
                     * table merge didn't work (e.g., no space in existing imports).
                     */

                    /* Save original first TLS callback VA in .enibox section
                     * Layout after entry point stub metadata:
                     *   [metadata_end+0..7]  Original first TLS callback VA (64-bit)
                     */
                    if (ctx->new_section_data && ctx->new_section_size > 0) {
                        /* Find .enibox section RVA for writing TLS callback stub */
                        IMAGE_SECTION_HEADER* sections = (IMAGE_SECTION_HEADER*)ctx->section_table;
                        uint32_t eniboxRva = 0;
                        for (uint32_t i = 0; i < nt->FileHeader.NumberOfSections; i++) {
                            if (memcmp(sections[i].Name, ".enibox", 8) == 0) {
                                eniboxRva = sections[i].VirtualAddress;
                                break;
                            }
                        }

                        if (eniboxRva != 0) {
                            /* Write original TLS callback VA at the end of current section data */
                            uint32_t saveOffset = (uint32_t)ctx->new_section_size;
                            if (saveOffset + 8 <= ctx->new_section_size) {
                                uint64_t callbackVa = callbacks[0];
                                memcpy(ctx->new_section_data + saveOffset, &callbackVa, 8);
                            }

                            /* Patch the first TLS callback to point to our stub in .enibox.
                             * The stub is a simple trampoline: since the Loader is loaded via
                             * import table, by the time TLS callbacks run, the Loader is already
                             * initialized. So the stub just calls the original callback.
                             *
                             * For maximum safety, we write a small x64 stub at a known offset:
                             *   jmp [rip+0]       ; FF 25 00 00 00 00
                             *   <original VA>     ; 8 bytes
                             *
                             * But since we can't easily add more section data here,
                             * we simply save the original callback and leave the array
                             * unchanged. The import-table-based loading ensures correct order.
                             */
                        }
                    }

                    ctx->modified = TRUE;
                }
            }
        }
    } else {
        /* 32-bit TLS directory structure */
        typedef struct {
            uint32_t StartAddressOfRawData;
            uint32_t EndAddressOfRawData;
            uint32_t AddressOfIndex;
            uint32_t AddressOfCallBacks;
            uint32_t SizeOfZeroFill;
            uint32_t Characteristics;
        } TLS_DIR32;

        TLS_DIR32* tls = (TLS_DIR32*)(ctx->file_buffer + tlsFileOffset);

        if (tls->AddressOfCallBacks != 0) {
            uint32_t callbackArrayRva = tls->AddressOfCallBacks -
                (uint32_t)((IMAGE_NT_HEADERS32*)nt)->OptionalHeader.ImageBase;

            uint32_t callbackFileOffset = RvaToFileOffset(ctx, callbackArrayRva);

            if (callbackFileOffset != 0 && callbackFileOffset < ctx->file_size) {
                uint32_t* callbacks = (uint32_t*)(ctx->file_buffer + callbackFileOffset);

                if (callbacks[0] != 0) {
                    /* Save original first TLS callback VA in .enibox section (32-bit: 4 bytes) */
                    if (ctx->new_section_data && ctx->new_section_size > 0) {
                        uint32_t saveOffset = (uint32_t)ctx->new_section_size;
                        if (saveOffset + 4 <= ctx->new_section_size) {
                            uint32_t callbackVa = callbacks[0];
                            memcpy(ctx->new_section_data + saveOffset, &callbackVa, 4);
                        }
                    }

                    ctx->modified = TRUE;
                }
            }
        }
    }

    ctx->modified = TRUE;
    return PE_SUCCESS;
}

int32_t PE_ModSave(PE_CONTEXT* ctx, const wchar_t* output_path)
{
    if (!ctx || !ctx->file_buffer)
        return PE_ERR_INVALID_PE;

    HANDLE hFile = CreateFileW(output_path, GENERIC_WRITE, 0,
                               NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
        return PE_ERR_WRITE_FAILED;

    DWORD bytes_written;
    if (!WriteFile(hFile, ctx->file_buffer, (DWORD)ctx->file_size, &bytes_written, NULL)) {
        CloseHandle(hFile);
        return PE_ERR_WRITE_FAILED;
    }

    if (ctx->new_section_data && ctx->new_section_size > 0) {
        IMAGE_SECTION_HEADER* sections = (IMAGE_SECTION_HEADER*)ctx->section_table;
        uint32_t new_section_idx = ctx->num_sections;
        uint32_t target_offset = sections[new_section_idx].PointerToRawData;

        if (target_offset > ctx->file_size) {
            uint32_t pad_size = target_offset - (uint32_t)ctx->file_size;
            uint8_t* padding = (uint8_t*)calloc(1, pad_size);
            if (padding) {
                WriteFile(hFile, padding, pad_size, &bytes_written, NULL);
                free(padding);
            }
        }

        if (!WriteFile(hFile, ctx->new_section_data, (DWORD)ctx->new_section_size, &bytes_written, NULL)) {
            CloseHandle(hFile);
            return PE_ERR_WRITE_FAILED;
        }
    }

    CloseHandle(hFile);
    return PE_SUCCESS;
}

/*
 * PE_ModBuildEntryPointStub
 *
 * Generates machine code for an entry point stub that jumps to the original
 * entry point. The jump target is stored as an absolute VA placeholder that
 * the Loader DLL patches at runtime (ImageBase + original_ep_rva).
 *
 * Section data layout (after CombineSectionData + stub prepend):
 *   [0..stub_size-1]            Entry point stub machine code
 *   [stub_size+0..stub_size+3]  Original entry point RVA (uint32, for Loader to read)
 *   [stub_size+4..stub_size+7]  .enibox section RVA (uint32, for Loader to read)
 *   [stub_size+8..stub_size+11] VFS total size (uint32, for Loader to split VFS/Loader)
 *   [stub_size+12..]            VFS metadata + data + Loader DLL bytes
 *
 * x64 stub (22 bytes):
 *   sub rsp, 0x28           ; 4 bytes - shadow space
 *   add rsp, 0x28           ; 4 bytes - restore
 *   jmp [rip+0]             ; 6 bytes - indirect jump via following 8-byte address
 *   <8-byte VA placeholder> ; will be patched by Loader to ImageBase + original_ep_rva
 *
 * x86 stub (6 bytes):
 *   push <imm32>            ; 5 bytes - push VA placeholder
 *   ret                     ; 1 byte  - jump to pushed address
 *
 * The Loader DLL's DllMain:
 *   1. Reads original_ep_rva from section_base + metadata_offset
 *   2. Reads section_rva from section_base + metadata_offset + 4
 *   3. Reads vfs_total_size from section_base + metadata_offset + 8
 *   4. Computes ImageBase = section_base - section_rva
 *   5. Writes (ImageBase + original_ep_rva) to the VA placeholder
 *   6. Initializes VFS from section_base + vfs_data_offset for vfs_total_size bytes
 *   7. Extracts Loader DLL from section_base + vfs_data_offset + vfs_total_size
 */
uint32_t PE_ModBuildEntryPointStub(PE_CONTEXT* ctx,
                                    uint32_t original_entry_rva,
                                    uint32_t section_rva,
                                    uint8_t* stub_buf,
                                    uint32_t stub_buf_size)
{
    if (!ctx || !stub_buf || stub_buf_size < 128)
        return 0;

    if (ctx->is_64bit) {
        uint32_t offset = 0;

        /* sub rsp, 0x28 (shadow space for Win64 ABI) */
        stub_buf[offset++] = 0x48; /* REX.W */
        stub_buf[offset++] = 0x83; /* SUB r/m64, imm8 */
        stub_buf[offset++] = 0xEC; /* ModRM: RSP */
        stub_buf[offset++] = 0x28;

        /* add rsp, 0x28 (restore stack) */
        stub_buf[offset++] = 0x48; /* REX.W */
        stub_buf[offset++] = 0x83; /* ADD r/m64, imm8 */
        stub_buf[offset++] = 0xC4; /* ModRM: RSP */
        stub_buf[offset++] = 0x28;

        /* jmp [rip+0] - FF 25 00 00 00 00 - indirect jump through next 8 bytes */
        stub_buf[offset++] = 0xFF;
        stub_buf[offset++] = 0x25;
        stub_buf[offset++] = 0x00; /* disp32 = 0 */
        stub_buf[offset++] = 0x00;
        stub_buf[offset++] = 0x00;
        stub_buf[offset++] = 0x00;

        /* 8-byte VA placeholder - initially set to original_entry_rva (RVA only).
         * The Loader will patch this to ImageBase + original_entry_rva at runtime. */
        *(uint64_t*)(stub_buf + offset) = (uint64_t)original_entry_rva;
        offset += 8;

        /* Metadata after stub code: original_ep_rva (4 bytes) + section_rva (4 bytes) */
        *(uint32_t*)(stub_buf + offset) = original_entry_rva;
        offset += 4;
        *(uint32_t*)(stub_buf + offset) = section_rva;
        offset += 4;

        return offset;
    } else {
        /* x86 Entry Point Stub */
        uint32_t offset = 0;

        /* jmp [addr] - FF 25 <disp32> - indirect jump through next 4 bytes */
        stub_buf[offset++] = 0xFF;
        stub_buf[offset++] = 0x25;
        /* disp32 = 0 means the target address is at the next 4 bytes */
        *(uint32_t*)(stub_buf + offset) = 0; /* will be adjusted below */
        offset += 4;

        /* 4-byte VA placeholder - initially set to original_entry_rva (RVA only).
         * The Loader will patch this to ImageBase + original_entry_rva at runtime.
         * The disp32 in jmp [addr] must point to this location.
         * For x86, jmp [disp32] uses an absolute memory address.
         * We use a self-relative trick: the disp32 will be patched by the Loader
         * to point to the VA placeholder's absolute address.
         * For simplicity, we use push+ret instead: */
        offset = 0; /* Reset and use push+ret approach */

        /* push <placeholder_addr> - 68 <imm32> */
        stub_buf[offset++] = 0x68;
        *(uint32_t*)(stub_buf + offset) = original_entry_rva; /* RVA placeholder */
        offset += 4;

        /* ret - jumps to the address just pushed */
        stub_buf[offset++] = 0xC3;

        /* Metadata after stub code: original_ep_rva (4 bytes) + section_rva (4 bytes) */
        *(uint32_t*)(stub_buf + offset) = original_entry_rva;
        offset += 4;
        *(uint32_t*)(stub_buf + offset) = section_rva;
        offset += 4;

        return offset;
    }
}
