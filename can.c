#define _GNU_SOURCE
#include "can.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/can.h>
#include <net/if.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FRAME_COUNT 512

struct channel {
    const char *name;
    int fd;
    int index;
    int up;
    unsigned bitrate;
    unsigned long long rx;
    unsigned long long tx;
};

struct event {
    struct can_frame frame;
    unsigned long long ms;
    unsigned channel;
    int tx;
};

static struct channel channels[] = {{.name = "can0", .fd = -1}, {.name = "can1", .fd = -1}};
static struct event frames[FRAME_COUNT];
static unsigned long long latest;
static char epoch[64];
static int demo_mode;
static int control_socket = -1;

static void close_channel(struct channel *link)
{
    if (link->fd >= 0) close(link->fd);
    link->fd = -1;
}

static void refresh(struct channel *link)
{
    struct ifreq request;
    struct sockaddr_can address = {0};
    unsigned index;
    int fd;

    if (demo_mode) return;
    index = if_nametoindex(link->name);
    if (index != (unsigned)link->index) {
        close_channel(link);
        link->bitrate = 0;
        link->index = index;
    }
    memset(&request, 0, sizeof(request));
    snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", link->name);
    link->up = index && ioctl(control_socket, SIOCGIFFLAGS, &request) == 0 && (request.ifr_flags & IFF_UP);
    if (!link->up) {
        close_channel(link);
        return;
    }
    if (link->fd < 0) {
        fd = socket(PF_CAN, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, CAN_RAW);
        if (fd < 0) return;
        address.can_family = AF_CAN;
        address.can_ifindex = index;
        if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
            close(fd);
            return;
        }
        link->fd = fd;
    }
}

static unsigned read_bitrate(const char *name)
{
    char line[256];
    unsigned bitrate = 0;
    const char *command = strcmp(name, "can0") == 0 ?
        "/sbin/ip -details link show dev can0 2>/dev/null" :
        "/sbin/ip -details link show dev can1 2>/dev/null";
    FILE *pipe = popen(command, "r");
    if (!pipe) return 0;
    while (fgets(line, sizeof(line), pipe)) {
        if (sscanf(line, " bitrate %u", &bitrate) == 1) break;
    }
    pclose(pipe);
    return bitrate;
}

void can_init(int demo)
{
    struct timespec now;
    unsigned i;
    demo_mode = demo;
    if (!demo_mode) control_socket = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    clock_gettime(CLOCK_REALTIME, &now);
    snprintf(epoch, sizeof(epoch), "%lld-%ld-%ld", (long long)now.tv_sec, now.tv_nsec, (long)getpid());
    for (i = 0; i < CAN_CHANNEL_COUNT; i++) {
        refresh(&channels[i]);
        if (channels[i].index) channels[i].bitrate = read_bitrate(channels[i].name);
    }
}

void can_pollfds(struct pollfd *fds)
{
    unsigned i;
    for (i = 0; i < CAN_CHANNEL_COUNT; i++) {
        fds[i].fd = channels[i].up ? channels[i].fd : -1;
        fds[i].events = POLLIN;
    }
}

static void record(unsigned index, int tx, const struct can_frame *frame)
{
    struct timespec now;
    struct event *event = &frames[latest++ % FRAME_COUNT];
    clock_gettime(CLOCK_REALTIME, &now);
    event->frame = *frame;
    event->ms = (unsigned long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    event->channel = index;
    event->tx = tx;
    if (tx) channels[index].tx++;
    else channels[index].rx++;
}

void can_receive(const struct pollfd *fds)
{
    struct can_frame frame;
    unsigned i, budget;
    for (i = 0; i < CAN_CHANNEL_COUNT; i++) {
        if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            close_channel(&channels[i]);
            refresh(&channels[i]);
            continue;
        }
        if (!(fds[i].revents & POLLIN)) continue;
        for (budget = 0; budget < 128; budget++) {
            if (read(fds[i].fd, &frame, sizeof(frame)) != sizeof(frame)) break;
            if (frame.can_dlc <= 8) record(i, 0, &frame);
        }
    }
}

static void print_frame(FILE *out, const struct event *event)
{
    const struct can_frame *frame = &event->frame;
    int extended = !!(frame->can_id & CAN_EFF_FLAG);
    int remote = !!(frame->can_id & CAN_RTR_FLAG);
    unsigned id = frame->can_id & (extended ? CAN_EFF_MASK : CAN_SFF_MASK);
    unsigned i;

    fprintf(out, "{\"ms\":%llu,\"channel\":\"%s\",\"direction\":\"%s\",\"id\":\"%0*X\","
            "\"extended\":%s,\"remote\":%s,\"dlc\":%u,\"data\":\"",
            event->ms, channels[event->channel].name, event->tx ? "TX" : "RX",
            extended ? 8 : 3, id, extended ? "true" : "false", remote ? "true" : "false", frame->can_dlc);
    if (!remote) for (i = 0; i < frame->can_dlc; i++) fprintf(out, "%02X", frame->data[i]);
    fputs("\"}", out);
}

