#include "vfs_handle.h"
#include <stdlib.h>
#include <string.h>

#define MAX_VIRTUAL_HANDLES 4096
#define VIRTUAL_HANDLE_BASE 0xFFFF0000

static VFS_FILE_HANDLE g_handle_table[MAX_VIRTUAL_HANDLES];
static BOOL g_handle_used[MAX_VIRTUAL_HANDLES];
static uint32_t g_handle_count = 0;
static CRITICAL_SECTION g_handle_lock;
/* 僵尸标志：Cleanup 之后表与临界区已销毁,任何误调用（迟到的钩子/析构
 * 顺序问题）不得再触碰已删除的临界区,直接失败返回。 */
static BOOL g_handle_table_finalized = TRUE;

int32_t VFS_HandleTableInit(void) {
    memset(g_handle_table, 0, sizeof(g_handle_table));
    memset(g_handle_used, 0, sizeof(g_handle_used));
    g_handle_count = 0;
    g_handle_table_finalized = FALSE;
    InitializeCriticalSection(&g_handle_lock);
    return 0;
}

VFS_FILE_HANDLE* VFS_HandleAlloc(uint32_t file_index, DWORD access_mode, DWORD share_mode) {
    if (g_handle_table_finalized) return NULL;
    EnterCriticalSection(&g_handle_lock);
    for (uint32_t i = 0; i < MAX_VIRTUAL_HANDLES; i++) {
        if (!g_handle_used[i]) {
            g_handle_used[i] = TRUE;
            g_handle_table[i].file_index = file_index;
            g_handle_table[i].current_pos = 0;
            g_handle_table[i].decompressed = NULL;
            g_handle_table[i].decompressed_size = 0;
            g_handle_table[i].access_mode = access_mode;
            g_handle_table[i].share_mode = share_mode;
            g_handle_table[i].is_virtual = TRUE;
            g_handle_count++;
            LeaveCriticalSection(&g_handle_lock);
            return &g_handle_table[i];
        }
    }
    LeaveCriticalSection(&g_handle_lock);
    return NULL;
}

VFS_FILE_HANDLE* VFS_HandleFromOsHandle(HANDLE hFile) {
    if (g_handle_table_finalized) return NULL;
    if (!VFS_IsVirtualHandle(hFile)) return NULL;
    uint32_t index = (uint32_t)((uintptr_t)hFile - VIRTUAL_HANDLE_BASE);
    if (index >= MAX_VIRTUAL_HANDLES) return NULL;
    EnterCriticalSection(&g_handle_lock);
    if (!g_handle_used[index]) {
        LeaveCriticalSection(&g_handle_lock);
        return NULL;
    }
    LeaveCriticalSection(&g_handle_lock);
    return &g_handle_table[index];
}

void VFS_HandleFree(VFS_FILE_HANDLE* handle) {
    if (!handle || g_handle_table_finalized) return;
    uint32_t index = (uint32_t)(handle - g_handle_table);
    if (index >= MAX_VIRTUAL_HANDLES) return;
    EnterCriticalSection(&g_handle_lock);
    /* 双 Close/重复 Free 防护：used 已清的槽再进会令 g_handle_count 下溢 */
    if (!g_handle_used[index]) {
        LeaveCriticalSection(&g_handle_lock);
        return;
    }
    if (handle->decompressed) {
        VirtualFree(handle->decompressed, 0, MEM_RELEASE);
        handle->decompressed = NULL;
    }
    g_handle_used[index] = FALSE;
    g_handle_count--;
    LeaveCriticalSection(&g_handle_lock);
}

HANDLE VFS_HandleToOsHandle(VFS_FILE_HANDLE* handle) {
    if (!handle) return INVALID_HANDLE_VALUE;
    uint32_t index = (uint32_t)(handle - g_handle_table);
    if (index >= MAX_VIRTUAL_HANDLES) return INVALID_HANDLE_VALUE;
    return (HANDLE)(uintptr_t)(VIRTUAL_HANDLE_BASE + index);
}

BOOL VFS_IsVirtualHandle(HANDLE hFile) {
    uintptr_t val = (uintptr_t)hFile;
    return (val >= VIRTUAL_HANDLE_BASE && val < VIRTUAL_HANDLE_BASE + MAX_VIRTUAL_HANDLES);
}

/* ---- 活跃句柄遍历（供 hook 层判断地址是否落在某解压缓存区间）----
 * 已知限制（文档化,不改）：遍历返回的是表内裸指针,无引用计数——并发
 * CloseHandle+UnmapViewOfFile 属应用层 UB（真实 Win32 同样未定义）,
 * 彻底修需槽级引用计数,影响面过大。僵尸标志保证 Cleanup 后不再进入
 * 已删除的临界区。 */
VFS_FILE_HANDLE* VFS_FindFirstVirtualHandle(void) {
    if (g_handle_table_finalized) return NULL;
    EnterCriticalSection(&g_handle_lock);
    for (uint32_t i = 0; i < MAX_VIRTUAL_HANDLES; i++) {
        if (g_handle_used[i]) {
            LeaveCriticalSection(&g_handle_lock);
            return &g_handle_table[i];
        }
    }
    LeaveCriticalSection(&g_handle_lock);
    return NULL;
}

VFS_FILE_HANDLE* VFS_NextVirtualHandle(VFS_FILE_HANDLE* handle) {
    if (!handle || g_handle_table_finalized) return NULL;
    uint32_t index = (uint32_t)(handle - g_handle_table) + 1;
    if (index >= MAX_VIRTUAL_HANDLES) return NULL;
    EnterCriticalSection(&g_handle_lock);
    for (uint32_t i = index; i < MAX_VIRTUAL_HANDLES; i++) {
        if (g_handle_used[i]) {
            LeaveCriticalSection(&g_handle_lock);
            return &g_handle_table[i];
        }
    }
    LeaveCriticalSection(&g_handle_lock);
    return NULL;
}

void VFS_HandleTableCleanup(void) {
    if (g_handle_table_finalized) return;
    EnterCriticalSection(&g_handle_lock);
    for (uint32_t i = 0; i < MAX_VIRTUAL_HANDLES; i++) {
        if (g_handle_used[i]) {
            if (g_handle_table[i].decompressed) {
                VirtualFree(g_handle_table[i].decompressed, 0, MEM_RELEASE);
                g_handle_table[i].decompressed = NULL;
            }
            g_handle_used[i] = FALSE;
        }
    }
    g_handle_count = 0;
    g_handle_table_finalized = TRUE;
    LeaveCriticalSection(&g_handle_lock);
    DeleteCriticalSection(&g_handle_lock);
}
