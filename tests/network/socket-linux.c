#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/stat.h>
#include <poll.h>
#include <pthread.h>
#include <sys/epoll.h>

#define CHECK(condition) do { if (!(condition)) return __LINE__ + 20; } while (0)

struct Reader {
    int fd;
    int started;
    char byte;
};

static void *read_tcp(void *arg)
{
    struct Reader *reader = arg;
    __atomic_store_n(&reader->started, 1, __ATOMIC_RELEASE);
    return read(reader->fd, &reader->byte, 1) == 1 ? arg : NULL;
}

int main(int argc, char **argv)
{
    (void)argv;
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        CHECK(errno == EPERM);
        CHECK(socket(AF_INET6, SOCK_DGRAM, 0) == -1 && errno == EPERM);
        return 10;
    }

    struct stat owner;
    CHECK(!fstat(listener, &owner) && owner.st_uid == getuid());
    CHECK(fchown(listener, 0, -1) == -1 && errno == EPERM);
    CHECK(!fstat(listener, &owner) && owner.st_uid == getuid());

    // 同じTaskの別fd間でも、必ずNetstack3のTCP接続とIPv6 UDP配送を経由する。
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(addr);
    if (argc > 1) {
        addr.sin_port = htons(12345);
        CHECK(bind(listener, (void *)&addr, size) == -1 && errno == EPERM);
        addr.sin_port = 0;
    }
    CHECK(!bind(listener, (void *)&addr, size));
    CHECK(!getsockname(listener, (void *)&addr, &size) && addr.sin_port);
    CHECK(!listen(listener, 1));
    int client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(client >= 0);
    CHECK(!connect(client, (void *)&addr, size));
    int peer = accept(listener, NULL, NULL);
    CHECK(peer >= 0);
    char c;
    int alias = dup(client);
    CHECK(alias >= 0 && !close(client));
    client = alias;
    struct pollfd p = {.fd = peer, .events = POLLIN};
    CHECK(!poll(&p, 1, 0));
    CHECK(write(client, "T", 1) == 1);
    CHECK(poll(&p, 1, 500) == 1 && (p.revents & POLLIN));
    CHECK(read(peer, &c, 1) == 1 && c == 'T');
    CHECK(send(peer, "R", 1, 0) == 1 && recv(client, &c, 1, 0) == 1 && c == 'R');
    // TCP受信が待機中でも別スレッドでUDPを送受信し、最後にTCPの待機を解除する。
    struct Reader reader = {.fd = peer};
    pthread_t worker;
    CHECK(!pthread_create(&worker, NULL, read_tcp, &reader));
    while (!__atomic_load_n(&reader.started, __ATOMIC_ACQUIRE))
        usleep(1000);

    int udp = socket(AF_INET6, SOCK_DGRAM, 0);
    CHECK(udp >= 0);
    struct sockaddr_in6 addr6 = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
    size = sizeof(addr6);
    CHECK(!bind(udp, (void *)&addr6, size));
    CHECK(!getsockname(udp, (void *)&addr6, &size) && addr6.sin6_port);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = udp};
    CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, udp, &event));
    CHECK(!epoll_wait(ep, &event, 1, 0));
    CHECK(sendto(udp, "U", 1, 0, (void *)&addr6, size) == 1);
    CHECK(epoll_wait(ep, &event, 1, 500) == 1 && event.data.fd == udp && (event.events & EPOLLIN));
    CHECK(!close(ep));
    CHECK(recvfrom(udp, &c, 1, 0, NULL, NULL) == 1 && c == 'U');
    // A single datagram larger than the L4 UTCB must arrive intact.
    unsigned char sent[1400], received[sizeof(sent)];
    for (unsigned i = 0; i < sizeof(sent); ++i) sent[i] = i % 251;
    CHECK(sendto(udp, sent, sizeof(sent), 0, (void *)&addr6, size) == sizeof(sent));
    CHECK(recv(udp, received, sizeof(received), 0) == sizeof(received));
    for (unsigned i = 0; i < sizeof(sent); ++i) CHECK(sent[i] == received[i]);
    CHECK(!close(udp));
    CHECK(write(client, "X", 1) == 1);
    void *result;
    CHECK(!pthread_join(worker, &result) && result == &reader && reader.byte == 'X');
    CHECK(!close(client) && !close(peer) && !close(listener));
    return 11;
}
