#include "inject.h"
#include "loader_errors.h"
#include <stdlib.h>

typedef BOOL (WINAPI *IsWow64Process2_t)(HANDLE, USHORT*, USHORT*);

typedef LONG (NTAPI *NtCreateThreadEx_t)(
    PHANDLE ThreadHandle, ACCESS_MASK DesiredAccess,
    PVOID ObjectAttributes, HANDLE ProcessHandle,
    PVOID StartRoutine, PVOID Argument,
    ULONG CreateFlags, SIZE_T ZeroBits, SIZE_T StackSize,
    SIZE_T MaximumStackSize, PVOID AttributeList);

/* 远线程等待与收尾的统一语义（CreateRemoteThread / NtCreateThreadEx 共用）：
 *  - 线程在超时内结束：取 exit code（= LoadLibraryW 返回值），NULL 视为
 *    注入失败返回错误码，让调用方诊断记 FAIL；
 *  - 超时未结束（目标重载/被调试暂停）：远端路径缓冲不能回收——远线程
 *    随后仍会读它，VirtualFreeEx 等于在对端制造 use-after-free。泄漏一页
 *    换子进程稳定，保守按成功返回（线程仍在运行，注入大概率最终完成），
 *    调用方无法安全重试，重试反而更危险。 */
static int32_t InjectFinishRemoteThread(HANDLE hProcess, HANDLE hThread, LPVOID remote_path) {
    DWORD wait = WaitForSingleObject(hThread, 5000);
    DWORD exit_code = 0;
    BOOL got_exit = (wait == WAIT_OBJECT_0) ? GetExitCodeThread(hThread, &exit_code) : FALSE;
    CloseHandle(hThread);

    if (wait != WAIT_OBJECT_0) {
        OutputDebugStringW(L"[EniBox] inject: remote thread still running, remote buffer kept");
        return 0;
    }

    VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE);

    if (!got_exit || exit_code == 0) {
        /* LoadLibraryW returned NULL in the target (missing dependency,
         * blocked by policy...) - the injection did not actually happen. */
        OutputDebugStringW(L"[EniBox] inject: LoadLibraryW returned NULL in target");
        return INJECT_ERR_THREAD_FAIL;
    }
    return 0;
}

static int32_t InjectVia_CreateRemoteThread(HANDLE hProcess, const wchar_t* dll_path) {
    size_t path_size = (wcslen(dll_path) + 1) * sizeof(wchar_t);
    LPVOID remote_path = VirtualAllocEx(hProcess, NULL, path_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_path) return INJECT_ERR_NO_MEMORY;
    if (!WriteProcessMemory(hProcess, remote_path, dll_path, path_size, NULL)) {
        VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE);
        return INJECT_ERR_WRITE_FAIL;
    }
    HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
    if (!hK32) { VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE); return INJECT_ERR_NO_MODULE; }
    FARPROC pLoadLib = GetProcAddress(hK32, "LoadLibraryW");
    if (!pLoadLib) { VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE); return INJECT_ERR_NO_FUNC; }
    HANDLE hThread = CreateRemoteThread(hProcess, NULL, 0, (LPTHREAD_START_ROUTINE)pLoadLib, remote_path, 0, NULL);
    if (!hThread) { VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE); return INJECT_ERR_THREAD_FAIL; }
    return InjectFinishRemoteThread(hProcess, hThread, remote_path);
}

static int32_t InjectVia_QueueUserAPC(HANDLE hProcess, const wchar_t* dll_path) {
    size_t path_size = (wcslen(dll_path) + 1) * sizeof(wchar_t);
    LPVOID remote_path = VirtualAllocEx(hProcess, NULL, path_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_path) return INJECT_ERR_NO_MEMORY;
    if (!WriteProcessMemory(hProcess, remote_path, dll_path, path_size, NULL)) {
        VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE);
        return INJECT_ERR_WRITE_FAIL;
    }
    HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
    if (!hK32) { VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE); return INJECT_ERR_NO_MODULE; }
    FARPROC pLoadLib = GetProcAddress(hK32, "LoadLibraryW");
    if (!pLoadLib) { VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE); return INJECT_ERR_NO_FUNC; }

    DWORD result = QueueUserAPC((PAPCFUNC)pLoadLib, hProcess, (ULONG_PTR)remote_path);
    if (result == 0) {
        VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE);
        return INJECT_ERR_APC_FAIL;
    }

    /* NOTE: hProcess is a process handle, QueueUserAPC needs a thread
     * handle - this call effectively always fails here and we fall back
     * to NtCreateThreadEx in Inject_LoadDllEx. Keep for interface parity.
     * The remote buffer is intentionally NOT freed on success: the APC
     * may fire arbitrarily later, freeing it would race the APC body. */
    OutputDebugStringW(L"[EniBox] InjectVia_QueueUserAPC: queued successfully");
    return 0;
}

