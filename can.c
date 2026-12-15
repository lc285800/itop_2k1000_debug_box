#define _GNU_SOURCE
#include "can.h"
#include "can_diag.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/can.h>
#include <linux/can/error.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FRAME_COUNT 10000
#define MIN_PERIOD_MS 1
#define MAX_PERIOD_MS 60000
#define MAX_REPEAT_COUNT 99999
#define DIAGNOSTICS_INTERVAL_MS 1000
#define ERROR_LOG_INTERVAL_MS 250

enum periodic_state { PERIOD_IDLE, PERIOD_RUNNING, PERIOD_COMPLETE, PERIOD_STOPPED, PERIOD_FAILED };

struct periodic_task {
    struct can_frame frame;
    unsigned interval;
    unsigned count;
    unsigned long long sent;
    unsigned long long due;
    enum periodic_state state;
    const char *error;
};

struct channel {
    const char *name;
    int fd;
    int index;
    int up;
    unsigned bitrate;
    unsigned long long rx;
    unsigned long long tx;
    struct periodic_task periodic;
    struct can_diagnostics diagnostics;
    unsigned long long next_diagnostics_ms;
    unsigned long long next_error_ms;
    int error_frames;
};

struct event {
    struct can_frame frame;
    unsigned long long ms;
    unsigned long long sequence;
    unsigned long long periodic_index;
    unsigned periodic_total;
    unsigned channel;
    int tx;
};

static struct channel channels[] = {{.name = "can0", .fd = -1}, {.name = "can1", .fd = -1}};
static struct event frames[FRAME_COUNT];
static unsigned long long latest;
static char epoch[64];
static unsigned log_generation;
static int demo_mode;
static int control_socket = -1;

