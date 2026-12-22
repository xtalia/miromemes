#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define BOOT_KEY KEY_VOLUMEDOWN
#define DEVICE_COUNT 8
#define KEY_BYTES ((KEY_MAX + 8) / 8)

static int boot_key_set(int fd, unsigned long request)
{
    unsigned char keys[KEY_BYTES] = {0};
    return ioctl(fd, request, keys) >= 0 && (keys[BOOT_KEY / 8] & (1u << (BOOT_KEY % 8)));
}

static long long milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int main(void)
{
    struct pollfd devices[DEVICE_COUNT];
    nfds_t count = 0;
    for (unsigned i = 0; i < DEVICE_COUNT; ++i) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%u", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        if (!boot_key_set(fd, EVIOCGBIT(EV_KEY, KEY_BYTES))) {
            close(fd);
            continue;
        }
        if (boot_key_set(fd, EVIOCGKEY(KEY_BYTES)))
            return 0;
        devices[count++] = (struct pollfd){.fd = fd, .events = POLLIN};
    }

    if (!count)
        return 1;
    long long start = milliseconds();
    if (start < 0)
        return 1;
    const long long deadline = start + 900;
    for (long long now = start; now >= 0 && now < deadline; now = milliseconds()) {
        if (poll(devices, count, (int)(deadline - now)) <= 0)
            break;
        for (nfds_t i = 0; i < count; ++i) {
            if (!(devices[i].revents & POLLIN)) {
                if (devices[i].revents)
                    devices[i].fd = -1;
                continue;
            }
            struct input_event event;
            if (read(devices[i].fd, &event, sizeof(event)) == sizeof(event) &&
                event.type == EV_KEY && event.code == BOOT_KEY && event.value == 1)
                return 0;
        }
    }
    return 1;
}
