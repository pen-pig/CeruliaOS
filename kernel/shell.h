#ifndef SHELL_H
#define SHELL_H

#include "types.h"

void shell_run(void);
int shell_exec_line(const char *line);  /* desktop terminal command */
int shell_launch_background(const char *name, const char *path, const char *args);
int shell_launch_background_slot(const char *name, const char *path, const char *args, int *pid);
void shell_reap_background(void);
void shell_forget_session(void);       /* clear command state without drawing */
void system_reboot(void);        // 同步存储后走 ACPI；旧机器可回退到 8042
void system_shutdown(void);      // 同步存储后走 ACPI S5
void cmd_hex(const char *args);
void cmd_rand(const char *args);
void cmd_guess(const char *args);
void cmd_tictactoe(const char *args);
void cmd_snake(const char *args);

/* PC 蜂鸣器：freq Hz 鸣响 ms 毫秒（PIT ch2，供 shell/GUI/游戏音效共用） */
void beep(uint32_t freq, uint32_t ms);

/* 命令名前缀补全：唯一匹配写 out 返回 1；多个匹配填 matches[] 返回总数；
 * 无匹配返回 0。内核 shell 与 GUI 终端 Tab 补全共用 */
int shell_complete_command(const char *prefix, char *out, int outsz,
                           const char *matches[], int max_matches);

#endif
