#define _GNU_SOURCE
#include <linux/reboot.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc != 2) {
        fputs("Usage: miro-restart2 --check|--apply\n", stderr);
        return 2;
    }
    if (!strcmp(argv[1], "--check")) {
        puts("RESTART2 target: bootloader (Fastboot)");
        return 0;
    }
    if (strcmp(argv[1], "--apply"))
        return 2;
    if (geteuid() != 0) {
        fputs("miro-restart2 must be run by the shutdown service as root\n", stderr);
        return 1;
    }
    if (syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                LINUX_REBOOT_CMD_RESTART2, "bootloader") < 0)
        perror("reboot(RESTART2)");
    return 1;
}
