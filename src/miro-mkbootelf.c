/* Package the kernel, initramfs and command line in the Miro ELF container. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BOOT_START 0x1000U
#define KERNEL_ADDRESS 0x00208000U
#define RAMDISK_ADDRESS 0x01400000U

static void le16(unsigned char *p, uint16_t n)
{
    p[0] = (unsigned char)n;
    p[1] = (unsigned char)(n >> 8);
}

static void le32(unsigned char *p, uint32_t n)
{
    le16(p, (uint16_t)n);
    le16(p + 2, (uint16_t)(n >> 16));
}

static void segment(unsigned char *p, uint32_t type, uint32_t offset,
                    uint32_t address, uint32_t size, uint32_t flags)
{
    le32(p, type);
    le32(p + 4, offset);
    le32(p + 8, address);
    le32(p + 12, address);
    le32(p + 16, size);
    le32(p + 20, size);
    le32(p + 24, flags);
}

static int get_size(FILE *in, uint32_t *size)
{
    long n;
    if (fseek(in, 0, SEEK_END) || (n = ftell(in)) < 0 || fseek(in, 0, SEEK_SET))
        return -1;
    if (!n || (uint64_t)n > UINT32_MAX - 3U) {
        errno = EINVAL;
        return -1;
    }
    *size = (uint32_t)n;
    return 0;
}

static uint32_t aligned(uint32_t n)
{
    return (n + 3U) & ~3U;
}

static int write_segment(FILE *in, FILE *out, uint32_t size)
{
    unsigned char buffer[32768];
    const char padding[3] = {0};
    uint32_t remain = size;
    while (remain) {
        size_t count = remain < sizeof(buffer) ? remain : sizeof(buffer);
        if (fread(buffer, 1, count, in) != count || fwrite(buffer, 1, count, out) != count)
            return -1;
        remain -= (uint32_t)count;
    }
    size_t pad = aligned(size) - size;
    return fwrite(padding, 1, pad, out) == pad ? 0 : -1;
}

int main(int argc, char **argv)
{
    if (argc != 5) {
        fputs("Usage: miro-mkbootelf KERNEL INITRAMFS_GZ CMDLINE OUTPUT\n", stderr);
        return 2;
    }
    FILE *kernel = NULL, *ramdisk = NULL, *cmdline = NULL, *out = NULL;
    int rc = 1;
    uint32_t kernel_size, ramdisk_size;
    unsigned char command[4096] = {0};
    unsigned char header[BOOT_START] = {0x7f, 'E', 'L', 'F', 1, 1, 1, 0x61};

    if (!(kernel = fopen(argv[1], "rb")) || !(ramdisk = fopen(argv[2], "rb")) ||
        !(cmdline = fopen(argv[3], "rb")) || get_size(kernel, &kernel_size) ||
        get_size(ramdisk, &ramdisk_size)) {
        perror("miro-mkbootelf: input");
        goto done;
    }
    size_t len = fread(command, 1, sizeof(command) - 1, cmdline);
    if (ferror(cmdline) || !feof(cmdline)) {
        fputs("miro-mkbootelf: invalid or oversized command line\n", stderr);
        goto done;
    }
    while (len && (command[len - 1] == '\r' || command[len - 1] == '\n' || command[len - 1] == 0))
        command[--len] = 0;
    if (memchr(command, 0, len)) {
        fputs("miro-mkbootelf: embedded NUL in command line\n", stderr);
        goto done;
    }
    uint32_t cmd_size = aligned((uint32_t)len + 1U);
    if (BOOT_START + (uint64_t)aligned(kernel_size) + aligned(ramdisk_size) + cmd_size > UINT32_MAX) {
        fputs("miro-mkbootelf: image exceeds ELF32 bounds\n", stderr);
        goto done;
    }
    uint32_t rd_offset = BOOT_START + aligned(kernel_size);
    le16(header + 16, 2);  /* ET_EXEC */
    le16(header + 18, 40); /* EM_ARM */
    le32(header + 20, 1);
    le32(header + 24, KERNEL_ADDRESS);
    le32(header + 28, 52);
    le16(header + 40, 52);
    le16(header + 42, 32);
    le16(header + 44, 3);
    segment(header + 52, 1, BOOT_START, KERNEL_ADDRESS, aligned(kernel_size), 0);
    segment(header + 84, 1, rd_offset, RAMDISK_ADDRESS, aligned(ramdisk_size), 0x80000000U);
    segment(header + 116, 4, rd_offset + aligned(ramdisk_size), 0, cmd_size, 0x20000000U);

    if (!(out = fopen(argv[4], "wb"))) {
        perror("miro-mkbootelf: output");
        goto done;
    }
    if (fwrite(header, 1, sizeof(header), out) != sizeof(header) ||
        write_segment(kernel, out, kernel_size) || write_segment(ramdisk, out, ramdisk_size) ||
        fwrite(command, 1, cmd_size, out) != cmd_size || fflush(out)) {
        fputs("miro-mkbootelf: image write failed\n", stderr);
        goto done;
    }
    rc = 0;
done:
    if (out && fclose(out))
        rc = 1;
    if (out && rc)
        remove(argv[4]);
    if (cmdline)
        fclose(cmdline);
    if (ramdisk)
        fclose(ramdisk);
    if (kernel)
        fclose(kernel);
    return rc;
}
