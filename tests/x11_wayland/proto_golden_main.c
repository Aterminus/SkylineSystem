//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT
/* ============================================================================
 * proto_golden_main.c —— X11 / Wayland 协议字节级 golden 测试入口。
 *
 * 构建: cd tests/x11_wayland && make
 * 运行: make test （或 ./bin/proto_golden）
 * 退出码: 0 = 全部断言通过; 1 = 存在失败。
 * ==========================================================================*/
#include <stdio.h>

int g_checks = 0;
int g_failures = 0;

int x11_check_run(void);
int wayland_check_run(void);

int main(void)
{
    x11_check_run();
    wayland_check_run();

    if (g_failures == 0) {
        printf("proto golden: PASS (%d checks)\n", g_checks);
        return 0;
    }
    printf("proto golden: FAIL (%d/%d checks failed)\n", g_failures, g_checks);
    return 1;
}
