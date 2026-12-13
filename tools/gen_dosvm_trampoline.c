// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/gen_dosvm_trampoline.c —— 由 programs/dos/trampoline.nasm 生成
 *                                 kernel/include/arch/x86_64/dosvm/dosvm_trampoline.h
 * ============================================================================
 * 为什么生成字节数组而不是直接链 .asm 目标文件
 * ----------------------------------------------
 * kernel/Makefile 对每个 modules 下任意 .asm 强制 `-f elf64` 并链进高半区内核
 * 镜像。但 16 位实模式跳板必须在恒等映射的物理地址 0x70000 上执行（CR0.PG
 * 一清，高半区立刻不可见）。所以用 NASM `-f bin` + `org 0x70000` 编成扁平
 * 二进制，再把字节嵌进 C++ 数组，Tier1 组件启动时 memcpy 到 0x70000。
 * 不动链接脚本，也没有 KASLR 重定位要修。
 *
 * 生成的头文件是入库的，正常构建既不需要 NASM 也不需要本工具；只有 .nasm
 * 源码变了才重跑。
 *
 * 自检
 * ----
 *   * 扁平二进制非空且 < 4 KiB（要放在 GDT/IVT 区之下）
 *   * 尾部 gdt_desc 的 base 必须落在 [0x70000, 0x70000+len) 内
 * ==========================================================================*/
#include "skytool.h"
#include "skyproc.h"

#define LOW_BASE 0x70000ull
#define MAX_SIZE 0x1000u

static char *repo_root(const char *argv0)
{
    /* tools/bin/gen_dosvm_trampoline -> 仓库根（往上两级） */
    char *exe = sky_abspath(argv0);
    char *dir = sky_dirname(exe);
    char *up2 = sky_path_join(dir, "../..");
    char *root = sky_path_normalize(up2);
    free(up2);
    free(exe);
    free(dir);
    return root;
}

int main(int argc, char **argv)
{
    char *root_arg = NULL;
    sky_args_t a;
    sky_args_init(&a);
    sky_args_opt(&a, "--root", &root_arg, NULL);
    sky_args_parse(&a, argc, argv);

    char *root = root_arg ? sky_abspath(root_arg) : repo_root(argv[0]);
    char *src = sky_path_join(root, "programs/dos/trampoline.nasm");
    char *dst = sky_path_join(root,
                              "kernel/include/arch/x86_64/dosvm/dosvm_trampoline.h");
    char *tmp = sky_path_join(root, "programs/dos/.trampoline.bin.tmp");

    if (!sky_file_exists(src))
        sky_die("missing source: %s", src);

    /* NASM 必须和源文件在同一目录下跑（-o 用相对/绝对都行，这里给绝对路径）。 */
    char *log = sky_path_join(root, "programs/dos/.trampoline.nasm.log");
    char *argv_nasm[] = { (char *)"nasm", (char *)"-f", (char *)"bin",
                          (char *)"-Wall", (char *)"-Werror",
                          src, (char *)"-o", tmp, NULL };
    sky_proc_t p;
    if (sky_proc_spawn(&p, argv_nasm, NULL, log) != 0)
        sky_die("cannot spawn nasm");
    sky_proc_wait(&p, 60.0);
    if (!p.reaped || p.status != 0) {
        char *diag = sky_read_text(log);
        if (diag && *diag) fprintf(stderr, "NASM failed:\n%s", diag);
        else fprintf(stderr, "NASM failed (or not found on PATH; run this inside WSL)\n");
        free(diag);
        remove(tmp);
        remove(log);
        return 1;
    }
    remove(log);
    free(log);

    void *blob;
    size_t n;
    if (sky_read_file(tmp, &blob, &n) != 0)
        sky_die("cannot read %s", tmp);
    remove(tmp);

    if (n == 0) sky_die("empty trampoline blob");
    if (n > MAX_SIZE)
        sky_die("trampoline blob %zu B exceeds %u B budget; "
                "it would overwrite the GDT at +0x2000", n, MAX_SIZE);

    /* blob 结尾是 gdt_desc: dw limit; dq base。 */
    if (n < 10) sky_die("blob too small to hold gdt_desc");
    const unsigned char *d = (const unsigned char *)blob;
    const unsigned char *tail = d + (n - 10);
    uint64_t limit = (uint64_t)tail[0] | ((uint64_t)tail[1] << 8);
    uint64_t base = 0;
    for (int i = 0; i < 8; i++) base |= (uint64_t)tail[2 + i] << (8 * i);
    if (limit != 47 || !(base >= LOW_BASE && base < LOW_BASE + n))
        sky_die("gdt_desc sanity check failed: limit=%llu base=0x%llx",
                (unsigned long long)limit, (unsigned long long)base);

    sky_buf_t b;
    sky_buf_init(&b);
    sky_buf_puts(&b, "// SPDX-FileCopyrightText: 2026 Yo-yo-ooo\n");
    sky_buf_puts(&b, "// SPDX-License-Identifier: GPL-2.0-only\n");
    sky_buf_puts(&b, "// GENERATED FILE -- DO NOT EDIT.\n");
    sky_buf_puts(&b, "// Source: programs/dos/trampoline.nasm\n");
    sky_buf_puts(&b, "// Regenerate: tools/bin/gen_dosvm_trampoline\n");
    sky_buf_puts(&b, "// NASM -f bin, org 0x70000; copied verbatim to physical 0x70000.\n");
    sky_buf_puts(&b, "#pragma once\n\n");
    sky_buf_puts(&b, "#include <stdint.h>\n\n");
    sky_buf_printf(&b, "#define DOSVM_TRAMP_BLOB_SIZE %zuu\n\n", n);
    sky_buf_puts(&b, "static const uint8_t kDosvmTrampoline[DOSVM_TRAMP_BLOB_SIZE] = {\n");
    for (size_t i = 0; i < n; i += 16) {
        sky_buf_puts(&b, "   ");
        for (size_t k = i; k < n && k < i + 16; k++)
            sky_buf_printf(&b, " 0x%02x,", d[k]);
        sky_buf_printf(&b, "  // +0x%03zx\n", i);
    }
    sky_buf_puts(&b, "};\n\n");

    char *dstdir = sky_dirname(dst);
    sky_mkdir_p(dstdir);
    free(dstdir);
    if (sky_write_file(dst, b.p, b.len) != 0)
        sky_die("cannot write %s", dst);

    printf("[dosvm] wrote %s (%zu bytes, gdt_desc=0x%llx)\n",
           dst, n, (unsigned long long)base);

    sky_buf_free(&b);
    free(blob);
    free(src);
    free(dst);
    free(tmp);
    free(root);
    sky_args_free(&a);
    return 0;
}
