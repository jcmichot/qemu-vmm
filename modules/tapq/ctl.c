/* SPDX-License-Identifier: BSD-2-Clause */
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "tapq.h"

int
main(int argc, char **argv)
{
    struct tapq_request r = {0};
    const char *why;
    int fd;

    if (argc < 2 || argc > 3)
        errx(2, "usage: tapqctl tapN [16..1024]");
    if (strlcpy(r.name, argv[1], sizeof(r.name)) >= sizeof(r.name))
        errx(2, "interface name too long");
    r.index = if_nametoindex(r.name);
    if (!r.index)
        errx(1, "unknown interface %s", r.name);
    if (argc == 3) {
        r.requested = strtonum(argv[2], 16, 1024, &why);
        if (why)
            errx(2, "invalid queue length (%s)", why);
    }
    fd = open("/dev/tapq", O_RDWR);
    if (fd < 0)
        err(1, "open /dev/tapq");
    if (ioctl(fd, TAPQ_CTL, &r) < 0)
        err(1, "TAP queue %s", r.name);
    close(fd);
    printf("%u %u %u %u\n", r.index, r.previous, r.actual, r.queued);
    return (0);
}