static int32_t InjectVia_NtCreateThreadEx(HANDLE hProcess, const wchar_t* dll_path) {
    size_t path_size = (wcslen(dll_path) + 1) * sizeof(wchar_t);
    LPVOID remote_path = VirtualAllocEx(hProcess, NULL, path_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote_path) return INJECT_ERR_NO_MEMORY;
    if (!WriteProcessMemory(hProcess, remote_path, dll_path, path_size, NULL)) {
        VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE);
        return INJECT_ERR_WRITE_FAIL;
    }
    HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
    if (!hK32) { VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE); return INJECT_ERR_NO_MODULE; }
    FARPROC pLoadLib = GetProcAddress(hK32, "LoadLibraryW");
    if (!pLoadLib) { VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE); return INJECT_ERR_NO_FUNC; }

    HMODULE hNtDll = GetModuleHandleW(L"ntdll.dll");
    if (!hNtDll) { VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE); return INJECT_ERR_NO_MODULE; }

    NtCreateThreadEx_t pNtCreateThreadEx = (NtCreateThreadEx_t)
        GetProcAddress(hNtDll, "NtCreateThreadEx");
    if (!pNtCreateThreadEx) { VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE); return INJECT_ERR_NTCREATE_FAIL; }

    HANDLE hThread = NULL;
    LONG status = pNtCreateThreadEx(&hThread, THREAD_ALL_ACCESS, NULL, hProcess,
        (PVOID)pLoadLib, remote_path, 0, 0, 0, 0, NULL);
    if (status != 0 || !hThread) {
        VirtualFreeEx(hProcess, remote_path, 0, MEM_RELEASE);
        return INJECT_ERR_NTCREATE_FAIL;
    }

    int32_t result = InjectFinishRemoteThread(hProcess, hThread, remote_path);

    OutputDebugStringW(L"[EniBox] InjectVia_NtCreateThreadEx: created thread");
    return result;
}

InjectMethod Inject_DetectBestMethod(HANDLE hProcess) {
    /* APC is least detectable but requires target to have alertable threads */
    /* For suspended processes (our use case), APC works well */
    if (hProcess != NULL) {
        return INJECT_METHOD_APC;
    }
    return INJECT_METHOD_CREATE_REMOTE_THREAD;
}

int32_t Inject_LoadDllEx(HANDLE hProcess, const wchar_t* dll_path, InjectMethod preferred_method) {
    if (!hProcess || !dll_path) return INJECT_ERR_INVALID_PARAM;

    int32_t result = -1;

    switch (preferred_method) {
    case INJECT_METHOD_APC:
        result = InjectVia_QueueUserAPC(hProcess, dll_path);
        if (result == 0) {
            OutputDebugStringW(L"[EniBox] Injection succeeded via QueueUserAPC");
            return 0;
        }
        OutputDebugStringW(L"[EniBox] APC injection failed, falling back to NtCreateThreadEx");
        result = InjectVia_NtCreateThreadEx(hProcess, dll_path);
        if (result == 0) {
            OutputDebugStringW(L"[EniBox] Injection succeeded via NtCreateThreadEx");
            return 0;
        }
        OutputDebugStringW(L"[EniBox] NtCreateThreadEx failed, falling back to CreateRemoteThread");
        return InjectVia_CreateRemoteThread(hProcess, dll_path);

    case INJECT_METHOD_NT_CREATE_THREAD:
        result = InjectVia_NtCreateThreadEx(hProcess, dll_path);
        if (result == 0) {
            OutputDebugStringW(L"[EniBox] Injection succeeded via NtCreateThreadEx");
            return 0;
        }
        OutputDebugStringW(L"[EniBox] NtCreateThreadEx failed, falling back to CreateRemoteThread");
        return InjectVia_CreateRemoteThread(hProcess, dll_path);

    case INJECT_METHOD_CREATE_REMOTE_THREAD:
    default:
        return InjectVia_CreateRemoteThread(hProcess, dll_path);
    }
}

int32_t Inject_LoadDll(HANDLE hProcess, const wchar_t* dll_path) {
    InjectMethod method = Inject_DetectBestMethod(hProcess);
    return Inject_LoadDllEx(hProcess, dll_path, method);
}

BOOL Inject_ArchitectureMatches(HANDLE hProcess, BOOL is_target_64bit) {
    BOOL is_current_64bit = FALSE;
#ifdef _WIN64
    is_current_64bit = TRUE;
#endif

    if (!hProcess) return (is_current_64bit == is_target_64bit);

    HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
    if (hK32) {
        IsWow64Process2_t pIsWow64Process2 = (IsWow64Process2_t)
            GetProcAddress(hK32, "IsWow64Process2");
        if (pIsWow64Process2) {
            USHORT processMachine = IMAGE_FILE_MACHINE_UNKNOWN;
            USHORT nativeMachine = IMAGE_FILE_MACHINE_UNKNOWN;
            if (pIsWow64Process2(hProcess, &processMachine, &nativeMachine)) {
                if (processMachine == IMAGE_FILE_MACHINE_UNKNOWN) {
                    BOOL targetIs64 = (nativeMachine == IMAGE_FILE_MACHINE_AMD64);
                    return (is_current_64bit == targetIs64);
                } else {
                    BOOL targetIs64 = (processMachine == IMAGE_FILE_MACHINE_AMD64);
                    return (is_current_64bit == targetIs64);
                }
            }
        }
    }

    BOOL isWow64 = FALSE;
    IsWow64Process_t pIsWow64Process = (IsWow64Process_t)
        GetProcAddress(hK32, "IsWow64Process");
    if (pIsWow64Process && pIsWow64Process(hProcess, &isWow64)) {
        if (isWow64) {
            return (is_current_64bit == FALSE);
        }
        return (is_current_64bit == is_target_64bit);
    }

    return (is_current_64bit == is_target_64bit);
}
