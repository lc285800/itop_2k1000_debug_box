#define _GNU_SOURCE
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEVICE "eth1"
#define MAX_DATA 512
#define LOG_CAPACITY 128
#define CONNECT_TIMEOUT 4000

enum protocol { IDLE, TCP_CLIENT, TCP_SERVER, UDP };
enum poll_slot { LISTENER, CONNECTION, PROBE, PING };

struct interface {
    struct in_addr address;
    unsigned prefix;
    unsigned addresses;
    int present;
    int up;
};

struct event {
    unsigned long long ms;
    struct sockaddr_in peer;
    unsigned char data[MAX_DATA];
    size_t size;
    size_t original_size;
    int tx;
    int datagram;
};

static struct {
    enum protocol mode;
    int listener;
    int fd;
    struct sockaddr_in peer;
    struct sockaddr_in destination;
    struct sockaddr_in pending_peer;
    unsigned local_port;
    unsigned long long deadline;
    unsigned char pending[MAX_DATA];
    size_t size;
    size_t offset;
    const char *notice;
} session = {.listener = -1, .fd = -1};

static struct {
    int fd;
    unsigned long long deadline;
    const char *result;
} probe = {.fd = -1, .result = "idle"};

static struct {
    int fd;
    pid_t pid;
    unsigned long long deadline;
    size_t size;
    char output[1600];
    const char *result;
} ping_job = {.fd = -1, .result = "idle"};

static struct {
    int available;
    int switching;
    pid_t pid;
    FILE *output;
    unsigned long long refresh_at;
    char mode[8];
    char manual_ip[INET_ADDRSTRLEN];
    unsigned prefix;
    const char *target;
    const char *result;
} profile = {.mode = "unknown", .result = "idle"};

static struct event events[LOG_CAPACITY];
static unsigned long long latest;
static unsigned long long tx_bytes;
static unsigned long long rx_bytes;
static char epoch[64];
static int simulated;

