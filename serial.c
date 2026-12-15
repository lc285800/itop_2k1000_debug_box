#define _GNU_SOURCE
#include "serial.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SERIAL_TRANSFER_SIZE 512
#define SERIAL_EVENT_COUNT 256
#define RX_AUTO_MIN_MS 20
#define RX_IDLE_MAX_MS 2000
#define SERIAL_PORT_COUNT 2

struct serial_periodic {
    unsigned char data[SERIAL_TRANSFER_SIZE];
    size_t size;
    unsigned interval;
    unsigned count;
    unsigned long long sent;
    unsigned long long due;
    int active;
};

struct serial_port {
    const char *name;
    const char *device;
    int fd;
    int opened;
    unsigned generation;
    unsigned long long log_start;
    unsigned long long dropped_before;
    struct termios original;
    unsigned baud;
    char format[4];
    const char *error;
    unsigned long long tx;
    unsigned long long rx;
    unsigned char pending[SERIAL_TRANSFER_SIZE];
    size_t pending_size;
    size_t pending_offset;
    struct serial_periodic periodic;
    unsigned char received[SERIAL_TRANSFER_SIZE];
    size_t received_size;
    unsigned long long received_at;
    unsigned long long received_due;
    unsigned rx_idle_override;
    int rx_raw;
};

struct serial_event {
    unsigned long long ms;
    unsigned port;
    int tx;
    size_t size;
    unsigned long long sequence;
    unsigned total;
    unsigned char data[SERIAL_TRANSFER_SIZE];
};

static struct serial_port ports[SERIAL_PORT_COUNT] = {
    {.name = "232", .device = "/dev/ttyS3", .fd = -1, .baud = 115200, .format = "8N1"},
    {.name = "485", .device = "/dev/ttyS4", .fd = -1, .baud = 9600, .format = "8N1"}
};
static struct serial_event events[SERIAL_EVENT_COUNT];
static unsigned long long latest;
static int demo_mode;
static char epoch[64];
static pthread_t worker;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static int wake_fd = -1;
static int stopping;

static unsigned long long time_ms(clockid_t clock)
{
    struct timespec now;
    clock_gettime(clock, &now);
    return (unsigned long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void flush_received(unsigned index);
static void discard_pending(unsigned index);
static void *run_serial(void *unused);

static void wake_serial(void)
{
    uint64_t value = 1;
    ssize_t result;
    do { result = write(wake_fd, &value, sizeof(value)); } while (result < 0 && errno == EINTR);
}

static void close_port(struct serial_port *port)
{
    unsigned index = port - ports;
    flush_received(index);
    discard_pending(index);
    port->periodic.active = 0;
    if (port->fd >= 0) {
        tcsetattr(port->fd, TCSANOW, &port->original);
        ioctl(port->fd, TIOCNXCL);
        close(port->fd);
    }
    port->fd = -1;
    port->generation++;
    port->opened = 0;
    port->pending_size = 0;
    port->pending_offset = 0;
}

static void close_ports(void)
{
    unsigned i;
    pthread_mutex_lock(&mutex);
    stopping = 1;
    wake_serial();
    pthread_mutex_unlock(&mutex);
    pthread_join(worker, NULL);
    for (i = 0; i < SERIAL_PORT_COUNT; i++) close_port(&ports[i]);
    close(wake_fd);
}

int serial_init(int demo)
{
    struct timespec now;
    demo_mode = demo;
    clock_gettime(CLOCK_REALTIME, &now);
    snprintf(epoch, sizeof(epoch), "%lld-%ld-%ld", (long long)now.tv_sec, now.tv_nsec, (long)getpid());
    wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd < 0) return -1;
    if (pthread_create(&worker, NULL, run_serial, NULL) != 0) {
        close(wake_fd);
        return -1;
    }
    atexit(close_ports);
    return 0;
}

static int find_speed(const char *value, unsigned *baud, speed_t *speed)
{
    static const struct { const char *name; unsigned baud; speed_t speed; } rates[] = {
        {"1200", 1200, B1200}, {"2400", 2400, B2400}, {"4800", 4800, B4800},
        {"9600", 9600, B9600}, {"19200", 19200, B19200}, {"38400", 38400, B38400},
        {"57600", 57600, B57600}, {"115200", 115200, B115200}, {"230400", 230400, B230400},
        {"460800", 460800, B460800}
    };
    size_t i;
    for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        if (strcmp(value, rates[i].name)) continue;
        *baud = rates[i].baud;
        *speed = rates[i].speed;
        return 1;
    }
    return 0;
}

