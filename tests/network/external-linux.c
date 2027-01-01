#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) return __LINE__; } while (0)
int main(int argc, char **argv)
{
    CHECK(argc == 2);
    struct sockaddr_in remote = {.sin_family = AF_INET, .sin_addr.s_addr = inet_addr("10.0.2.2"),
                                 .sin_port = htons(atoi(argv[1]))};
    unsigned char sent[8192], received[sizeof(sent)];
    for (unsigned i = 0; i < sizeof(sent); ++i) sent[i] = i % 239;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    CHECK(sendto(fd, sent, 1400, 0, (void *)&remote, sizeof(remote)) == 1400);
    struct pollfd p = {.fd = fd, .events = POLLIN};
    CHECK(poll(&p, 1, 3000) == 1 && (p.revents & POLLIN));
    CHECK(recv(fd, received, sizeof(received), 0) == 1400 && !memcmp(sent, received, 1400));
    CHECK(!close(fd));
    fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(fd >= 0);
    CHECK(connect(fd, (void *)&remote, sizeof(remote)) == -1 && errno == EINPROGRESS);
    p.fd = fd;
    p.events = POLLOUT;
    CHECK(poll(&p, 1, 3000) == 1 && (p.revents & POLLOUT));
    int error;
    socklen_t size = sizeof(error);
    CHECK(!getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) && !error);
    for (unsigned i = 0; i < 64; ++i) {
        sent[0] = i;
        size_t pos = 0;
        p.events = POLLOUT;
        while (pos < sizeof(sent)) {
            CHECK(poll(&p, 1, 3000) == 1);
            int n = send(fd, sent + pos, sizeof(sent) - pos, 0);
            CHECK(n > 0);
            pos += n;
        }
        p.events = POLLIN;
        pos = 0;
        while (pos < sizeof(received)) {
            CHECK(poll(&p, 1, 3000) == 1);
            int n = recv(fd, received + pos, sizeof(received) - pos, 0);
            CHECK(n > 0);
            pos += n;
        }
        CHECK(!memcmp(sent, received, sizeof(sent)));
    }
    CHECK(!close(fd));
    return 0;
}
