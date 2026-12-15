#define _GNU_SOURCE
#include "can.h"
#include "serial.h"
#include "net.h"
#include "wifi.h"
#include "box_status.h"

#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_REQUEST 4096
#define MAX_BODY 1100

static char host_header[32];
static char localhost_header[32];
static volatile sig_atomic_t stopping;

static void request_shutdown(int signal_number)
{
    (void)signal_number;
    stopping = 1;
}

static void headers(FILE *out, int code, const char *reason, const char *type)
{
    fprintf(out, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nConnection: close\r\n"
            "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
            "Content-Security-Policy: default-src 'self'; frame-ancestors 'none'\r\n\r\n",
            code, reason, type);
}

static void error(FILE *out, int code, const char *reason, const char *message)
{
    headers(out, code, reason, "application/json; charset=utf-8");
    fprintf(out, "{\"error\":\"%s\"}", message);
}

static void static_file(FILE *out, const char *path, const char *type)
{
    char buffer[4096];
    size_t length;
    FILE *file = fopen(path, "rb");
    if (!file) {
        error(out, 500, "Internal Server Error", "找不到界面文件。请从项目目录启动服务。");
        return;
    }
    headers(out, 200, "OK", type);
    while ((length = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        if (fwrite(buffer, 1, length, out) != length) break;
    }
    fclose(file);
}

static int request(int fd, char *buffer, char **path, char **body, int *post)
{
    size_t used = 0, i;
    unsigned long body_size = 0;
    ssize_t got;
    char *end, *line, *save, *method, *version;
    int host_ok = 0, write_ok = 0, length_seen = 0;

    do {
        got = recv(fd, buffer + used, MAX_REQUEST - used, 0);
        if (got <= 0) return 0;
        used += got;
        buffer[used] = '\0';
        end = strstr(buffer, "\r\n\r\n");
    } while (!end && used < MAX_REQUEST);
    if (!end) return 400;
    *end = '\0';
    *body = end + 4;
    line = strtok_r(buffer, "\r\n", &save);
    if (!line) return 400;
    method = strsep(&line, " ");
    *path = strsep(&line, " ");
    version = line;
    if (!*path || !version || (strcmp(version, "HTTP/1.1") && strcmp(version, "HTTP/1.0"))) return 400;
    *post = !strcmp(method, "POST");
    if (!*post && strcmp(method, "GET")) return 405;
    while ((line = strtok_r(NULL, "\r\n", &save))) {
        char *value = strchr(line, ':');
        if (!value) return 400;
        *value++ = '\0';
        value += strspn(value, " \t");
        if (!strcasecmp(line, "Host")) {
            if (host_ok || (strcmp(value, host_header) && strcmp(value, localhost_header))) return 403;
            host_ok = 1;
        } else if (!strcasecmp(line, "Content-Length")) {
            if (length_seen++ || !*value || strspn(value, "0123456789") != strlen(value)) return 400;
            body_size = strtoul(value, NULL, 10);
            if (body_size > MAX_BODY) return 400;
        } else if (!strcasecmp(line, "X-Debug-Box")) {
            write_ok = !strcmp(value, "1");
        } else if (!strcasecmp(line, "Transfer-Encoding")) {
            return 400;
        }
    }
    if (!host_ok || (*post && !write_ok)) return 403;
    if (*post && !body_size) return 400;
    if (body_size) {
        size_t body_offset = (size_t)(*body - buffer);
        if (body_offset + body_size > MAX_REQUEST) return 400;
        while (used < body_offset + body_size) {
            got = recv(fd, buffer + used, body_offset + body_size - used, 0);
            if (got <= 0) return 400;
            used += got;
        }
        for (i = 0; i < body_size; i++) if ((*body)[i] < ' ' || (*body)[i] > '~') return 400;
    }
    (*body)[body_size] = '\0';
    return 200;
}

static void serve(int fd)
{
    struct timeval timeout = {2, 0};
    char buffer[MAX_REQUEST + 1];
    char *path = NULL, *body = NULL;
    int post = 0, result;
    FILE *out;
    const char *message;
    static const char can_status_path[] = "/api/can/status?since=";
    static const char serial_status_path[] = "/api/serial/status?since=";
    static const char net_status_path[] = "/api/net/status?since=";

    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    result = request(fd, buffer, &path, &body, &post);
    if (!result || !(out = fdopen(fd, "w"))) {
        close(fd);
        return;
    }
    if (result == 403) {
        error(out, 403, "Forbidden", "请使用配置的访问地址和网页界面。");
    } else if (result == 405) {
        error(out, 405, "Method Not Allowed", "不支持该请求方式。");
    } else if (result != 200) {
        error(out, 400, "Bad Request", "请求格式无效。");
    } else if (post) {
        if (!strcmp(path, "/api/can/up") || !strcmp(path, "/api/can/down") || !strcmp(path, "/api/can/send") ||
                   !strcmp(path, "/api/can/clear") ||
            !strcmp(path, "/api/can/periodic-start") || !strcmp(path, "/api/can/periodic-stop")) {
            message = can_action(path + strlen("/api/can/"), body);
        } else if (!strcmp(path, "/api/serial/open") || !strcmp(path, "/api/serial/close") ||
                   !strcmp(path, "/api/serial/send") ||
                   !strcmp(path, "/api/serial/clear") || !strcmp(path, "/api/serial/rx-idle") ||
                   !strcmp(path, "/api/serial/periodic-start") || !strcmp(path, "/api/serial/periodic-stop")) {
            message = serial_action(path + strlen("/api/serial/"), body);
        } else if (!strcmp(path, "/api/net/configure") || !strcmp(path, "/api/net/dhcp") || !strcmp(path, "/api/net/ping") ||
                   !strcmp(path, "/api/net/start") || !strcmp(path, "/api/net/stop") || !strcmp(path, "/api/net/send") ||
                   !strcmp(path, "/api/net/clear")) {
            message = net_action(path + strlen("/api/net/"), body);
        } else if (!strcmp(path, "/api/box/test")) {
            message = box_status_test(body);
        } else if (!strcmp(path, "/api/wifi/scan") || !strcmp(path, "/api/wifi/connect")) {
            message = wifi_action(path + strlen("/api/wifi/"), body);
        } else {
            error(out, 404, "Not Found", "接口不存在。");
            fclose(out);
            return;
        }
        if (message) error(out, 400, "Bad Request", message);
        else {
            headers(out, 200, "OK", "application/json; charset=utf-8");
            fputs("{\"ok\":true}", out);
        }
    } else if (!strncmp(path, can_status_path, sizeof(can_status_path) - 1) ||
               !strncmp(path, serial_status_path, sizeof(serial_status_path) - 1) ||
               !strncmp(path, net_status_path, sizeof(net_status_path) - 1)) {
        int is_serial = !strncmp(path, serial_status_path, sizeof(serial_status_path) - 1);
        int is_net = !strncmp(path, net_status_path, sizeof(net_status_path) - 1);
        size_t prefix_size = is_serial ? sizeof(serial_status_path) : is_net ? sizeof(net_status_path) : sizeof(can_status_path);
        const char *cursor = path + prefix_size - 1;
        char *end;
        unsigned long long since = strtoull(cursor, &end, 10);
        unsigned long limit = 0;
        int forward = !is_serial && !is_net && !strncmp(end, "&batch=", 7);
        if (forward) limit = strtoul(end + 7, NULL, 10);
        if (strncmp(end, "&limit=", 7) == 0) limit = strtoul(end + 7, NULL, 10);
        headers(out, 200, "OK", "application/json; charset=utf-8");
        if (limit > 512) limit = 512;
        if (is_serial) serial_status(out, since, limit);
        else if (is_net) net_status(out, since, limit);
        else can_status(out, since, limit, forward);
    } else if (!strcmp(path, "/api/box/status")) {
        headers(out, 200, "OK", "application/json; charset=utf-8");
        box_status_read(out);
    } else if (!strcmp(path, "/api/wifi/status")) {
        headers(out, 200, "OK", "application/json; charset=utf-8");
        wifi_status(out);
    } else if (!post && !strcmp(path, "/")) {
        static_file(out, "web/index.html", "text/html; charset=utf-8");
    } else if (!post && !strcmp(path, "/style.css")) {
        static_file(out, "web/style.css", "text/css; charset=utf-8");
    } else if (!post && !strcmp(path, "/app.js")) {
        static_file(out, "web/app.js", "text/javascript; charset=utf-8");
    } else if (!strcmp(path, "/serial")) {
        static_file(out, "web/serial.html", "text/html; charset=utf-8");
    } else if (!strcmp(path, "/serial.js")) {
        static_file(out, "web/serial.js", "text/javascript; charset=utf-8");
    } else if (!strcmp(path, "/wifi")) {
        static_file(out, "web/wifi.html", "text/html; charset=utf-8");
    } else if (!strcmp(path, "/wifi.js")) {
        static_file(out, "web/wifi.js", "text/javascript; charset=utf-8");
    } else if (!strcmp(path, "/network")) {
        static_file(out, "web/network.html", "text/html; charset=utf-8");
    } else if (!strcmp(path, "/network.js")) {
        static_file(out, "web/network.js", "text/javascript; charset=utf-8");
    } else if (!strcmp(path, "/box")) {
        static_file(out, "web/box.html", "text/html; charset=utf-8");
    } else if (!strcmp(path, "/box.js")) {
        static_file(out, "web/box.js", "text/javascript; charset=utf-8");
    } else {
        error(out, 404, "Not Found", "页面或接口不存在。");
    }
    fclose(out);
}

int main(int argc, char **argv)
{
    struct sockaddr_in address = {.sin_family = AF_INET};
    struct pollfd fds[1 + CAN_CHANNEL_COUNT + NET_POLL_COUNT] = {{.events = POLLIN}};
    struct pollfd *net_fds = fds + 1 + CAN_CHANNEL_COUNT;
    struct sigaction shutdown_action = {.sa_handler = request_shutdown};
    const char *bind_ip = "127.0.0.1";
    unsigned long port = 8080;
    int fd, client, i, demo = 0, reuse = 1;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--demo")) demo = 1;
        else if (!strcmp(argv[i], "--bind") && i + 1 < argc) bind_ip = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            char *end;
            port = strtoul(argv[++i], &end, 10);
            if (*end || !port || port > 65535) break;
        } else break;
    }
    if (i < argc || inet_pton(AF_INET, bind_ip, &address.sin_addr) != 1 || !address.sin_addr.s_addr || port == 80) {
        fprintf(stderr, "Usage: %s [--demo] [--bind IPv4] [--port PORT]\n", argv[0]);
        return 2;
    }
    address.sin_port = htons(port);
    snprintf(host_header, sizeof(host_header), "%s:%lu", bind_ip, port);
    snprintf(localhost_header, sizeof(localhost_header), "%s:%lu",
             !strcmp(bind_ip, "127.0.0.1") ? "localhost" : bind_ip, port);
    if (access("web/index.html", R_OK) != 0) {
        fputs("Start the server from the project directory (missing web/index.html).\n", stderr);
        return 2;
    }
    fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); return 1; }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) || listen(fd, 8)) {
        perror("bind/listen");
        close(fd);
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    sigemptyset(&shutdown_action.sa_mask);
    sigaction(SIGINT, &shutdown_action, NULL);
    sigaction(SIGTERM, &shutdown_action, NULL);
    can_init(demo);
    net_init(demo);
    if (wifi_init(demo) != 0) {
        fputs("Cannot start the Wi-Fi worker.\n", stderr);
        close(fd);
        return 1;
    }
    if (box_status_init(demo) != 0) {
        fputs("Cannot start the hardware-test worker.\n", stderr);
        close(fd);
        return 1;
    }
    if (serial_init(demo) != 0) {
        fputs("Cannot start the serial worker.\n", stderr);
        close(fd);
        return 1;
    }
    fprintf(stderr, "Peripheral debug box: http://%s/ (%s)\n", host_header, demo ? "demo" : "board");
    fds[0].fd = fd;
    while (!stopping) {
        int timeout = can_periodic_timeout();
        int net_wait = net_timeout();
        if (net_wait >= 0 && (timeout < 0 || net_wait < timeout)) timeout = net_wait;
        if (timeout < 0 || timeout > 1000) timeout = 1000;
        can_pollfds(fds + 1);
        net_pollfds(net_fds);
        if (poll(fds, sizeof(fds) / sizeof(fds[0]), timeout) < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        can_receive(fds + 1);
        net_process(net_fds);
        if (fds[0].revents & POLLIN) {
            client = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
            if (client >= 0) serve(client);
        }
    }
    close(fd);
    return stopping ? 0 : 1;
}
