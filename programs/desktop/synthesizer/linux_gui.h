//SPDX-FileCopyrightText: 2026 Yo-yo-ooo
//SPDX-License-Identifier: MIT

/* synthesizer/linux_gui.h —— Linux GUI（skygui）桌面接入适配器。
 *
 * eco=1 的 Linux ABI 程序经 SSFL 桥（原生槽 403）向 desktop 暴露窗口对象；
 * 本适配器负责：
 *   - 启动演示程序（syscall 402, tool_id=1）；
 *   - 每帧 ENUM 枚举新窗口，为其在 desktop 内部分配自有阴影表面并挂上既有
 *     WmClient 链路（chrome / 拖动 / 8 向缩放 / 最大化 / 最小化 / 任务栏 /
 *     点击置顶 / 死亡清理全部复用 wm_client.cpp 的通用逻辑）；
 *   - 按 commit_seq / dirty_y0..y1 把 Linux 内容表面镜像到自有表面的内容区；
 *   - 把命中 Linux 窗口的鼠标事件、键盘事件经 403 INPUT 投递到对端事件环；
 *   - 焦点变迁投递 FOCUS_IN/OUT；关闭按钮优先投递 CLOSE 请求优雅退出；
 *     属主死亡后由 sweep 兜底摘除，并经 RELEASE 强制回收对端对象。
 *
 * Linux 窗口不走 SkyWinPlacement 协议页 / OUT_SEQ / CLIENT_READY 握手，
 * place.proto 恒为 0。
 */
#ifndef SYNTHESIZER_LINUX_GUI_H
#define SYNTHESIZER_LINUX_GUI_H

#include <stdint.h>
#include <stdbool.h>

class Compositor;
struct FrameBuffer;
struct WmClient;
struct KbdEvent;

/* 启动 Linux GUI 演示程序：syscall(402, 1, 0,0,0,0,0)。
 * 返回 >0 为子进程 pid，<0 为负 errno。幂等：重复调用由 SSFL 侧裁决。 */
int linuxgui_start_demo(void);

/* 开机自动拉起 X11 / Wayland 两套协议栈：先 tool 2/3（服务端），再 tool 4/5
 * （客户端）。子进程连接失败自行重试；返回 0。 */
void linuxgui_start_protocol_stacks(void);

/* 启动期延后拉起：把 demo 与 X11/Wayland 协议栈排入后台线程池并发启动，
 * 主线程不阻塞；完成打点由 linuxgui_poll_deferred() 在主循环补发。 */
void linuxgui_queue_boot_stack(void);
void linuxgui_poll_deferred(void);

/* 主循环每帧调用：PING 就绪探测 + ENUM 枚举 + 新窗口挂载 + 脏带镜像。
 * 把本轮 Linux 窗口造成的损伤行带并入 [*py0, *py1)，有变化时置 *dirty。 */
void linuxgui_tick(Compositor& comp, FrameBuffer* fb, bool* dirty,
                   int32_t* py0, int32_t* py1);

/* 鼠标样本投递：命中 WmClient 且其为 Linux 窗口时，换算内容区局部坐标并
 * 经 INPUT 投递。内部按按键位图边沿判定 DOWN / UP，其余为 MOVE。
 * 返回 1 = 是 Linux 窗口并已投递；0 = 非 Linux 窗口。 */
int linuxgui_mouse(WmClient* c, int32_t mx, int32_t my,
                   uint32_t buttons, uint32_t wheel);

/* 键盘事件投递到当前焦点所在的 Linux 窗口；焦点不在 Linux 窗口时返回 0。
 * 由 main 的键盘事件环 drain 循环调用。 */
int linuxgui_keyboard(const KbdEvent* ke);

/* 焦点变迁跟踪：与上一个焦点窗口比对，向离开的 Linux 窗口发 FOCUS_OUT，
 * 向进入的 Linux 窗口发 FOCUS_IN。focused 可为 nullptr。 */
void linuxgui_focus_poll(WmClient* focused);

/* WmClient 摘除前回调（wm_drop 内调用）：经 BRIDGE_RELEASE 强制回收对端窗口。 */
void linuxgui_on_drop(WmClient* c);

/* 关闭按钮按下回调：优先 BRIDGE_CLOSE 请求客户端优雅退出；不在此处强杀，
 * 窗口等待属主退出事件 / sweep 探活兜底摘除。 */
void linuxgui_on_close(WmClient* c);

/* 该 WmClient 是否为 Linux 窗口（wm_client 侧标记）。 */
bool linuxgui_is_linux(const WmClient* c);

/* 只读探测：是否有 Linux 窗口在上一轮之后提交了新帧（供 30Hz 限速快路，
 * 与 wm_clients_new_frame() 同语义）。 */
int linuxgui_has_new_frame(void);

#endif /* SYNTHESIZER_LINUX_GUI_H */
