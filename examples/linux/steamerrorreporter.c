// Optional Linux SRCDS helper. Install beside the original steamerrorreporter.real.
#define _GNU_SOURCE
#include <dirent.h>
#include <limits.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static void release_udp_sockets(void)
{
    DIR *dir = opendir("/proc/self/fd");
    if (!dir)
    {
        perror("steamerrorreporter: cannot enumerate descriptors");
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)))
    {
        char *end;
        long fd = strtol(entry->d_name, &end, 10);
        if (*end || fd <= STDERR_FILENO || fd > INT_MAX || fd == dirfd(dir))
            continue;

        // Preserve IPC (including Unix datagrams), pipes and dump files. Never
        // shutdown() a shared socket: SRCDS may still be serving players on it.
        int protocol;
        socklen_t size = sizeof(protocol);
        if (getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &protocol, &size) != 0 || protocol != IPPROTO_UDP)
            continue;
        int domain;
        size = sizeof(domain);
        if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &size) == 0 &&
            (domain == AF_INET || domain == AF_INET6))
            close(fd);
    }
    closedir(dir);
}

int main(int argc, char **argv)
{
    // Steam can supply the dump path as argv[0]. Resolve our sibling from the
    // executable itself, and pass the entire argument vector through unchanged.
    (void)argc;
    char path[PATH_MAX + sizeof(".real")];
    ssize_t n = readlink("/proc/self/exe", path, PATH_MAX);
    if (n < 0 || n == PATH_MAX)
    {
        fputs("steamerrorreporter: cannot resolve executable path\n", stderr);
        return 126;
    }
    memcpy(path + n, ".real", sizeof(".real"));
    struct stat self, target;
    if (stat("/proc/self/exe", &self) || stat(path, &target) ||
        (self.st_dev == target.st_dev && self.st_ino == target.st_ino))
    {
        fprintf(stderr, "steamerrorreporter: missing or recursive original: %s\n", path);
        return 126;
    }

    release_udp_sockets();
    execv(path, argv);
    perror(path);
    return 126;
}