static const char *open_port(struct serial_port *port, const char *rate, const char *format)
{
    struct termios config, applied;
    unsigned baud;
    speed_t speed;
    int fd;
    tcflag_t framing = CSIZE | CSTOPB | PARENB | PARODD;

    if (port->opened) return "请先关闭串口，再修改参数。";
    if (!find_speed(rate, &baud, &speed)) return "不支持该波特率。";
    if (strlen(format) != 3 || !strchr("78", format[0]) || !strchr("NEO", format[1]) || !strchr("12", format[2])) {
        return "串口参数无效。";
    }
    if (!demo_mode) {
        fd = open(port->device, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            if (errno == EBUSY) return "串口正被占用。";
            if (errno == EACCES) return "当前用户没有串口访问权限。";
            return "无法打开板载串口，请检查设备节点和驱动。";
        }
        /* Linux can let a privileged process open a TIOCEXCL tty. Use an
         * inode lock to coordinate all debug box instances before configuring it. */
        if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
            const char *message = errno == EWOULDBLOCK ? "串口已被另一个调试盒实例打开。" : "无法锁定串口设备。";
            close(fd);
            return message;
        }
        if (ioctl(fd, TIOCEXCL) < 0) {
            close(fd);
            return "无法独占串口。";
        }
        if (tcgetattr(fd, &port->original) < 0) {
            ioctl(fd, TIOCNXCL);
            close(fd);
            return "无法读取串口参数。";
        }
        port->fd = fd;
        config = port->original;
        cfmakeraw(&config);
        config.c_cflag &= ~(framing | CRTSCTS);
        config.c_cflag |= CLOCAL | CREAD | (format[0] == '7' ? CS7 : CS8);
        if (format[1] != 'N') config.c_cflag |= PARENB;
        if (format[1] == 'O') config.c_cflag |= PARODD;
        if (format[2] == '2') config.c_cflag |= CSTOPB;
        config.c_iflag &= ~(IXON | IXOFF | IXANY | IGNPAR | INPCK);
        if (format[1] != 'N') config.c_iflag |= INPCK | IGNPAR;
        config.c_cc[VMIN] = 0;
        config.c_cc[VTIME] = 0;
        if (cfsetispeed(&config, speed) < 0 || cfsetospeed(&config, speed) < 0 ||
            tcsetattr(fd, TCSANOW, &config) < 0 || tcgetattr(fd, &applied) < 0 ||
            (applied.c_cflag & framing) != (config.c_cflag & framing) ||
            cfgetispeed(&applied) != speed || cfgetospeed(&applied) != speed) {
            close_port(port);
            return "驱动没有接受所选串口参数。";
        }
    }
    port->opened = 1;
    port->generation++;
    port->baud = baud;
    memcpy(port->format, format, sizeof(port->format));
    port->error = NULL;
    return NULL;
}

static void record(unsigned index, int tx, const unsigned char *data, size_t size,
                   unsigned long long ms, unsigned long long sequence, unsigned total)
{
    struct serial_event *event = &events[latest % SERIAL_EVENT_COUNT];
    if (latest >= SERIAL_EVENT_COUNT && latest - SERIAL_EVENT_COUNT >= ports[event->port].log_start)
        ports[event->port].dropped_before = latest - SERIAL_EVENT_COUNT + 1;
    latest++;
    event->ms = ms;
    event->port = index;
    event->tx = tx;
    event->size = size;
    event->sequence = sequence;
    event->total = total;
    memcpy(event->data, data, size);
}

static void flush_received(unsigned index)
{
    struct serial_port *port = &ports[index];
    if (!port->received_size) return;
    record(index, 0, port->received, port->received_size, port->received_at, 0, 0);
    port->received_size = 0;
}

static unsigned rx_idle_ms(const struct serial_port *port)
{
    if (port->rx_raw) return 0;
    if (port->rx_idle_override) return port->rx_idle_override;
    unsigned bits = 1 + (port->format[0] - '0') + (port->format[1] != 'N') + (port->format[2] - '0');
    unsigned characters_ms = (4000 * bits + port->baud - 1) / port->baud;
    /* Termios reports when data is delivered to userspace. Allow for
     * driver and scheduler jitter as well as the configured symbol rate. */
    return characters_ms < RX_AUTO_MIN_MS ? RX_AUTO_MIN_MS : characters_ms;
}

