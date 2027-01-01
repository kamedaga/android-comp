// Configure the isolated QEMU test LAN through the same rtnetlink API as netd.
#include <arpa/inet.h>
#include <errno.h>
#include <linux/rtnetlink.h>
#include <linux/fib_rules.h>
#include <linux/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) return __LINE__; } while (0)
struct request {
    struct nlmsghdr header;
    union {
        struct ifinfomsg link;
        struct ifaddrmsg addr;
        struct rtmsg route;
        struct fib_rule_hdr rule;
    } body;
    unsigned char attributes[128];
};

static void add(struct request *req, unsigned type, const void *data, size_t len)
{
    struct rtattr *attr = (void *)((char *)req + NLMSG_ALIGN(req->header.nlmsg_len));
    attr->rta_type = type;
    attr->rta_len = RTA_LENGTH(len);
    memcpy(RTA_DATA(attr), data, len);
    req->header.nlmsg_len = NLMSG_ALIGN(req->header.nlmsg_len) + RTA_SPACE(len);
}

static int change(int fd, struct request *req, unsigned seq)
{
    req->header.nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_ACK;
    req->header.nlmsg_seq = seq;
    struct iovec v[] = {{&req->header, sizeof(req->header)},
                         {&req->body, req->header.nlmsg_len - sizeof(req->header)}};
    if (writev(fd, v, 2) != req->header.nlmsg_len) return -errno;
    struct {
        struct nlmsghdr h;
        struct nlmsgerr ack;
        unsigned char rest[256];
    } answer;
    if (recv(fd, &answer, sizeof(answer), 0) < (int)NLMSG_LENGTH(sizeof(answer.ack))) return -EIO;
    if (answer.h.nlmsg_seq != seq || answer.h.nlmsg_type != NLMSG_ERROR) return -EPROTO;
    return answer.ack.error;
}

int main(int argc, char **argv)
{
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    CHECK(fd >= 0);
    struct request query = {.header = {.nlmsg_type = RTM_GETLINK, .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP,
                                       .nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg))}};
    CHECK(send(fd, &query, query.header.nlmsg_len, 0) == query.header.nlmsg_len);
    unsigned index = 0;
    for (;;) {
        unsigned char bytes[1024];
        struct nlmsghdr *h = (void *)bytes;
        struct iovec parts[] = {{h, sizeof(*h)}, {bytes + sizeof(*h), sizeof(bytes) - sizeof(*h)}};
        struct msghdr msg = {.msg_iov = parts, .msg_iovlen = 2};
        int size = recvmsg(fd, &msg, 0);
        CHECK(NLMSG_OK(h, size));
        if (h->nlmsg_type == NLMSG_DONE) break;
        CHECK(h->nlmsg_type == RTM_NEWLINK);
        struct ifinfomsg *link = NLMSG_DATA(h);
        int len = IFLA_PAYLOAD(h);
        for (struct rtattr *a = IFLA_RTA(link); RTA_OK(a, len); a = RTA_NEXT(a, len)) {
            if (a->rta_type == IFLA_IFNAME && !strcmp(RTA_DATA(a), "eth0"))
                index = link->ifi_index;
        }
    }
    CHECK(index);
    struct request up = {.header = {.nlmsg_type = RTM_NEWLINK, .nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg))},
                         .body.link = {.ifi_index = index, .ifi_flags = IFF_UP, .ifi_change = IFF_UP}};
    if (argc > 1) {
        CHECK(change(fd, &up, 10) == -EPERM);
        CHECK(!close(fd));
        return 0;
    }
    (void)argv;
    CHECK(!change(fd, &up, 1));
    struct request addr = {.header = {.nlmsg_type = RTM_NEWADDR, .nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg))},
        .body.addr = {.ifa_index = index, .ifa_family = AF_INET, .ifa_prefixlen = 24}};
    unsigned local = inet_addr("10.0.2.15");
    add(&addr, IFA_LOCAL, &local, 4);
    CHECK(!change(fd, &addr, 2));
    for (int i = 0; i < 2; ++i) {
        struct request route = {.header = {.nlmsg_type = RTM_NEWROUTE, .nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg))},
            .body.route = {.rtm_family = AF_INET, .rtm_table = RT_TABLE_MAIN, .rtm_type = RTN_UNICAST,
                           .rtm_dst_len = i ? 0 : 24, .rtm_scope = i ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK}};
        unsigned dest = inet_addr(i ? "10.0.2.2" : "10.0.2.0");
        add(&route, RTA_OIF, &index, 4);
        add(&route, i ? RTA_GATEWAY : RTA_DST, &dest, 4);
        CHECK(!change(fd, &route, 3+i));
    }
    // netd ends the policy list with an unreachable rule. Grant the test UID
    // a default network using the kernel ABI, without changing other UIDs.
    struct request rule = {.header = {.nlmsg_type = RTM_NEWRULE, .nlmsg_len = NLMSG_LENGTH(sizeof(struct fib_rule_hdr))},
                           .body.rule = {.family = AF_INET, .table = RT_TABLE_MAIN, .action = FR_ACT_TO_TBL}};
    unsigned priority = 29000;
    struct fib_rule_uid_range range = {10123, 10123};
    add(&rule, FRA_PRIORITY, &priority, sizeof(priority));
    add(&rule, FRA_UID_RANGE, &range, sizeof(range));
    CHECK(!change(fd, &rule, 5));
    CHECK(!close(fd));
    return 0;
}
