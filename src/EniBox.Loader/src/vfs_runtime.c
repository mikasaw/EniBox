#include "vfs_runtime.h"
#include "vfs_hashtable.h"
#include "vfs_handle.h"
#include "lzma_dec.h"
#include "crc32.h"
#include "loader_errors.h"
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

static VFS_CONTEXT g_vfs_ctx = {0};

/* 字符串池槽位校验：name_offset 必须落在池内且该位置字符串在池结束前
 * 有 NUL 终止，否则后续 strlen/strcmp 会越池读。 */
static BOOL VFS_PoolStringValid(const char* pool, uint64_t pool_size, uint32_t name_offset) {
    if ((uint64_t)name_offset >= pool_size) return FALSE;
    uint64_t remaining = pool_size - name_offset;
    for (uint64_t i = 0; i < remaining; i++) {
        if (pool[name_offset + i] == '\0') return TRUE;
    }
    return FALSE;
}

int32_t VFS_Initialize(uint8_t* section_base, uint32_t section_size) {
    if (!section_base || section_size < sizeof(VFS_HEADER)) return VFS_ERR_INVALID_PARAM;
    VFS_HEADER* header = (VFS_HEADER*)section_base;
    if (header->magic != VFS_MAGIC) return VFS_ERR_INVALID_MAGIC;
    if (header->version < VFS_VERSION) return VFS_ERR_VERSION;

    /* CRC 区间按 0x00 字节参与计算（与旧「清零再算」逐位等价，产物兼容
     * 无需重封）：校验全程不再对 section 做任何写，多进程共享同一 blob
     * 镜像时不存在写窗口。 */
    uint32_t computed = CRC32_ComputeZeroed(section_base, section_size, (uint32_t)offsetof(VFS_HEADER, checksum), sizeof(uint32_t));
    if (computed != header->checksum) return VFS_ERR_CHECKSUM;

    /* CRC 只证明完整性（可被重算伪造），不证明字段值可信：派生任何指针
     * 前必须把全部区间对照 section_size 断言，否则损坏/恶意产物可把
     * dirs/files/data_region 指到节外（越界读/信息泄露）。blob 布局：
     * [header][元数据(目录+文件+字符串池)][data]['EREG' 注册表区]。 */
    uint8_t* meta_base = section_base + header->metadata_offset;
    VFS_DIR_ENTRY* dirs = (VFS_DIR_ENTRY*)(meta_base + sizeof(VFS_HEADER));
    VFS_FILE_ENTRY* files = (VFS_FILE_ENTRY*)(meta_base + sizeof(VFS_HEADER) + (uint64_t)header->dir_count * sizeof(VFS_DIR_ENTRY));
    const char* pool = (const char*)(meta_base + sizeof(VFS_HEADER) + (uint64_t)header->dir_count * sizeof(VFS_DIR_ENTRY) + (uint64_t)header->file_count * sizeof(VFS_FILE_ENTRY));
    uint64_t meta_end = (uint64_t)header->metadata_offset + sizeof(VFS_HEADER)
        + (uint64_t)header->dir_count * sizeof(VFS_DIR_ENTRY)
        + (uint64_t)header->file_count * sizeof(VFS_FILE_ENTRY);
    if (meta_end > header->data_offset
        || (uint64_t)header->data_offset + header->data_size > section_size
        || (uint64_t)header->registry_offset + header->registry_size > section_size) {
        return VFS_ERR_INVALID_PARAM;
    }
    uint64_t pool_size = (uint64_t)header->data_offset - meta_end;
    for (uint32_t i = 0; i < header->dir_count; i++) {
        if (!VFS_PoolStringValid(pool, pool_size, dirs[i].name_offset)) return VFS_ERR_INVALID_PARAM;
    }
    for (uint32_t i = 0; i < header->file_count; i++) {
        if (!VFS_PoolStringValid(pool, pool_size, files[i].name_offset)) return VFS_ERR_INVALID_PARAM;
        if ((uint64_t)files[i].data_offset + files[i].data_size > header->data_size) return VFS_ERR_INVALID_PARAM;
    }

    g_vfs_ctx.header = header;
    g_vfs_ctx.data_region = section_base + header->data_offset;
    g_vfs_ctx.dirs = dirs;
    g_vfs_ctx.files = files;
    g_vfs_ctx.string_pool = pool;

    InitializeCriticalSection(&g_vfs_ctx.lock);
    int32_t result = VFS_HashTableBuild(&g_vfs_ctx);
    if (result != 0) { VFS_HashTableFree(&g_vfs_ctx); DeleteCriticalSection(&g_vfs_ctx.lock); return VFS_ERR_HASHTABLE_INIT; }
    result = VFS_HandleTableInit();
    if (result != 0) { VFS_HashTableFree(&g_vfs_ctx); DeleteCriticalSection(&g_vfs_ctx.lock); return VFS_ERR_HANDLE_INIT; }
    g_vfs_ctx.initialized = TRUE;
    return LOADER_OK;
}

void VFS_Finalize(void) {
    if (!g_vfs_ctx.initialized) return;
    VFS_HandleTableCleanup();
    VFS_HashTableFree(&g_vfs_ctx);
    DeleteCriticalSection(&g_vfs_ctx.lock);
    g_vfs_ctx.initialized = FALSE;
    g_vfs_ctx.header = NULL;
}

VFS_CONTEXT* VFS_GetContext(void) { return g_vfs_ctx.initialized ? &g_vfs_ctx : NULL; }

