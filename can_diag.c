#define _GNU_SOURCE
#include "can_diag.h"

#include <linux/rtnetlink.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static void read_can_info(struct rtattr *attr, struct can_diagnostics *diagnostics)
{
    int size = RTA_PAYLOAD(attr);

    for (attr = RTA_DATA(attr); RTA_OK(attr, size); attr = RTA_NEXT(attr, size)) {
        switch (attr->rta_type & NLA_TYPE_MASK) {
        case IFLA_CAN_STATE:
            if (RTA_PAYLOAD(attr) < sizeof(diagnostics->state)) break;
            memcpy(&diagnostics->state, RTA_DATA(attr), sizeof(diagnostics->state));
            diagnostics->has_state = true;
            break;
        case IFLA_CAN_BERR_COUNTER:
            if (RTA_PAYLOAD(attr) < sizeof(diagnostics->counters)) break;
            memcpy(&diagnostics->counters, RTA_DATA(attr), sizeof(diagnostics->counters));
            diagnostics->has_counters = true;
            break;
        }
    }
}

static void read_link_info(struct rtattr *attr, struct can_diagnostics *diagnostics)
{
    int size = RTA_PAYLOAD(attr);

    for (attr = RTA_DATA(attr); RTA_OK(attr, size); attr = RTA_NEXT(attr, size)) {
        switch (attr->rta_type & NLA_TYPE_MASK) {
        case IFLA_INFO_DATA:
            read_can_info(attr, diagnostics);
            break;
        case IFLA_INFO_XSTATS:
            if (RTA_PAYLOAD(attr) < sizeof(diagnostics->stats)) break;
            memcpy(&diagnostics->stats, RTA_DATA(attr), sizeof(diagnostics->stats));
            diagnostics->has_stats = true;
            break;
        }
    }
}

void can_read_diagnostics(int ifindex, struct can_diagnostics *diagnostics)
{
    struct {
        struct nlmsghdr header;
        struct ifinfomsg info;
    } request = {
        .header = {.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg)),
                   .nlmsg_type = RTM_GETLINK, .nlmsg_flags = NLM_F_REQUEST},
        .info = {.ifi_family = AF_UNSPEC, .ifi_index = ifindex}
    };
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    struct timeval timeout = {.tv_usec = 50000};
    union {
        struct nlmsghdr header;
        unsigned char bytes[8192];
    } response;
    struct ifinfomsg *info;
    struct rtattr *attr;
    int size;
    int fd;

    memset(diagnostics, 0, sizeof(*diagnostics));
    fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
        sendto(fd, &request, request.header.nlmsg_len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) < 0) {
        close(fd);
        return;
    }
    size = recv(fd, response.bytes, sizeof(response.bytes), MSG_TRUNC);
    close(fd);
    if (size <= 0 || (size_t)size > sizeof(response.bytes) || !NLMSG_OK(&response.header, size) ||
        response.header.nlmsg_type != RTM_NEWLINK || response.header.nlmsg_len < NLMSG_LENGTH(sizeof(*info))) return;
    info = NLMSG_DATA(&response.header);
    if (info->ifi_index != ifindex) return;

    size = IFLA_PAYLOAD(&response.header);
    for (attr = IFLA_RTA(info); RTA_OK(attr, size); attr = RTA_NEXT(attr, size)) {
        if ((attr->rta_type & NLA_TYPE_MASK) == IFLA_LINKINFO) read_link_info(attr, diagnostics);
    }
}