static unsigned long long milliseconds(clockid_t clock_id)
{
    struct timespec now;
    clock_gettime(clock_id, &now);
    return (unsigned long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void interface_info(struct interface *link)
{
    struct ifaddrs *list, *item;
    memset(link, 0, sizeof(*link));
    if (simulated) {
        link->present = link->up = link->addresses = 1;
        link->address.s_addr = htonl(INADDR_LOOPBACK);
        link->prefix = 8;
        return;
    }
    if (getifaddrs(&list) < 0) return;
    for (item = list; item; item = item->ifa_next) {
        uint32_t mask;
        if (strcmp(item->ifa_name, DEVICE)) continue;
        link->present = 1;
        link->up = !!(item->ifa_flags & IFF_UP);
        if (!item->ifa_addr || !item->ifa_netmask || item->ifa_addr->sa_family != AF_INET) continue;
        if (link->addresses++) continue;
        link->address = ((struct sockaddr_in *)item->ifa_addr)->sin_addr;
        mask = ntohl(((struct sockaddr_in *)item->ifa_netmask)->sin_addr.s_addr);
        for (; mask & 0x80000000U; mask <<= 1) link->prefix++;
    }
    freeifaddrs(list);
}

static int number(const char *text, unsigned min, unsigned max, unsigned *value)
{
    unsigned long parsed;
    if (!text || !*text || strspn(text, "0123456789") != strlen(text)) return 0;
    parsed = strtoul(text, NULL, 10);
    if (parsed < min || parsed > max) return 0;
    *value = parsed;
    return 1;
}

static int ipv4(const char *text, struct in_addr *address)
{
    uint32_t value;
    if (!text || inet_pton(AF_INET, text, address) != 1) return 0;
    value = ntohl(address->s_addr);
    return (value >> 24) != 0 && (simulated || (value >> 24) != 127) && value < 0xe0000000U;
}

static int overlap_management(struct in_addr address, unsigned prefix)
{
    struct ifaddrs *list, *item;
    uint32_t proposed_mask = 0xffffffffU << (32 - prefix);
    int overlap = 0;
    if (getifaddrs(&list) < 0) return 1;
    for (item = list; item; item = item->ifa_next) {
        uint32_t mask, management;
        if (strcmp(item->ifa_name, "eth0") || !item->ifa_addr || !item->ifa_netmask || item->ifa_addr->sa_family != AF_INET) continue;
        mask = proposed_mask & ntohl(((struct sockaddr_in *)item->ifa_netmask)->sin_addr.s_addr);
        management = ntohl(((struct sockaddr_in *)item->ifa_addr)->sin_addr.s_addr);
        if ((ntohl(address.s_addr) & mask) == (management & mask)) overlap = 1;
    }
    freeifaddrs(list);
    return overlap;
}

static void finish_profile(void)
{
    int status;
    pid_t child = waitpid(profile.pid, &status, WNOHANG);
    if (!child || (child < 0 && errno == EINTR)) return;
    int code = child > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code == 0) {
        char mode[8], cidr[INET_ADDRSTRLEN + 3];
        rewind(profile.output);
        if (fscanf(profile.output, "%7s %18s", mode, cidr) == 2 &&
            (!strcmp(mode, "manual") || !strcmp(mode, "dhcp") || !strcmp(mode, "unknown"))) {
            struct in_addr address;
            char *slash = strchr(cidr, '/');
            strcpy(profile.mode, mode);
            if (slash) {
                *slash++ = '\0';
                if (ipv4(cidr, &address) && number(slash, 1, 32, &profile.prefix)) strcpy(profile.manual_ip, cidr);
            }
        }
    }
    if (profile.switching) {
        profile.result = code == 0 ? "applied" : code == 3 ? "no-lease" : code == 4 ? "overlap" :
                         code == 5 ? "restore-failed" : "failed";
        profile.switching = 0;
    }
    profile.pid = 0;
    fclose(profile.output);
    profile.output = NULL;
    profile.refresh_at = milliseconds(CLOCK_MONOTONIC) + (code == 0 ? 3500 : 300);
}

static int launch_profile(const char *action, const char *address)
{
    char *const arguments[] = {"/bin/sh", "deployment/eth1-network.sh", (char *)action, (char *)address, NULL};
    if (profile.pid) {
        /* A status query can be interrupted to accept an apply operation immediately. */
        kill(profile.pid, SIGTERM);
        while (waitpid(profile.pid, NULL, 0) < 0 && errno == EINTR) {}
        fclose(profile.output);
        profile.pid = 0;
    }
    profile.output = tmpfile();
    if (!profile.output) return 0;
    int fd = fileno(profile.output);
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        fclose(profile.output);
        return 0;
    }
    pid_t child = fork();
    if (!child) {
        if (dup2(fd, STDOUT_FILENO) < 0) _exit(127);
        execv(arguments[0], arguments);
        _exit(127);
    }
    if (child < 0) {
        fclose(profile.output);
        return 0;
    }
    profile.pid = child;
    return 1;
}

static const char *switch_profile(const char *mode, const char *address)
{
    if (session.mode || probe.fd >= 0 || ping_job.pid) return "请先结束正在运行的网络测试。";
    if (!profile.available) return "板端 NetworkManager 配置工具不可用。";
    if (profile.switching) return "eth1 正在切换地址，请稍候。";
    if (!launch_profile(mode, address)) return "无法启动 eth1 地址配置。";
    profile.switching = 1;
    profile.target = mode;
    profile.result = "switching";
    return NULL;
}

static const char *configure(const char *text, const char *length)
{
    struct in_addr address;
    unsigned prefix;
    char cidr[INET_ADDRSTRLEN + 3];

    if (!ipv4(text, &address) || !number(length, 1, 32, &prefix)) return "请输入有效的 IPv4 地址和前缀长度。";
    if (prefix < 31) {
        uint32_t host_mask = 0xffffffffU >> prefix;
        uint32_t host = ntohl(address.s_addr) & host_mask;
        if (!host || host == host_mask) return "请输入网段内的主机地址。";
    }
    if (overlap_management(address, prefix)) return "该网段与 eth0 管理口重叠。";
    snprintf(cidr, sizeof(cidr), "%s/%u", text, prefix);
    return switch_profile("manual", cidr);
}

