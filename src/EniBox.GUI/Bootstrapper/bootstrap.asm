; ---------------------------------------------------------------------------
; EniBox packed-image bootstrap (x64, position-independent, no imports)
;
; Executes at the packed EXE's entry point (EP is redirected here by PeTool).
;   1. LoadLibraryA("EniBox.Loader.dll") — the sidecar next to the EXE.
;   2. Sidecar missing (AV quarantine, partial deployment): recover by
;      extracting the Loader DLL bytes embedded in the .enibox section to
;      %TEMP%\EniBoxLoaderRecover-<pid>.dll (ANSI APIs) and loading that.
;   3. Recovery also fails: ExitProcess(0xE0000001) — a searchable failure
;      instead of jumping through an unpatched RVA (0xC0000005).
;   4. Success: jump to ImageBase + ep_rva. The Loader's DllMain (VFS init +
;      hooks) has completed inside the LoadLibrary* call before it returns,
;      so the real entry point runs fully virtualized.
;
; All APIs resolve through PEB -> kernel32 -> GetProcAddress; ANSI flavors
; throughout (TEMP path round-trips through the same code page, safe).
; Strings live inside the proc's COMDAT so the linked .text is one
; self-contained blob that PackService embeds verbatim.
;
; .enibox layout contract v2 (offsets from section start):
;   [0..1023]    this bootstrap (code + strings), written by PackService
;   [1024..1031] placeholder (kept for layout compatibility; ep RVA)
;   [1032..1035] original entry point RVA   (written by PeTool)
;   [1036..1039] .enibox section RVA        (written by PeTool)
;   [1040..1043] config flags               (written by PackService)
;   [1044..1047] vfs_total_size
;   [1048..1051] loader_total_size
;   [1056..]     VFS metadata + VFS data + Loader DLL bytes
;
; Stack frame: the process EP enters with rsp%16==8 (RtlUserThreadStart),
; so the frame size keeps an 8 mod 16 residue — after sub, every outgoing
; call executes with rsp%16==0 per the ABI (movaps in LoadLibraryA depends on it):
;   [rsp+20h..3Fh] outgoing-arg slots (params 5..7 of CreateFileA etc.)
;   [rsp+40h..143h] path buffer (260 bytes)
;   [rsp+148h..157h] decimal-digit scratch
; ---------------------------------------------------------------------------

OFF_EP_RVA       equ 1032
OFF_VFS_TOTAL    equ 1044
OFF_LOADER_TOTAL equ 1048
OFF_DATA         equ 1056

EXIT_LOADER_MISSING equ 0E0000001h

FRAME_SIZE   equ 168h  ; 0x8 mod 16: EP enters with rsp%16==8, this realigns calls to the ABI
BUF_PATH     equ 40h
BUF_DIGITS   equ 148h

.code
bootstrap proc
        sub     rsp, FRAME_SIZE

        ; ---- PEB walk: r12 = kernel32 base, r15 = EXE base
        mov     rax, gs:[60h]
        mov     rax, [rax+18h]          ; PEB->Ldr
        mov     rax, [rax+20h]          ; InMemoryOrderModuleList.Flink -> exe
        mov     rcx, [rax]              ; -> ntdll
        mov     rcx, [rcx]              ; -> kernel32
        mov     r12, [rcx+20h]          ; kernel32 DllBase
        mov     r15, [rax+20h]          ; EXE DllBase

        ; ---- locate .enibox section -> r13 = section VA
        mov     r13, r15                ; fallback (fails safely later)
        mov     eax, [r15+3Ch]          ; e_lfanew
        movsxd  rax, eax
        movzx   edx, word ptr [r15+rax+14h]  ; SizeOfOptionalHeader
        lea     r10, [r15+rax+18h]           ; FileHeader
        add     r10, rdx                      ; section table
        movzx   r8d, word ptr [r15+rax+6]     ; NumberOfSections
        test    r8d, r8d
        jz      sec_done
find_sec:
        cmp     dword ptr [r10], 696E652Eh    ; ".eni" (LE)
        je      sec_hit
        add     r10, 28h
        dec     r8d
        jnz     find_sec
        jmp     sec_done
sec_hit:
        mov     eax, [r10+0Ch]          ; VirtualAddress
        add     r13, rax
sec_done:

        ; ---- resolve GetProcAddress -> r14
        lea     rdi, szGetProcAddress
        call    resolve_export
        test    rax, rax
        jz      fatal
        mov     r14, rax

        ; ---- 1) LoadLibraryA("EniBox.Loader.dll")
        lea     rdx, szLoadLibraryA
        call    get_proc
        test    rax, rax
        jz      fatal
        lea     rcx, szSidecar
        call    rax
        test    rax, rax
        jnz     loaded

        ; ---- 2) recover via %TEMP% extraction
        lea     rdx, szGetTempPathA
        call    get_proc
        test    rax, rax
        jz      fatal
        mov     ecx, 104h               ; nBufferLength (chars)
        lea     rdx, [rsp+BUF_PATH]     ; lpBuffer
        call    rax
        test    eax, eax
        jz      fatal

        ; rdi = end of path (eax chars returned by GetTempPathA)
        lea     rdi, [rsp+BUF_PATH]
        movsxd  rax, eax
        add     rdi, rax
        ; append "EniBoxLoaderRecover-"
        lea     rsi, szRecover
app1:
        mov     al, [rsi]
        test    al, al
        jz      app1_done
        mov     [rdi], al
        inc     rdi
        inc     rsi
        jmp     app1
app1_done:
        ; append decimal pid (digits land reversed; emit forward)
        mov     eax, dword ptr gs:[40h]  ; TEB ClientId -> CurrentProcessId
        lea     rsi, [rsp+BUF_DIGITS]
        mov     r10, rsi