static void collect_received(unsigned index, const unsigned char *data, size_t size)
{
    struct serial_port *port = &ports[index];
    unsigned long long now = time_ms(CLOCK_MONOTONIC);
    if (port->received_size && now >= port->received_due) flush_received(index);
    port->rx += size;
    while (size) {
        size_t capacity = sizeof(port->received);
        size_t available = capacity - port->received_size;
        size_t chunk = size < available ? size : available;
        if (!port->received_size) port->received_at = time_ms(CLOCK_REALTIME);
        memcpy(port->received + port->received_size, data, chunk);
        port->received_size += chunk;
        data += chunk;
        size -= chunk;
        if (port->received_size == capacity) flush_received(index);
    }
    if (port->rx_raw) flush_received(index);
    else port->received_due = now + rx_idle_ms(port);
}

static void discard_pending(unsigned index)
{
    struct serial_port *port = &ports[index];
    if (port->pending_offset) {
        record(index, 1, port->pending, port->pending_offset, time_ms(CLOCK_REALTIME), 0, 0);
    }
    port->pending_size = port->pending_offset = 0;
}

static void finish_send(unsigned index)
{
    struct serial_port *port = &ports[index];
    struct serial_periodic *task = &port->periodic;
    if (task->active) {
        task->sent++;
        record(index, 1, port->pending, port->pending_size, time_ms(CLOCK_REALTIME), task->sent, task->count);
        if (task->count && task->sent >= task->count) task->active = 0;
        else task->due = time_ms(CLOCK_MONOTONIC) + task->interval;
    } else {
        record(index, 1, port->pending, port->pending_size, time_ms(CLOCK_REALTIME), 0, 0);
    }
    port->pending_size = port->pending_offset = 0;
}

static void queue_send(unsigned index, const unsigned char *data, size_t size)
{
    struct serial_port *port = &ports[index];
    memcpy(port->pending, data, size);
    port->pending_size = size;
    if (demo_mode) {
        port->tx += size;
        finish_send(index);
        collect_received(index, data, size);
    }
}

static int serial_timeout(void)
{
    int timeout = -1;
    unsigned i;
    for (i = 0; i < SERIAL_PORT_COUNT; i++) {
        struct serial_port *port = &ports[i];
        struct serial_periodic *task = &port->periodic;
        unsigned long long now = time_ms(CLOCK_MONOTONIC);
        if (port->received_size && port->received_due <= now) flush_received(i);
        if (task->active && !port->pending_size && task->due <= now) queue_send(i, task->data, task->size);
        /* Loopback can create a fresh RX packet while dispatching TX. */
        now = time_ms(CLOCK_MONOTONIC);
        if (port->received_size) {
            int wait = port->received_due > now ? (int)(port->received_due - now) : 0;
            if (timeout < 0 || wait < timeout) timeout = wait;
        }
        if (task->active && !port->pending_size) {
            int wait = task->due > now ? (int)(task->due - now) : 0;
            if (timeout < 0 || wait < timeout) timeout = wait;
        }
    }
    return timeout;
}

static void serial_pollfds(struct pollfd *fds)
{
    unsigned i;
    for (i = 0; i < SERIAL_PORT_COUNT; i++) {
        fds[i].fd = ports[i].fd;
        fds[i].events = POLLIN;
        if (ports[i].pending_size) fds[i].events |= POLLOUT;
    }
}

static void serial_process(const struct pollfd *fds)
{
    unsigned char data[SERIAL_TRANSFER_SIZE];
    unsigned i, budget;
    for (i = 0; i < SERIAL_PORT_COUNT; i++) {
        struct serial_port *port = &ports[i];
        if (fds[i].revents & POLLIN) {
            for (budget = 0; budget < 16; budget++) {
                ssize_t received = read(port->fd, data, sizeof(data));
                if (received <= 0) break;
                collect_received(i, data, received);
            }
        }
        if (fds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            close_port(port);
            port->error = "串口已断开或驱动报告错误。";
            continue;
        }
        if ((fds[i].revents & POLLOUT) && port->pending_size) {
            unsigned char *start = port->pending + port->pending_offset;
            ssize_t sent = write(port->fd, start, port->pending_size - port->pending_offset);
            if (sent > 0) {
                port->tx += sent;
                port->pending_offset += sent;
                if (port->pending_offset == port->pending_size) finish_send(i);
            } else if (sent < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                close_port(port);
                port->error = "写入串口失败，未发送的数据已取消。";
            }
        }
    }
}

