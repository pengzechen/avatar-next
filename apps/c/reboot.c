/*
   SPDX-License-Identifier: MIT

   reboot / poweroff — 直接调用 reboot(2)

   busybox 的 reboot applet 在 Avatar 上不生效（/busybox reboot 无输出也
   不复位），所以单独装一个几行的工具：
     /bin/reboot     → LINUX_REBOOT_CMD_RESTART
     /bin/poweroff   → LINUX_REBOOT_CMD_POWER_OFF

   内核里 reboot(2) 的处理见 kernel/linux/syscall.c 的 reboot_handler()。
*/

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define LINUX_REBOOT_MAGIC1        0xfee1deadUL
#define LINUX_REBOOT_MAGIC2        672274793UL
#define LINUX_REBOOT_CMD_RESTART   0x01234567UL
#define LINUX_REBOOT_CMD_POWER_OFF 0x4321fedcUL

int main(int argc, char **argv)
{
    const char *name = "reboot";
    unsigned long cmd = LINUX_REBOOT_CMD_RESTART;

    if (argc > 0 && argv[0] != NULL) {
        const char *slash = strrchr(argv[0], '/');
        name = (slash != NULL) ? slash + 1 : argv[0];
    }

    if (strcmp(name, "poweroff") == 0)
        cmd = LINUX_REBOOT_CMD_POWER_OFF;
    else if (argc > 1 && (strcmp(argv[1], "-p") == 0 || strcmp(argv[1], "--poweroff") == 0))
        cmd = LINUX_REBOOT_CMD_POWER_OFF;

    (void)syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, cmd, 0UL);

    fprintf(stderr, "%s: reboot syscall failed: %s\n", name, strerror(errno));
    return 1;
}