VFS_FILE_ENTRY* VFS_LookupFile(const char* path) {
    VFS_CONTEXT* ctx = VFS_GetContext();
    if (!ctx || !path) return NULL;
    VFS_HASH_ENTRY* entry = VFS_HashTableLookup(ctx, path);
    if (entry && entry->file_index < ctx->header->file_count) return &ctx->files[entry->file_index];
    return NULL;
}

VFS_FILE_ENTRY* VFS_LookupFileW(const wchar_t* path) {
    if (!path) return NULL;
    char narrow[260];
    VFS_WideToNarrow(path, narrow, 260);
    return VFS_LookupFile(narrow);
}

int32_t VFS_ReadFile(VFS_FILE_HANDLE* handle, void* buffer, uint32_t bytes_to_read, uint32_t* bytes_read) {
    if (!handle || !buffer || !bytes_read) return VFS_ERR_INVALID_PARAM;
    VFS_CONTEXT* ctx = VFS_GetContext();
    if (!ctx) return VFS_ERR_NULL_CONTEXT;
    if (handle->file_index >= ctx->header->file_count) return VFS_ERR_INVALID_PARAM;
    VFS_FILE_ENTRY* file = &ctx->files[handle->file_index];
    if (file->is_compressed && !handle->decompressed) {
        int32_t result = VFS_DecompressFile(handle);
        if (result != 0) return result;
    }
    const uint8_t* data;
    uint32_t data_size;
    if (file->is_compressed && handle->decompressed) {
        data = handle->decompressed; data_size = handle->decompressed_size;
    } else {
        data = ctx->data_region + file->data_offset; data_size = file->original_size;
    }
    if (handle->current_pos >= data_size) { *bytes_read = 0; return 0; }
    uint32_t available = data_size - (uint32_t)handle->current_pos;
    uint32_t to_read = bytes_to_read < available ? bytes_to_read : available;
    memcpy(buffer, data + handle->current_pos, to_read);
    handle->current_pos += to_read;
    *bytes_read = to_read;
    return 0;
}

uint32_t VFS_GetFileSize(VFS_FILE_HANDLE* handle) {
    if (!handle) return 0;
    VFS_CONTEXT* ctx = VFS_GetContext();
    if (!ctx || handle->file_index >= ctx->header->file_count) return 0;
    return ctx->files[handle->file_index].original_size;
}

int32_t VFS_DecompressFile(VFS_FILE_HANDLE* handle) {
    if (!handle) return VFS_ERR_INVALID_PARAM;
    VFS_CONTEXT* ctx = VFS_GetContext();
    if (!ctx) return VFS_ERR_NULL_CONTEXT;
    if (handle->file_index >= ctx->header->file_count) return VFS_ERR_INVALID_PARAM;
    VFS_FILE_ENTRY* file = &ctx->files[handle->file_index];
    if (!file->is_compressed) return LOADER_OK;
    if (handle->decompressed) return LOADER_OK;
    /* 懒解压锁内 double-check：两线程同时首读同一句柄时,无锁会各自
     * VirtualAlloc 再互相覆盖——前一块泄漏且 decompressed_size 与最终
     * 指针失配。解压在锁内全局串行是一次性代价,缓存后不再进锁。 */
    int32_t result = LOADER_OK;
    EnterCriticalSection(&ctx->lock);
    if (!handle->decompressed) {
        handle->decompressed = (uint8_t*)VirtualAlloc(NULL, file->original_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!handle->decompressed) {
            result = VFS_ERR_NO_MEMORY;
        } else {
            handle->decompressed_size = file->original_size;
            uint32_t output_size = file->original_size;
            int32_t dec = LzmaDec_Decompress(ctx->data_region + file->data_offset, file->data_size, handle->decompressed, &output_size);
            if (dec != 0) {
                VirtualFree(handle->decompressed, 0, MEM_RELEASE);
                handle->decompressed = NULL;
                handle->decompressed_size = 0;
                result = VFS_ERR_DECOMPRESS;
            } else {
                /* 采用解码器写回的实际输出长度：损坏产物的声明尺寸可能与实际
                 * 解出字节数不符，沿用 original_size 会把尾部零页当文件内容返回。 */
                handle->decompressed_size = output_size;
            }
        }
    }
    LeaveCriticalSection(&ctx->lock);
    return result;
}

void VFS_NormalizePath(char* path, uint32_t size) {
    if (!path) return;
    uint32_t len = (uint32_t)strlen(path);
    for (uint32_t i = 0; i < len; i++) {
        if (path[i] == '/') path[i] = '\\';
        if (path[i] >= 'a' && path[i] <= 'z') path[i] = (char)(path[i] - 32);
    }
    if (len > 0 && path[0] == '\\') { memmove(path, path + 1, len); path[len - 1] = '\0'; }
}

void VFS_NormalizePathW(wchar_t* path, uint32_t size) {
    if (!path) return;
    uint32_t len = (uint32_t)wcslen(path);
    for (uint32_t i = 0; i < len; i++) {
        if (path[i] == L'/') path[i] = L'\\';
        if (path[i] >= L'a' && path[i] <= L'z') path[i] = (wchar_t)(path[i] - 32);
    }
    if (len > 0 && path[0] == L'\\') { memmove(path, path + 1, len * sizeof(wchar_t)); path[len - 1] = L'\0'; }
}

void VFS_WideToNarrow(const wchar_t* wide, char* narrow, uint32_t size) {
    if (!wide || !narrow || size == 0) return;
    WideCharToMultiByte(CP_ACP, 0, wide, -1, narrow, size, NULL, NULL);
}