static void *run_serial(void *unused)
{
    struct pollfd fds[1 + SERIAL_PORT_COUNT] = {{.fd = wake_fd, .events = POLLIN}};
    unsigned generations[SERIAL_PORT_COUNT], i;
    (void)unused;
    for (;;) {
        int timeout, result;
        uint64_t value;
        pthread_mutex_lock(&mutex);
        if (stopping) {
            pthread_mutex_unlock(&mutex);
            return NULL;
        }
        timeout = serial_timeout();
        serial_pollfds(fds + 1);
        for (i = 0; i < SERIAL_PORT_COUNT; i++) generations[i] = ports[i].generation;
        pthread_mutex_unlock(&mutex);

        result = poll(fds, sizeof(fds) / sizeof(fds[0]), timeout);
        if (result <= 0) continue;
        if (fds[0].revents & POLLIN) {
            ssize_t drained = read(wake_fd, &value, sizeof(value));
            if (drained < 0 && errno == EINTR) continue;
        }
        pthread_mutex_lock(&mutex);
        for (i = 0; i < SERIAL_PORT_COUNT; i++) {
            if (generations[i] != ports[i].generation) fds[i + 1].revents = 0;
        }
        if (!stopping) serial_process(fds + 1);
        pthread_mutex_unlock(&mutex);
    }
}

void serial_status(FILE *out, unsigned long long since, unsigned limit)
{
    unsigned i;
    struct serial_port snapshot[SERIAL_PORT_COUNT];
    struct serial_event batch[SERIAL_EVENT_COUNT];
    unsigned long long end;
    unsigned long long seq;
    if (limit > SERIAL_EVENT_COUNT) limit = SERIAL_EVENT_COUNT;
    pthread_mutex_lock(&mutex);
    end = latest;
    unsigned count = 0;
    int missed = 0;
    memcpy(snapshot, ports, sizeof(snapshot));
    for (i = 0; limit && i < SERIAL_PORT_COUNT; i++)
        if (since < ports[i].dropped_before) missed = 1;
    /* Select the newest visible records, ignoring cleared slots on either port. */
    for (seq = end; limit && seq > since && end - seq < SERIAL_EVENT_COUNT;) {
        const struct serial_event *event = &events[--seq % SERIAL_EVENT_COUNT];
        if (seq < ports[event->port].log_start) continue;
        if (count == limit) { missed = 1; break; }
        batch[count++] = *event;
    }
    pthread_mutex_unlock(&mutex);
    fprintf(out, "{\"demo\":%s,\"epoch\":\"%s\",\"latest\":%llu,\"missed\":%s,\"ports\":[",
            demo_mode ? "true" : "false", epoch, end, missed ? "true" : "false");
    for (i = 0; i < SERIAL_PORT_COUNT; i++) {
        const struct serial_port *port = &snapshot[i];
        fprintf(out, "%s{\"name\":\"%s\",\"device\":\"%s\",\"opened\":%s,\"baud\":%u,"
                "\"format\":\"%s\",\"logStart\":%llu,\"tx\":%llu,\"rx\":%llu,\"pending\":%zu,\"error\":\"%s\","
                 "\"rxIdleMs\":%u,\"rxMode\":\"%s\","
                 "\"periodic\":{\"active\":%s,\"interval\":%u,\"count\":%u,\"sent\":%llu}}",
                i ? "," : "", port->name, port->device, port->opened ? "true" : "false", port->baud, port->format,
                port->log_start, port->tx, port->rx, port->pending_size - port->pending_offset, port->error ? port->error : "",
                rx_idle_ms(port), port->rx_raw ? "raw" : port->rx_idle_override ? "manual" : "auto",
                port->periodic.active ? "true" : "false", port->periodic.interval, port->periodic.count, port->periodic.sent);
    }
    fputs("],\"events\":[", out);
    for (seq = 0; seq < count; seq++) {
        const struct serial_event *event = &batch[count - 1 - seq];
        fprintf(out, "%s{\"ms\":%llu,\"port\":\"%s\",\"direction\":\"%s\",\"hex\":\"",
                seq ? "," : "", event->ms, snapshot[event->port].name, event->tx ? "TX" : "RX");
        for (i = 0; i < event->size; i++) fprintf(out, "%02X", event->data[i]);
        fputc('"', out);
        if (event->sequence) fprintf(out, ",\"sequence\":%llu,\"total\":%u", event->sequence, event->total);
        fputc('}', out);
    }
    fputs("]}", out);
}

static int hex_nibble(char digit)
{
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    return -1;
}