static unsigned long long monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (unsigned long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void stop_periodic(struct channel *link)
{
    if (link->periodic.state == PERIOD_RUNNING) link->periodic.state = PERIOD_STOPPED;
}

static void close_channel(struct channel *link)
{
    if (link->fd >= 0) close(link->fd);
    link->fd = -1;
    link->error_frames = 0;
}

static void refresh(struct channel *link)
{
    struct ifreq request;
    struct sockaddr_can address = {0};
    unsigned index;
    int fd, up;

    if (demo_mode) return;
    index = if_nametoindex(link->name);
    if (index != (unsigned)link->index) {
        stop_periodic(link);
        close_channel(link);
        link->bitrate = 0;
        link->index = index;
        link->next_diagnostics_ms = 0;
        link->next_error_ms = 0;
    }
    memset(&request, 0, sizeof(request));
    snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", link->name);
    up = index && ioctl(control_socket, SIOCGIFFLAGS, &request) == 0 && (request.ifr_flags & IFF_UP);
    if (up != link->up) link->next_diagnostics_ms = 0;
    link->up = up;
    if (!link->up) {
        stop_periodic(link);
        close_channel(link);
        return;
    }
    if (link->fd < 0) {
        can_err_mask_t error_mask = CAN_ERR_TX_TIMEOUT | CAN_ERR_CRTL | CAN_ERR_PROT |
            CAN_ERR_TRX | CAN_ERR_ACK | CAN_ERR_BUSOFF | CAN_ERR_BUSERROR | CAN_ERR_RESTARTED;

        fd = socket(PF_CAN, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, CAN_RAW);
        if (fd < 0) return;
        address.can_family = AF_CAN;
        address.can_ifindex = index;
        if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
            close(fd);
            return;
        }
        link->error_frames = setsockopt(fd, SOL_CAN_RAW, CAN_RAW_ERR_FILTER,
                                        &error_mask, sizeof(error_mask)) == 0;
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

static void record(unsigned index, int tx, const struct can_frame *frame,
                   const struct periodic_task *task)
{
    struct timespec now;
    struct event *event = &frames[latest++ % FRAME_COUNT];
    clock_gettime(CLOCK_REALTIME, &now);
    event->frame = *frame;
    event->ms = (unsigned long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    event->periodic_index = task ? task->sent : 0;
    event->periodic_total = task ? task->count : 0;
    event->channel = index;
    event->tx = tx;
    if (tx) event->sequence = ++channels[index].tx;
    else if (!(frame->can_id & CAN_ERR_FLAG)) event->sequence = ++channels[index].rx;
}

static void record_received(unsigned index, const struct can_frame *frame)
{
    struct channel *link = &channels[index];
    unsigned long long now;

    if (frame->can_dlc > 8) return;
    if (frame->can_id & CAN_ERR_FLAG) {
        now = monotonic_ms();
        if (frame->can_id & (CAN_ERR_BUSOFF | CAN_ERR_RESTARTED | CAN_ERR_CRTL)) {
            link->next_diagnostics_ms = 0;
        } else {
            /* Keep persistent bus noise from crowding out traffic and state changes. */
            if (now < link->next_error_ms) return;
            link->next_error_ms = now + ERROR_LOG_INTERVAL_MS;
        }
    }
    record(index, 0, frame, NULL);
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
            record_received(i, &frame);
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

    if (frame->can_id & CAN_ERR_FLAG) {
        fprintf(out, "{\"ms\":%llu,\"channel\":\"%s\",\"direction\":\"ERR\","
                "\"error\":{\"classes\":%u,\"controller\":%u,\"protocol\":%u,\"location\":%u}}",
                event->ms, channels[event->channel].name, frame->can_id & CAN_ERR_MASK,
                frame->can_dlc > 1 ? frame->data[1] : 0, frame->can_dlc > 2 ? frame->data[2] : 0,
                frame->can_dlc > 3 ? frame->data[3] : 0);
        return;
    }

    fprintf(out, "{\"ms\":%llu,\"channel\":\"%s\",\"direction\":\"%s\",\"sequence\":%llu,\"id\":\"%0*X\","
            "\"extended\":%s,\"remote\":%s,\"dlc\":%u,\"data\":\"",
            event->ms, channels[event->channel].name, event->tx ? "TX" : "RX", event->sequence,
            extended ? 8 : 3, id, extended ? "true" : "false", remote ? "true" : "false", frame->can_dlc);
    if (!remote) for (i = 0; i < frame->can_dlc; i++) fprintf(out, "%02X", frame->data[i]);
    fputc('"', out);
    if (event->periodic_index) {
        fprintf(out, ",\"periodic\":{\"index\":%llu,\"total\":%u}",
                event->periodic_index, event->periodic_total);
    }
    fputc('}', out);
}

static void print_periodic(FILE *out, const struct periodic_task *task)
{
    static const char *const states[] = {"idle", "running", "complete", "stopped", "failed"};
    int extended = !!(task->frame.can_id & CAN_EFF_FLAG);
    unsigned id = task->frame.can_id & (extended ? CAN_EFF_MASK : CAN_SFF_MASK);

    fprintf(out, "{\"state\":\"%s\",\"interval\":%u,\"count\":%u,\"sent\":%llu,"
            "\"id\":\"%0*X\",\"remote\":%s,\"error\":\"%s\"}",
            states[task->state], task->interval, task->count, task->sent, extended ? 8 : 3, id,
            task->frame.can_id & CAN_RTR_FLAG ? "true" : "false", task->error ? task->error : "");
}

static void print_diagnostics(FILE *out, struct channel *link, unsigned long long now)
{
    static const char *const states[] = {
        [CAN_STATE_ERROR_ACTIVE] = "error-active", [CAN_STATE_ERROR_WARNING] = "error-warning",
        [CAN_STATE_ERROR_PASSIVE] = "error-passive", [CAN_STATE_BUS_OFF] = "bus-off",
        [CAN_STATE_STOPPED] = "stopped", [CAN_STATE_SLEEPING] = "sleeping"
    };
    struct can_diagnostics *diag = &link->diagnostics;
    const char *state = "unknown";

    if (link->index && now >= link->next_diagnostics_ms) {
        can_read_diagnostics(link->index, diag);
        link->next_diagnostics_ms = now + DIAGNOSTICS_INTERVAL_MS;
    }
    if (!link->index && !demo_mode) state = "missing";
    else if (!link->up) state = "stopped";
    else if (demo_mode) state = "simulated";
    else if (diag->has_state && diag->state < sizeof(states) / sizeof(states[0])) state = states[diag->state];

    fprintf(out, "{\"state\":\"%s\",\"errorFrames\":%s,\"txErrors\":", state, link->error_frames ? "true" : "false");
    if (link->index && diag->has_counters) {
        fprintf(out, "%u,\"rxErrors\":%u", (unsigned)diag->counters.txerr, (unsigned)diag->counters.rxerr);
    } else {
        fputs("null,\"rxErrors\":null", out);
    }
    if (link->index && diag->has_stats) {
        fprintf(out, ",\"busErrors\":%u,\"busOffs\":%u}", diag->stats.bus_error, diag->stats.bus_off);
    } else {
        fputs(",\"busErrors\":null,\"busOffs\":null}", out);
    }
}

void can_status(FILE *out, unsigned long long since, unsigned limit, int forward)
{
    unsigned i;
    unsigned long long now = monotonic_ms();
    unsigned long long start = since > latest ? latest : since;
    unsigned long long end = latest;
    unsigned history = forward ? FRAME_COUNT : limit;
    int missed;
    if (history > FRAME_COUNT) history = FRAME_COUNT;
    missed = limit && latest - start > history;
    if (missed) start = latest - history;
    if (forward && latest - start > limit) end = start + limit;
    fprintf(out, "{\"demo\":%s,\"epoch\":\"%s-%u\",\"latest\":%llu,\"next\":%llu,\"missed\":%s,\"links\":[",
            demo_mode ? "true" : "false", epoch, log_generation, latest, end, missed ? "true" : "false");
    for (i = 0; i < CAN_CHANNEL_COUNT; i++) {
        struct channel *link = &channels[i];
        refresh(link);
        fprintf(out, "%s{\"name\":\"%s\",\"present\":%s,\"up\":%s,\"bitrate\":%u,\"rx\":%llu,\"tx\":%llu,\"periodic\":",
                i ? "," : "", link->name, demo_mode || link->index ? "true" : "false",
                link->up ? "true" : "false", link->bitrate, link->rx, link->tx);
        print_periodic(out, &link->periodic);
        fputs(",\"diagnostic\":", out);
        print_diagnostics(out, link, now);
        fputc('}', out);
    }
    fputs("],\"frames\":[", out);
    if (limit) {
        unsigned long long seq;
        for (seq = start; seq < end; seq++) {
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

static int parse_unsigned(const char *value, unsigned min, unsigned max, unsigned *result)
{
    unsigned long parsed;
    if (!value || !*value || strspn(value, "0123456789") != strlen(value)) return 0;
    parsed = strtoul(value, NULL, 10);
    if (parsed < min || parsed > max) return 0;
    *result = parsed;
    return 1;
}

static const char *parse_frame(struct can_frame *frame, const char *format, const char *id,
                               const char *type, const char *data)
{
    unsigned dlc;
    size_t i, length = strlen(data);

    if (strcmp(format, "s") && strcmp(format, "e")) return "请选择标准帧或扩展帧。";
    if (strlen(id) > 8) return "CAN ID 超出帧格式范围。";
    for (i = 0; id[i]; i++) {
        int nibble = hex_nibble(id[i]);
        if (nibble < 0) return "CAN ID 必须为十六进制。";
        frame->can_id = frame->can_id * 16 + nibble;
    }
    if (frame->can_id > (*format == 's' ? CAN_SFF_MASK : CAN_EFF_MASK)) return "CAN ID 超出帧格式范围。";
    if (*format == 'e') frame->can_id |= CAN_EFF_FLAG;
    if (!strcmp(type, "r")) {
        if (!parse_unsigned(data, 0, 8, &dlc)) return "远程请求帧的 DLC 必须为 0～8。";
        frame->can_id |= CAN_RTR_FLAG;
        frame->can_dlc = dlc;
        return NULL;
    }
    if (strcmp(type, "d")) return "请选择数据帧或远程请求帧。";
    if (!strcmp(data, "-")) length = 0;
    if (length > 16 || length % 2) return "数据需要为 0～8 字节。";
    for (i = 0; i < length; i += 2) {
        int high = hex_nibble(data[i]);
        int low = hex_nibble(data[i + 1]);
        if (high < 0 || low < 0) return "数据必须为十六进制。";
        frame->data[i / 2] = (high << 4) | low;
    }
    frame->can_dlc = length / 2;
    return NULL;
}

static const char *transmit(unsigned index, const struct can_frame *frame,
                            struct periodic_task *task)
{
    struct channel *link = &channels[index];
    struct channel *peer = &channels[1 - index];

    if (!link->up) return "请先启用发送通道。";
    if (!demo_mode && link->fd < 0) return "无法打开该通道的 SocketCAN 接口。";
    if (!demo_mode && write(link->fd, frame, sizeof(*frame)) != sizeof(*frame)) {
        if (errno == ENOBUFS || errno == EAGAIN) return "发送队列已满，请检查总线和对端。";
        fprintf(stderr, "%s SocketCAN write: %s\n", link->name, strerror(errno));
        return "发送失败，请检查通道和总线。";
    }
    if (task) task->sent++;
    record(index, 1, frame, task);
    if (demo_mode && peer->up && peer->bitrate == link->bitrate) record(1 - index, 0, frame, NULL);
    return NULL;
}

int can_periodic_timeout(void)
{
    int timeout = -1;
    unsigned i;

    for (i = 0; i < CAN_CHANNEL_COUNT; i++) {
        struct channel *link = &channels[i];
        struct periodic_task *task = &link->periodic;
        unsigned long long now;
        int wait;

        if (task->state != PERIOD_RUNNING) continue;
        now = monotonic_ms();
        if (now >= task->due) {
            refresh(link);
            if (task->state != PERIOD_RUNNING) continue;
            task->error = transmit(i, &task->frame, task);
            if (task->error) {
                task->state = PERIOD_FAILED;
                continue;
            }
            if (task->count && task->sent >= task->count) {
                task->state = PERIOD_COMPLETE;
                continue;
            }
            now = monotonic_ms();
            task->due = now + task->interval;
        }
        wait = (int)(task->due - now);
        if (timeout < 0 || wait < timeout) timeout = wait;
    }
    return timeout;
}

static const char *start_periodic(unsigned index, const struct can_frame *frame, unsigned interval, unsigned count)
{
    struct channel *link = &channels[index];
    struct periodic_task *task = &link->periodic;

    if (!link->up) return "请先启用发送通道。";
    if (!demo_mode && link->fd < 0) return "无法打开该通道的 SocketCAN 接口。";
    if (task->state == PERIOD_RUNNING) return "该通道已有周期任务，请先停止。";
    *task = (struct periodic_task){
        .frame = *frame, .interval = interval, .count = count,
        .due = monotonic_ms(), .state = PERIOD_RUNNING
    };
    return NULL;
}

static const char *send_action(unsigned index, const char *format, char **save, int periodic)
{
    struct can_frame frame = {0};
    const char *id = strtok_r(NULL, " ", save);
    const char *type = strtok_r(NULL, " ", save);
    const char *data = strtok_r(NULL, " ", save);
    const char *message;
    unsigned interval, count;

    if (!format || !id || !type) return "报文字段无效。";
    if (!data && !periodic) {
        data = type;
        type = "d";
    }
    if (!data) return "报文字段无效。";
    message = parse_frame(&frame, format, id, type, data);
    if (message) return message;
    if (!periodic) {
        if (strtok_r(NULL, " ", save)) return "报文字段无效。";
        return transmit(index, &frame, NULL);
    }
    if (!parse_unsigned(strtok_r(NULL, " ", save), MIN_PERIOD_MS, MAX_PERIOD_MS, &interval)) return "周期必须为 1～60000 ms。";
    if (!parse_unsigned(strtok_r(NULL, " ", save), 0, MAX_REPEAT_COUNT, &count) || strtok_r(NULL, " ", save)) {
        return "发送次数必须为 0～99999，0 表示持续发送。";
    }
    return start_periodic(index, &frame, interval, count);
}

const char *can_action(const char *action, char *body)
{
    char *name, *value, *save = NULL;
    unsigned index, bitrate;
    struct channel *link;

    if (!strcmp(action, "clear")) {
        if (strcmp(body, "all")) return "清空参数无效。";
        latest = 0;
        log_generation++;
        for (index = 0; index < CAN_CHANNEL_COUNT; index++)
            channels[index].tx = channels[index].rx = 0;
        return NULL;
    }
    name = strtok_r(body, " ", &save);
    if (!name || (strcmp(name, "can0") && strcmp(name, "can1"))) return "请选择 can0 或 can1。";
    value = strtok_r(NULL, " ", &save);
    index = name[3] - '0';
    link = &channels[index];
    refresh(link);
    if (!strcmp(action, "periodic-stop")) {
        if (value) return "停止参数无效。";
        stop_periodic(link);
        return NULL;
    }
    if (!demo_mode && !link->index) return "板卡未提供该 CAN 接口。";
    if (!strcmp(action, "send")) return send_action(index, value, &save, 0);
    if (!strcmp(action, "periodic-start")) return send_action(index, value, &save, 1);
    if (!strcmp(action, "down")) {
        if (value) return "停用参数无效。";
        if (!demo_mode && ip_link(link->name, "down", NULL)) return "停用失败，请检查运行权限。";
        stop_periodic(link);
        close_channel(link);
        link->next_diagnostics_ms = 0;
        link->up = 0;
        return NULL;
    }
    if (!parse_unsigned(value, 10000, 1000000, &bitrate) || strtok_r(NULL, " ", &save)) return "波特率需在 10～1000 kbit/s 之间。";
    if (!demo_mode) {
        if (link->up && ip_link(link->name, "down", NULL)) return "无法关闭接口以重新配置，请检查权限。";
        stop_periodic(link);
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
        stop_periodic(link);
        link->bitrate = bitrate;
        link->up = 1;
    }
    return NULL;
}
