#ifndef VFS_HANDLE_H
#define VFS_HANDLE_H
#include "vfs_types.h"
int32_t VFS_HandleTableInit(void);
VFS_FILE_HANDLE* VFS_HandleAlloc(uint32_t file_index, DWORD access_mode, DWORD share_mode);
VFS_FILE_HANDLE* VFS_HandleFromOsHandle(HANDLE hFile);
void VFS_HandleFree(VFS_FILE_HANDLE* handle);
HANDLE VFS_HandleToOsHandle(VFS_FILE_HANDLE* handle);
BOOL VFS_IsVirtualHandle(HANDLE hFile);
/* 活跃虚拟句柄遍历：返回表内指针、无引用计数，Cleanup 后返回 NULL */
VFS_FILE_HANDLE* VFS_FindFirstVirtualHandle(void);
VFS_FILE_HANDLE* VFS_NextVirtualHandle(VFS_FILE_HANDLE* handle);
void VFS_HandleTableCleanup(void);
#endif