static const char *decode_hex(const char *hex, unsigned char *data, size_t *size)
{
    size_t length = strlen(hex), i;
    if (!length || length % 2 || length > 2 * SERIAL_TRANSFER_SIZE) return "每次发送 1～512 字节。";
    for (i = 0; i < length; i += 2) {
        int high = hex_nibble(hex[i]);
        int low = hex_nibble(hex[i + 1]);
        if (high < 0 || low < 0) return "发送内容必须为十六进制字节。";
        data[i / 2] = (high << 4) | low;
    }
    *size = length / 2;
    return NULL;
}

static int parse_number(const char *text, unsigned min, unsigned max, unsigned *value)
{
    unsigned long parsed;
    if (!text || !*text || strspn(text, "0123456789") != strlen(text)) return 0;
    parsed = strtoul(text, NULL, 10);
    if (parsed < min || parsed > max) return 0;
    *value = parsed;
    return 1;
}

static const char *send_action(unsigned index, const char *hex, char **save, int periodic)
{
    struct serial_port *port = &ports[index];
    struct serial_periodic task = {.data = {0}};
    const char *error;
    if (!port->opened) return "请先打开串口。";
    if (port->periodic.active || port->pending_size) return "串口正在发送，请先停止周期任务或等待发送完成。";
    if (!hex) return "发送内容无效。";
    error = decode_hex(hex, task.data, &task.size);
    if (error) return error;
    if (!periodic) {
        if (strtok_r(NULL, " ", save)) return "发送内容无效。";
        queue_send(index, task.data, task.size);
        return NULL;
    }
    if (!parse_number(strtok_r(NULL, " ", save), 10, 60000, &task.interval)) return "周期必须为 10～60000 ms。";
    if (!parse_number(strtok_r(NULL, " ", save), 0, 99999, &task.count) || strtok_r(NULL, " ", save)) {
        return "次数必须为 0～99999，0 表示持续发送。";
    }
    task.active = 1;
    task.due = time_ms(CLOCK_MONOTONIC);
    port->periodic = task;
    return NULL;
}

static const char *perform_action(const char *action, char *body)
{
    char *save = NULL;
    const char *name = strtok_r(body, " ", &save);
    const char *value = strtok_r(NULL, " ", &save);
    unsigned index;

    if (!name || (strcmp(name, "232") && strcmp(name, "485"))) return "请选择 RS-232 或 RS-485。";
    index = strcmp(name, "232") != 0;
    if (!strcmp(action, "clear")) {
        struct serial_port *port = &ports[index];
        if (value) return "清空参数无效。";
        /* The ring is shared. Keep the other port's cursor and history intact. */
        port->log_start = latest;
        port->dropped_before = 0;
        port->tx = port->rx = 0;
        port->received_size = 0;
        /* Keep the unwritten suffix without logging the pre-clear prefix again. */
        if (port->pending_offset) {
            port->pending_size -= port->pending_offset;
            memmove(port->pending, port->pending + port->pending_offset, port->pending_size);
            port->pending_offset = 0;
        }
        return NULL;
    }
    if (!strcmp(action, "open")) {
        const char *format = strtok_r(NULL, " ", &save);
        if (!value || !format || strtok_r(NULL, " ", &save)) return "串口参数无效。";
        return open_port(&ports[index], value, format);
    }
    if (!strcmp(action, "send")) return send_action(index, value, &save, 0);
    if (!strcmp(action, "periodic-start")) return send_action(index, value, &save, 1);
    if (!strcmp(action, "rx-idle")) {
        unsigned idle = 0;
        int raw = value && !strcmp(value, "raw");
        if ((!raw && !parse_number(value, 0, RX_IDLE_MAX_MS, &idle)) || strtok_r(NULL, " ", &save)) {
            return "接收空闲间隔无效。";
        }
        if (ports[index].rx_idle_override != idle || ports[index].rx_raw != raw) {
            flush_received(index);
            ports[index].rx_idle_override = idle;
            ports[index].rx_raw = raw;
        }
        return NULL;
    }
    if (value) return "关闭参数无效。";
    if (!strcmp(action, "periodic-stop")) {
        if (ports[index].periodic.active) discard_pending(index);
        ports[index].periodic.active = 0;
        return NULL;
    }
    close_port(&ports[index]);
    ports[index].error = NULL;
    return NULL;
}

const char *serial_action(const char *action, char *body)
{
    const char *result;
    pthread_mutex_lock(&mutex);
    result = perform_action(action, body);
    wake_serial();
    pthread_mutex_unlock(&mutex);
    return result;
}
