# Bootstrapper

packed 产物的入口引导块（x64 位置无关机器码，无导入表）。职责：

1. `LoadLibraryA("EniBox.Loader.dll")`（sidecar）。
2. sidecar 缺失（杀软隔离/部署不完整）时自恢复：从 .enibox 节内嵌的
   Loader DLL 字节提取到 `%TEMP%\EniBoxLoaderRecover-<pid>.dll` 并加载。
3. 恢复也失败则 `ExitProcess(0xE0000001)`（可检索的明确失败码，取代
   跳未 patch RVA 的 0xC0000005）。
4. 成功后跳 `ImageBase + ep_rva`（自算，无运行时 patch）。

全部 API 经 PEB → kernel32 → GetProcAddress 解析（ANSI 版）。

## 再生成 BootstrapperBytes.g.cs

改 `bootstrap.asm` 后：

```bat
cd src\EniBox.GUI\Bootstrapper
ml64 -nologo -c -Fo bootstrap.obj bootstrap.asm
link -nologo -dll -noentry -out:bootstrap_linked.dll bootstrap.obj
python regen_bootstrap.py     （提取 .text(VS 截断) → BootstrapperBytes.g.cs）
```

再 build GUI。`.text` 必须为单一自足 blob（字符串内联于 proc COMDAT，
不得落入 .rdata——若发现字符串跨段说明 asm 布局被破坏）。

## .enibox 布局契约 v2（自节起始）

| 偏移 | 内容 | 写入方 |
|---|---|---|
| [0..1023] | 本引导块（代码+字符串，806 字节） | PackService |
| [1024..1031] | placeholder（兼容保留字段，值=ep RVA） | PeTool |
| [1032..1035] | 原入口点 RVA | PeTool |
| [1036..1039] | .enibox 节 RVA | PeTool |
| [1040..1043] | 配置 flags | PackService |
| [1044..1047] | vfs_total_size | PackService |
| [1048..1051] | loader_total_size | PackService |
| [1056..] | VFS 元数据 + VFS 数据 + Loader DLL 字节 | PackService |

旧 v1 契约（bootstrap 288 / stub 208 / patch +167）已随 v2 退役；
Loader 侧读取偏移见 `loader_main.c`（1032/1036/1040/1044/1048/1056）。