static int bound_socket(int type, unsigned port)
{
    struct interface link;
    struct sockaddr_in local = {.sin_family = AF_INET};
    int fd, reuse = 1;
    interface_info(&link);
    if (!link.up || !link.addresses) return -1;
    local.sin_addr = link.address;
    local.sin_port = htons(port);
    fd = socket(AF_INET, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (type == SOCK_STREAM) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if ((!simulated && setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, DEVICE, sizeof(DEVICE)) < 0) ||
        bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void disconnect(void)
{
    if (session.fd >= 0) close(session.fd);
    session.fd = -1;
    session.deadline = 0;
    session.size = session.offset = 0;
    memset(&session.peer, 0, sizeof(session.peer));
    if (session.mode != TCP_SERVER) {
        session.mode = IDLE;
        session.local_port = 0;
        memset(&session.destination, 0, sizeof(session.destination));
    }
}

static void stop_session(void)
{
    disconnect();
    if (session.listener >= 0) close(session.listener);
    session.listener = -1;
    session.mode = IDLE;
    session.local_port = 0;
    session.notice = NULL;
}

static const char *connection_result(int error)
{
    if (error == 0) return "connected";
    if (error == ECONNREFUSED) return "refused";
    if (error == ETIMEDOUT) return "timeout";
    return "failed";
}

static const char *start_session(const char *kind, const char *target, const char *peer_port, const char *local_port)
{
    struct sockaddr_in remote = {.sin_family = AF_INET};
    struct sockaddr_in local;
    socklen_t length = sizeof(local);
    enum protocol mode;
    unsigned dst, src;
    int fd, pending = 0;

    if (session.mode) return "请先停止当前测试会话。";
    if (!strcmp(kind, "tcp-client")) mode = TCP_CLIENT;
    else if (!strcmp(kind, "tcp-server")) mode = TCP_SERVER;
    else if (!strcmp(kind, "udp")) mode = UDP;
    else return "请选择 TCP 客户端、TCP 服务端或 UDP。";
    if (!number(peer_port, 0, 65535, &dst) || !number(local_port, 0, 65535, &src)) return "端口无效。";
    if ((mode == TCP_CLIENT || (mode == UDP && strcmp(target, "-"))) && (!dst || !ipv4(target, &remote.sin_addr))) {
        return "请输入对端 IPv4 地址和端口。";
    }
    if ((mode == TCP_SERVER || mode == UDP) && !src) return "请输入本地监听端口。";
    remote.sin_port = htons(remote.sin_addr.s_addr ? dst : 0);
    fd = bound_socket(mode == UDP ? SOCK_DGRAM : SOCK_STREAM, mode == TCP_CLIENT ? 0 : src);
    if (fd < 0) return "无法绑定测试口，请检查 eth1 的地址和端口占用。";
    if (mode == TCP_CLIENT && connect(fd, (struct sockaddr *)&remote, sizeof(remote)) < 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            return "TCP 无法连接对端，请检查链路或运行端口检测。";
        }
        pending = 1;
    }
    if ((mode == TCP_SERVER && listen(fd, 4) < 0) || getsockname(fd, (struct sockaddr *)&local, &length) < 0) {
        close(fd);
        return "启动网络会话失败。";
    }
    session.mode = mode;
    session.local_port = ntohs(local.sin_port);
    session.notice = NULL;
    session.destination = remote;
    if (mode == TCP_SERVER) session.listener = fd;
    else session.fd = fd;
    if (mode == TCP_CLIENT) session.peer = remote;
    if (pending) session.deadline = milliseconds(CLOCK_MONOTONIC) + CONNECT_TIMEOUT;
    return NULL;
}

static void record(int tx, const struct sockaddr_in *peer, const unsigned char *data, size_t size, size_t original_size)
{
    struct event *event = &events[latest++ % LOG_CAPACITY];
    event->ms = milliseconds(CLOCK_REALTIME);
    event->peer = *peer;
    event->size = size;
    event->original_size = original_size;
    memcpy(event->data, data, size);
    event->tx = tx;
    event->datagram = session.mode == UDP;
    if (tx) tx_bytes += original_size;
    else rx_bytes += original_size;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static const char *send_data(const char *text)
{
    size_t i, length = strlen(text);
    if (session.fd < 0 || session.deadline) return "请先建立网络连接。";
    if (!length || length > 2 * MAX_DATA || length % 2) return "每次发送须为 1～512 字节。";
    if (session.size) return "上一组数据仍在发送。";
    if (session.mode == UDP && !session.destination.sin_port && !session.peer.sin_port) return "请指定目标或先收到一个 UDP 数据报。";
    for (i = 0; i < length; i += 2) {
        int high = hex_value(text[i]), low = hex_value(text[i + 1]);
        if (high < 0 || low < 0) return "HEX 字节无效。";
        session.pending[i / 2] = 16 * high + low;
    }
    session.size = length / 2;
    session.offset = 0;
    session.pending_peer = session.destination.sin_port ? session.destination : session.peer;
    return NULL;
}

static void receive_data(void)
{
    unsigned char data[MAX_DATA];
    unsigned i;
    for (i = 0; i < 12; i++) {
        struct sockaddr_in peer = session.peer;
        socklen_t length = sizeof(peer);
        ssize_t size = session.mode == UDP ? recvfrom(session.fd, data, sizeof(data), MSG_TRUNC,
                        (struct sockaddr *)&peer, &length) : recv(session.fd, data, sizeof(data), 0);
        if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
        if (size < 0 || (!size && session.mode != UDP)) {
            session.notice = size < 0 ? "接收失败，会话已断开。" : "TCP 对端已断开。";
            disconnect();
            break;
        }
        session.peer = peer;
        record(0, &peer, data, (size_t)size > sizeof(data) ? sizeof(data) : (size_t)size, size);
    }
}

static void write_data(void)
{
    const struct sockaddr_in *peer = &session.pending_peer;
    ssize_t sent;
    if (session.mode == UDP) {
        sent = sendto(session.fd, session.pending, session.size, 0, (const struct sockaddr *)peer, sizeof(*peer));
    } else {
        sent = send(session.fd, session.pending + session.offset, session.size - session.offset, MSG_NOSIGNAL);
    }
    if (sent < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return;
        session.notice = "发送失败。";
        session.size = session.offset = 0;
        if (session.mode != UDP) disconnect();
        return;
    }
    if (sent > 0) record(1, peer, session.pending + session.offset, sent, sent);
    session.offset += sent;
    if (session.offset == session.size || session.mode == UDP) session.size = session.offset = 0;
}

static const char *start_probe(const char *target, const char *port)
{
    struct sockaddr_in remote = {.sin_family = AF_INET};
    unsigned dst;
    int fd;
    if (probe.fd >= 0) return "TCP 端口检测正在运行。";
    if (!ipv4(target, &remote.sin_addr) || !number(port, 1, 65535, &dst)) return "请输入有效目标和端口。";
    fd = bound_socket(SOCK_STREAM, 0);
    if (fd < 0) return "无法绑定 eth1，请检查测试口地址。";
    remote.sin_port = htons(dst);
    if (connect(fd, (struct sockaddr *)&remote, sizeof(remote)) == 0) {
        probe.result = "connected";
        close(fd);
    } else if (errno == EINPROGRESS) {
        probe.fd = fd;
        probe.result = "running";
        probe.deadline = milliseconds(CLOCK_MONOTONIC) + CONNECT_TIMEOUT;
    } else {
        probe.result = connection_result(errno);
        close(fd);
    }
    return NULL;
}

static const char *start_ping(const char *target)
{
    struct interface link;
    struct in_addr address;
    int pipe[2];
    pid_t child;
    char *const args[] = {"/bin/ping", "-n", "-I", simulated ? "lo" : DEVICE, "-c", "3", "-W", "1", (char *)target, NULL};
    if (ping_job.pid) return "Ping 正在运行。";
    if (!ipv4(target, &address)) return "请输入有效的对端 IPv4 地址。";
    interface_info(&link);
    if (!link.up || !link.addresses) return "请先为 eth1 配置 IPv4 地址。";
    if (pipe2(pipe, O_CLOEXEC) < 0) return "无法启动 Ping。";
    if (fcntl(pipe[0], F_SETFL, O_NONBLOCK) < 0) {
        close(pipe[0]); close(pipe[1]);
        return "无法启动 Ping。";
    }
    child = fork();
    if (!child) {
        close(pipe[0]);
        if (dup2(pipe[1], STDOUT_FILENO) < 0 || dup2(pipe[1], STDERR_FILENO) < 0) _exit(127);
        close(pipe[1]);
        execv(args[0], args);
        _exit(127);
    }
    close(pipe[1]);
    if (child < 0) { close(pipe[0]); return "无法启动 Ping。"; }
    ping_job.fd = pipe[0];
    ping_job.pid = child;
    ping_job.size = 0;
    ping_job.output[0] = '\0';
    ping_job.result = "running";
    ping_job.deadline = milliseconds(CLOCK_MONOTONIC) + 6000;
    return NULL;
}

static void read_ping(void)
{
    char part[256];
    ssize_t read_count;
    if (ping_job.fd < 0) return;
    while ((read_count = read(ping_job.fd, part, sizeof(part))) > 0) {
        size_t space = sizeof(ping_job.output) - ping_job.size - 1;
        size_t copied = (size_t)read_count < space ? (size_t)read_count : space;
        memcpy(ping_job.output + ping_job.size, part, copied);
        ping_job.size += copied;
        ping_job.output[ping_job.size] = '\0';
    }
    if (read_count == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
        close(ping_job.fd);
        ping_job.fd = -1;
    }
}

static int delay_until(int current, unsigned long long due, unsigned long long now)
{
    int next = due > now ? (int)(due - now) : 0;
    return current < 0 || next < current ? next : current;
}

int net_timeout(void)
{
    unsigned long long now = milliseconds(CLOCK_MONOTONIC);
    int delay = -1;
    if (profile.available) {
        if (profile.pid) finish_profile();
        if (!profile.pid && now >= profile.refresh_at) {
            if (!launch_profile("status", NULL)) profile.refresh_at = now + 3500;
        }
        if (profile.pid) delay = delay_until(delay, now + 100, now);
    }
    if (session.deadline && session.deadline <= now) {
        session.notice = "TCP 连接超时。";
        disconnect();
    }
    if (session.deadline) delay = delay_until(delay, session.deadline, now);
    if (probe.fd >= 0 && probe.deadline <= now) {
        close(probe.fd);
        probe.fd = -1;
        probe.result = "timeout";
    }
    if (probe.fd >= 0) delay = delay_until(delay, probe.deadline, now);
    if (ping_job.pid) {
        int status;
        pid_t child = waitpid(ping_job.pid, &status, WNOHANG);
        if (child > 0) {
            read_ping();
            if (strcmp(ping_job.result, "timeout")) {
                ping_job.result = WIFEXITED(status) && WEXITSTATUS(status) == 0 ? "connected" :
                                  WIFEXITED(status) && WEXITSTATUS(status) == 1 ? "no-reply" : "failed";
            }
            ping_job.pid = 0;
        } else if (child == 0) {
            if (now >= ping_job.deadline && strcmp(ping_job.result, "timeout")) {
                kill(ping_job.pid, SIGKILL);
                ping_job.result = "timeout";
            }
            delay = delay_until(delay, now + 100, now);
        }
    }
    return delay;
}

void net_pollfds(struct pollfd *fds)
{
    fds[LISTENER].fd = session.listener;
    fds[LISTENER].events = POLLIN;
    fds[CONNECTION].fd = session.fd;
    fds[CONNECTION].events = POLLIN | (session.deadline || session.size ? POLLOUT : 0);
    fds[PROBE].fd = probe.fd;
    fds[PROBE].events = POLLOUT;
    fds[PING].fd = ping_job.fd;
    fds[PING].events = POLLIN;
}

static int socket_error(int fd)
{
    int error;
    socklen_t length = sizeof(error);
    return getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0 ? errno : error;
}

void net_process(const struct pollfd *fds)
{
    short events = fds[CONNECTION].revents;
    if (fds[PING].revents) read_ping();
    if (fds[PROBE].revents) {
        probe.result = connection_result(socket_error(probe.fd));
        close(probe.fd);
        probe.fd = -1;
    }
    if (events && session.deadline) {
        int error = socket_error(session.fd);
        session.deadline = 0;
        if (error) {
            session.notice = error == ECONNREFUSED ? "TCP 对端拒绝连接。" : "TCP 连接失败。";
            disconnect();
        }
    }
    if (session.fd >= 0 && (events & POLLIN)) receive_data();
    if (session.fd >= 0 && ((events & (POLLERR | POLLNVAL)) || ((events & POLLHUP) && !(events & POLLIN)))) {
        if (session.mode == UDP) {
            socket_error(session.fd);
            session.notice = "UDP 对端或网络报告错误。";
        } else {
            disconnect();
            session.notice = "TCP 连接已断开。";
        }
    }
    if (session.fd >= 0 && session.size && (events & POLLOUT)) write_data();
    if (fds[LISTENER].revents & POLLIN) {
        struct sockaddr_in peer;
        socklen_t length = sizeof(peer);
        int fd = accept4(session.listener, (struct sockaddr *)&peer, &length, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd >= 0) {
            if (session.fd >= 0) close(fd);
            else {
                session.fd = fd;
                session.peer = peer;
                session.notice = NULL;
            }
        }
    }
}

static int sysfs_number(const char *path)
{
    int value = -1;
    FILE *file = fopen(path, "r");
    if (file) {
        if (fscanf(file, "%d", &value) != 1) value = -1;
        fclose(file);
    }
    return value;
}

static void json_text(FILE *out, const char *text)
{
    const unsigned char *c = (const unsigned char *)text;
    fputc('"', out);
    for (; *c; c++) {
        if (*c == '\\' || *c == '"') fputc('\\', out);
        if (*c < 32) fprintf(out, "\\u%04x", (unsigned)*c);
        else fputc(*c, out);
    }
    fputc('"', out);
}

static void print_peer(FILE *out, const struct sockaddr_in *peer)
{
    char address[INET_ADDRSTRLEN];
    if (peer->sin_port) {
        inet_ntop(AF_INET, &peer->sin_addr, address, sizeof(address));
        fprintf(out, "\"%s:%u\"", address, (unsigned)ntohs(peer->sin_port));
    } else {
        fputs("\"\"", out);
    }
}

void net_status(FILE *out, unsigned long long since, unsigned limit)
{
    static const char *const modes[] = {"idle", "tcp-client", "tcp-server", "udp"};
    struct interface link;
    const char *state = session.deadline ? "connecting" : session.mode == UDP ? "ready" :
                        session.fd >= 0 ? "connected" : session.listener >= 0 ? "listening" : "idle";
    char address[INET_ADDRSTRLEN] = "";
    int carrier = simulated ? 1 : sysfs_number("/sys/class/net/eth1/carrier");
    int speed = carrier == 1 && !simulated ? sysfs_number("/sys/class/net/eth1/speed") : -1;
    unsigned long long start = since > latest ? latest : since, seq;
    interface_info(&link);
    if (link.addresses) inet_ntop(AF_INET, &link.address, address, sizeof(address));
    if (limit > LOG_CAPACITY) limit = LOG_CAPACITY;
    if (limit && latest - start > limit) start = latest - limit;
    fprintf(out, "{\"epoch\":\"%s\",\"demo\":%s,\"latest\":%llu,\"missed\":%s,"
            "\"link\":{\"present\":%s,\"up\":%s,\"carrier\":%s,\"speed\":%d,\"address\":\"%s\",\"prefix\":%u},"
            "\"session\":{\"mode\":\"%s\",\"state\":\"%s\",\"localPort\":%u,\"pending\":%zu,\"tx\":%llu,\"rx\":%llu,\"peer\":",
            epoch, simulated ? "true" : "false", latest, limit && since < start ? "true" : "false",
            link.present ? "true" : "false", link.up ? "true" : "false", carrier == 1 ? "true" : "false",
            speed, address, link.prefix, modes[session.mode], state, session.local_port,
            session.size - session.offset, tx_bytes, rx_bytes);
    print_peer(out, session.destination.sin_port ? &session.destination : &session.peer);
    fputs(",\"notice\":", out);
    json_text(out, session.notice ? session.notice : "");
    fprintf(out, "},\"probe\":\"%s\",\"ping\":{\"result\":\"%s\",\"output\":", probe.result, ping_job.result);
    json_text(out, ping_job.output);
    fprintf(out, "},\"profile\":{\"available\":%s,\"mode\":\"%s\",\"target\":\"%s\",\"result\":\"%s\","
                 "\"manualAddress\":\"%s\",\"manualPrefix\":%u},\"events\":[",
                 profile.available ? "true" : "false", profile.mode, profile.target ? profile.target : "",
                 profile.result, profile.manual_ip, profile.prefix);
    for (seq = start; limit && seq < latest; seq++) {
        const struct event *event = &events[seq % LOG_CAPACITY];
        size_t i;
        fprintf(out, "%s{\"ms\":%llu,\"direction\":\"%s\",\"size\":%zu,\"datagram\":%s,\"peer\":",
                seq == start ? "" : ",", event->ms, event->tx ? "TX" : "RX", event->original_size,
                event->datagram ? "true" : "false");
        print_peer(out, &event->peer);
        fputs(",\"hex\":\"", out);
        for (i = 0; i < event->size; i++) fprintf(out, "%02X", event->data[i]);
        fputs("\"}", out);
    }
    fputs("]}", out);
}

const char *net_action(const char *action, char *body)
{
    char *save = NULL;
    const char *words[4];
    unsigned count = 0;
    for (; count < 4; count++) {
        words[count] = strtok_r(count ? NULL : body, " ", &save);
        if (!words[count]) break;
    }
    if (count == 4 && strtok_r(NULL, " ", &save)) return "参数无效。";
    if (!strcmp(action, "configure") && count == 2) return configure(words[0], words[1]);
    if (!strcmp(action, "dhcp") && count == 1 && !strcmp(words[0], DEVICE)) return switch_profile("dhcp", NULL);
    if (profile.switching && (!strcmp(action, "start") || !strcmp(action, "ping") || !strcmp(action, "probe"))) return "eth1 正在切换地址，请稍候。";
    if (!strcmp(action, "ping") && count == 1) return start_ping(words[0]);
    if (!strcmp(action, "probe") && count == 2) return start_probe(words[0], words[1]);
    if (!strcmp(action, "start") && count == 4) return start_session(words[0], words[1], words[2], words[3]);
    if (!strcmp(action, "send") && count == 1) return send_data(words[0]);
    if (!strcmp(action, "stop") && count == 1 && !strcmp(words[0], DEVICE)) { stop_session(); return NULL; }
    return "参数无效。";
}

static void cleanup(void)
{
    stop_session();
    if (probe.fd >= 0) close(probe.fd);
    if (ping_job.fd >= 0) close(ping_job.fd);
    if (ping_job.pid) {
        kill(ping_job.pid, SIGKILL);
        while (waitpid(ping_job.pid, NULL, 0) < 0 && errno == EINTR) {}
    }
}

void net_init(int demo)
{
    simulated = demo;
    profile.available = !demo && access("/usr/bin/nmcli", X_OK) == 0 && access("deployment/eth1-network.sh", R_OK) == 0;
    snprintf(epoch, sizeof(epoch), "%llu-%ld", milliseconds(CLOCK_REALTIME), (long)getpid());
    atexit(cleanup);
}