conv:
        xor     edx, edx
        mov     r11d, 10
        div     r11d
        add     dl, '0'
        mov     [rsi], dl
        inc     rsi
        test    eax, eax
        jnz     conv
emit:
        dec     rsi
        mov     al, [rsi]
        mov     [rdi], al
        inc     rdi
        cmp     rsi, r10
        ja      emit
        ; append ".dll\0"
        lea     rsi, szDotDll
app2:
        mov     al, [rsi]
        mov     [rdi], al
        inc     rdi
        inc     rsi
        test    al, al
        jnz     app2

        ; CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, NORMAL, NULL)
        lea     rdx, szCreateFileA
        call    get_proc
        test    rax, rax
        jz      fatal
        lea     rcx, [rsp+BUF_PATH]
        mov     rdx, 40000000h          ; GENERIC_WRITE
        xor     r8d, r8d                ; no sharing
        xor     r9d, r9d                ; no security
        mov     dword ptr [rsp+20h], 2          ; CREATE_ALWAYS
        mov     dword ptr [rsp+28h], 80h        ; FILE_ATTRIBUTE_NORMAL
        mov     qword ptr [rsp+30h], 0          ; hTemplateFile
        call    rax
        cmp     rax, -1
        je      fatal
        mov     rbx, rax                ; hFile

        ; WriteFile(hFile, loaderBytes, loaderTotal, NULL, NULL)
        lea     rdx, szWriteFile
        call    get_proc
        test    rax, rax
        jz      fatal_close
        mov     r11, rax                ; WriteFile
        mov     r8d, [r13+OFF_VFS_TOTAL]
        mov     eax, [r13+OFF_LOADER_TOTAL]
        lea     rdx, [r13+OFF_DATA]
        add     rdx, r8                 ; rdx = embedded Loader DLL bytes
        mov     rcx, rbx                ; hFile
        mov     r8d, eax                ; byte count (zero-extended)
        xor     r9d, r9d                ; lpNumberOfBytesWritten = NULL (sync ok)
        mov     qword ptr [rsp+20h], 0  ; lpOverlapped
        call    r11
        test    eax, eax
        jz      fatal_close

        ; CloseHandle(hFile) — MANDATORY: the file was opened with
        ; dwShareMode = 0 (exclusive), LoadLibraryA cannot open it while we
        ; hold the handle (sharing violation -> recovery always failed).
        lea     rdx, szCloseHandle
        call    get_proc
        test    rax, rax
        jz      fatal
        mov     rcx, rbx
        call    rax

        ; LoadLibraryA(recovered path)
        lea     rdx, szLoadLibraryA
        call    get_proc
        test    rax, rax
        jz      fatal
        lea     rcx, [rsp+BUF_PATH]
        call    rax
        test    rax, rax
        jnz     loaded
        jmp     fatal

fatal_close:
        ; best-effort close, then fatal
        lea     rdx, szCloseHandle
        call    get_proc
        test    rax, rax
        jz      fatal
        mov     rcx, rbx
        call    rax

fatal:
        lea     rdx, szExitProcess
        call    get_proc
        test    rax, rax
        jz      fallback_ud2
        mov     ecx, EXIT_LOADER_MISSING
        call    rax
fallback_ud2:
        ud2

loaded:
        add     rsp, FRAME_SIZE
        mov     eax, [r13+OFF_EP_RVA]
        add     rax, r15
        jmp     rax

; ---- embedded strings (inside the COMDAT: one self-contained .text blob)
szGetProcAddress  db "GetProcAddress",0
szLoadLibraryA    db "LoadLibraryA",0
szSidecar         db "EniBox.Loader.dll",0
szExitProcess     db "ExitProcess",0
szGetTempPathA    db "GetTempPathA",0
szCreateFileA     db "CreateFileA",0
szWriteFile       db "WriteFile",0
szCloseHandle     db "CloseHandle",0
szRecover         db "EniBoxLoaderRecover-",0
szDotDll          db ".dll",0

bootstrap endp

; ---- get_proc: rdx = ANSI name -> rax = kernel32 proc (r14 = GetProcAddress)
get_proc proc
        mov     rcx, r12
        jmp     r14                     ; tail-call GetProcAddress(k32, name)
get_proc endp

; ---- resolve_export: rdi = ANSI name, r12 = kernel32 base -> rax (0 on fail)
resolve_export proc
        push    rbx
        push    rsi
        mov     eax, [r12+3Ch]
        movsxd  rax, eax
        mov     r9d, [r12+rax+88h]      ; export directory RVA
        test    r9d, r9d
        jz      re_fail
        movsxd  r9, r9d
        add     r9, r12                 ; export dir VA
        mov     r10d, [r9+18h]          ; NumberOfNames
        mov     r11d, [r9+20h]          ; AddressOfNames RVA
        movsxd  r11, r11d
        add     r11, r12
        xor     ebx, ebx
re_loop:
        cmp     ebx, r10d
        jae     re_fail
        movsxd  rax, dword ptr [r11+rbx*4]
        lea     rsi, [r12+rax]          ; candidate name
        mov     rdx, rdi
re_cmp:
        mov     al, [rsi]
        cmp     al, [rdx]
        jne     re_next
        test    al, al
        jz      re_hit
        inc     rsi
        inc     rdx
        jmp     re_cmp
re_next:
        inc     rbx
        jmp     re_loop
re_hit:
        mov     r8d, [r9+1Ch]           ; AddressOfFunctions RVA
        movsxd  r8, r8d
        add     r8, r12
        movsxd  rax, dword ptr [r8+rbx*4]
        add     rax, r12
        pop     rsi
        pop     rbx
        ret
re_fail:
        xor     eax, eax
        pop     rsi
        pop     rbx
        ret
resolve_export endp

end
