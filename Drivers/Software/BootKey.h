#pragma once
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

// Only the authorized services in the same container can read these keys.
// The virtual board restores them with the container's encrypted data.
static int ReadBootKey(unsigned request, void *destination) {
    int fd = open("/dev/swiftmony/keys", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = ioctl(fd, request, destination);
    close(fd);
    return rc;
}