void can_status(FILE *out, unsigned long long since, unsigned limit)
{
    unsigned i;
    unsigned long long start = since > latest ? latest : since;
    int missed = limit && latest - start > limit;
    if (limit > FRAME_COUNT) limit = FRAME_COUNT;
    if (limit && latest - start > limit) {
        start = latest - limit;
        missed = 1;
    }
    fprintf(out, "{\"demo\":%s,\"epoch\":\"%s\",\"latest\":%llu,\"missed\":%s,\"links\":[",
            demo_mode ? "true" : "false", epoch, latest, missed ? "true" : "false");
    for (i = 0; i < CAN_CHANNEL_COUNT; i++) {
        struct channel *link = &channels[i];
        refresh(link);
        fprintf(out, "%s{\"name\":\"%s\",\"present\":%s,\"up\":%s,\"bitrate\":%u,\"rx\":%llu,\"tx\":%llu}",
                i ? "," : "", link->name, demo_mode || link->index ? "true" : "false",
                link->up ? "true" : "false", link->bitrate, link->rx, link->tx);
    }
    fputs("],\"frames\":[", out);
    if (limit) {
        unsigned long long seq;
        for (seq = start; seq < latest; seq++) {
            if (seq != start) fputc(',', out);
            print_frame(out, &frames[seq % FRAME_COUNT]);
        }
    }
    fputs("]}", out);
}

static int ip_link(const char *link, const char *state, const char *bitrate)
{
    int status;
    pid_t child = fork();
    if (child < 0) return -1;
    if (child == 0) {
        if (bitrate) execl("/sbin/ip", "ip", "link", "set", "dev", link, "type", "can", "bitrate", bitrate, (char *)NULL);
        else execl("/sbin/ip", "ip", "link", "set", "dev", link, state, (char *)NULL);
        _exit(127);
    }
    while (waitpid(child, &status, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int hex_nibble(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

static const char *transmit(unsigned index, const char *format, const char *id, const char *data)
{
    struct can_frame frame = {0};
    struct channel *link = &channels[index];
    struct channel *peer = &channels[1 - index];
    size_t i, length = strlen(data);

    if (strcmp(format, "s") && strcmp(format, "e")) return "请选择标准帧或扩展帧。";
    if (strlen(id) > 8) return "CAN ID 超出帧格式范围。";
    for (i = 0; id[i]; i++) {
        int nibble = hex_nibble(id[i]);
        if (nibble < 0) return "CAN ID 必须为十六进制。";
        frame.can_id = frame.can_id * 16 + nibble;
    }
    if (frame.can_id > (*format == 's' ? CAN_SFF_MASK : CAN_EFF_MASK)) return "CAN ID 超出帧格式范围。";
    if (*format == 'e') frame.can_id |= CAN_EFF_FLAG;
    if (!strcmp(data, "-")) length = 0;
    if (length > 16 || length % 2) return "数据需要为 0～8 字节。";
    for (i = 0; i < length; i += 2) {
        int high = hex_nibble(data[i]);
        int low = hex_nibble(data[i + 1]);
        if (high < 0 || low < 0) return "数据必须为十六进制。";
        frame.data[i / 2] = (high << 4) | low;
    }
    frame.can_dlc = length / 2;
    if (!link->up) return "请先启用发送通道。";
    if (!demo_mode && link->fd < 0) return "无法打开该通道的 SocketCAN 接口。";
    if (!demo_mode && write(link->fd, &frame, sizeof(frame)) != sizeof(frame)) {
        if (errno == ENOBUFS || errno == EAGAIN) return "发送队列已满，请检查总线和对端。";
        fprintf(stderr, "%s SocketCAN write: %s\n", link->name, strerror(errno));
        return "发送失败，请检查通道和总线。";
    }
    record(index, 1, &frame);
    if (demo_mode && peer->up && peer->bitrate == link->bitrate) record(1 - index, 0, &frame);
    return NULL;
}

const char *can_action(const char *action, char *body)
{
    char *name, *value, *id, *data, *save = NULL, *end;
    unsigned index;
    unsigned long bitrate;
    struct channel *link;

    name = strtok_r(body, " ", &save);
    if (!name || (strcmp(name, "can0") && strcmp(name, "can1"))) return "请选择 can0 或 can1。";
    value = strtok_r(NULL, " ", &save);
    index = name[3] - '0';
    link = &channels[index];
    refresh(link);
    if (!demo_mode && !link->index) return "板卡未提供该 CAN 接口。";
    if (!strcmp(action, "send")) {
        id = strtok_r(NULL, " ", &save);
        data = strtok_r(NULL, " ", &save);
        if (!value || !id || !data || strtok_r(NULL, " ", &save)) return "报文字段无效。";
        return transmit(index, value, id, data);
    }
    if (!strcmp(action, "down")) {
        if (value) return "停用参数无效。";
        if (!demo_mode && ip_link(link->name, "down", NULL)) return "停用失败，请检查运行权限。";
        close_channel(link);
        link->up = 0;
        return NULL;
    }
    if (!value || strtok_r(NULL, " ", &save) || strspn(value, "0123456789") != strlen(value)) return "波特率无效。";
    bitrate = strtoul(value, &end, 10);
    if (*end || bitrate < 10000 || bitrate > 1000000) return "波特率需在 10～1000 kbit/s 之间。";
    if (!demo_mode) {
        if (link->up && ip_link(link->name, "down", NULL)) return "无法关闭接口以重新配置，请检查权限。";
        close_channel(link);
        if (ip_link(link->name, NULL, value)) {
            if (link->up) ip_link(link->name, "up", NULL);
            refresh(link);
            return "波特率设置失败，请检查权限或选择控制器支持的波特率。";
        }
        link->bitrate = read_bitrate(link->name);
        if (ip_link(link->name, "up", NULL)) {
            refresh(link);
            return "波特率已设置，但接口启用失败。";
        }
        refresh(link);
        if (link->fd < 0) return "通道已启用，但无法打开 SocketCAN 接口。";
    } else {
        link->bitrate = bitrate;
        link->up = 1;
    }
    return NULL;
}
