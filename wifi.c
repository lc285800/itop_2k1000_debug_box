#define _GNU_SOURCE
#include "wifi.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef WIFI_CONTROL_PATH
#define WIFI_CONTROL_PATH "/run/wpa_supplicant/wlan0"
#endif
#ifndef WIFI_PASSPHRASE_PATH
#define WIFI_PASSPHRASE_PATH "/usr/bin/wpa_passphrase"
#endif

#define MAX_APS 40
#define MAX_PROFILES 64
#define SSID_HEX_SIZE 65
#define CONTROL_BUFFER 8192

enum security { OPEN, PSK, UNSUPPORTED };
enum operation { IDLE, SCAN, CONNECT };

struct access_point {
    char ssid[SSID_HEX_SIZE];
    enum security security;
    int signal;
    int saved;
};

struct profile {
    char ssid[SSID_HEX_SIZE];
    int id;
    int enabled;
    int current;
};

struct connection {
    char ssid[SSID_HEX_SIZE];
    char address[INET_ADDRSTRLEN];
    int available;
    int connected;
    int id;
};

struct request {
    enum operation operation;
    enum security security;
    char ssid[SSID_HEX_SIZE];
    char password[65];
};

static struct {
    struct connection connection;
    struct access_point aps[MAX_APS];
    unsigned count;
    enum operation operation;
    const char *message;
    int failed;
} view;

static struct request queued;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static pthread_t worker;
static int stopping;
static int simulated;
static unsigned socket_sequence;
static int temporary_id = -1;

static void erase(void *memory, size_t length)
{
    volatile unsigned char *byte = memory;
    while (length--) *byte++ = 0;
}

static int pause_worker(unsigned ms)
{
    struct timespec due;
    int active;
    clock_gettime(CLOCK_REALTIME, &due);
    due.tv_sec += ms / 1000;
    due.tv_nsec += (ms % 1000) * 1000000L;
    if (due.tv_nsec >= 1000000000L) {
        due.tv_sec++;
        due.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&mutex);
    if (!stopping && queued.operation == IDLE) pthread_cond_timedwait(&wake, &mutex, &due);
    active = !stopping;
    pthread_mutex_unlock(&mutex);
    return active;
}

static int open_control(void)
{
    struct sockaddr_un local = {.sun_family = AF_UNIX};
    struct sockaddr_un peer = {.sun_family = AF_UNIX, .sun_path = WIFI_CONTROL_PATH};
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int length;
    if (fd < 0) return -1;
    length = snprintf(local.sun_path + 1, sizeof(local.sun_path) - 1, "2k1000-wifi-%ld-%u", (long)getpid(), ++socket_sequence);
    if (bind(fd, (struct sockaddr *)&local, offsetof(struct sockaddr_un, sun_path) + 1 + length) < 0 ||
        connect(fd, (struct sockaddr *)&peer, sizeof(peer)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int receive_reply(int fd, char *reply, size_t size, int timeout)
{
    struct pollfd input = {.fd = fd, .events = POLLIN};
    ssize_t received;
    if (poll(&input, 1, timeout) <= 0 || !(input.revents & POLLIN)) return 0;
    received = recv(fd, reply, size - 1, 0);
    if (received <= 0) return 0;
    reply[received] = '\0';
    return 1;
}

static int exchange(int fd, const char *command, char *reply, size_t size)
{
    size_t length = strlen(command);
    return send(fd, command, length, 0) == (ssize_t)length && receive_reply(fd, reply, size, 750);
}

static int control(const char *command, char *reply, size_t size)
{
    int fd = open_control();
    int ok;
    if (fd < 0) return 0;
    ok = exchange(fd, command, reply, size);
    close(fd);
    return ok;
}

static int command_ok(const char *command)
{
    char reply[64];
    return control(command, reply, sizeof(reply)) && !strcmp(reply, "OK\n");
}

static int profile_command(const char *action, int id)
{
    char command[64];
    snprintf(command, sizeof(command), "%s %d", action, id);
    return command_ok(command);
}

static int set_profile(int id, const char *field, const char *value)
{
    char command[160];
    int ok;
    snprintf(command, sizeof(command), "SET_NETWORK %d %s %s", id, field, value);
    ok = command_ok(command);
    erase(command, sizeof(command));
    return ok;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int decode_hex(const char *text, char *bytes, size_t capacity)
{
    size_t i, length = strlen(text);
    if (length % 2 || length / 2 >= capacity) return -1;
    for (i = 0; i < length; i += 2) {
        int high = hex_value(text[i]), low = hex_value(text[i + 1]);
        if (high < 0 || low < 0) return -1;
        bytes[i / 2] = (high << 4) | low;
    }
    bytes[length / 2] = '\0';
    return length / 2;
}

static void ssid_to_hex(const char *text, char *hex)
{
    const char digits[] = "0123456789abcdef";
    size_t length = 0;
    while (*text && length < 32) {
        unsigned char c = *text++;
        if (c == '\\' && *text) {
            c = *text++;
            if (c == 'x' && text[0] && text[1] && hex_value(text[0]) >= 0 && hex_value(text[1]) >= 0) {
                c = (hex_value(text[0]) << 4) | hex_value(text[1]);
                text += 2;
            } else if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
            else if (c == 'e') c = 27;
        }
        hex[length * 2] = digits[c >> 4];
        hex[length * 2 + 1] = digits[c & 15];
        length++;
    }
    hex[length * 2] = '\0';
}

static struct connection read_connection(void)
{
    struct connection connection = {.id = -1};
    char reply[2048], *line, *save = NULL;
    struct in_addr address;
    if (simulated) {
        pthread_mutex_lock(&mutex);
        connection = view.connection;
        pthread_mutex_unlock(&mutex);
        return connection;
    }
    if (!control("STATUS", reply, sizeof(reply)) || !strncmp(reply, "FAIL", 4)) return connection;
    connection.available = 1;
    for (line = strtok_r(reply, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (!strncmp(line, "ssid=", 5)) ssid_to_hex(line + 5, connection.ssid);
        else if (!strcmp(line, "wpa_state=COMPLETED")) connection.connected = 1;
        else if (!strncmp(line, "id=", 3)) connection.id = atoi(line + 3);
        else if (!strncmp(line, "ip_address=", 11) && inet_pton(AF_INET, line + 11, &address) == 1) {
            inet_ntop(AF_INET, &address, connection.address, sizeof(connection.address));
        }
    }
    if (!connection.connected) connection.address[0] = '\0';
    return connection;
}

static unsigned read_profiles(struct profile *profiles)
{
    char reply[CONTROL_BUFFER], *line, *save = NULL;
    unsigned count = 0;
    if (!control("LIST_NETWORKS", reply, sizeof(reply)) || !strtok_r(reply, "\n", &save)) return 0;
    while (count < MAX_PROFILES && (line = strtok_r(NULL, "\n", &save))) {
        char *id = strsep(&line, "\t"), *ssid = strsep(&line, "\t");
        if (!ssid || !strsep(&line, "\t") || !line || strspn(id, "0123456789") != strlen(id)) continue;
        profiles[count].id = atoi(id);
        profiles[count].enabled = strstr(line, "[DISABLED]") == NULL;
        profiles[count].current = strstr(line, "[CURRENT]") != NULL;
        ssid_to_hex(ssid, profiles[count].ssid);
        count++;
    }
    return count;
}

static enum security security_for(const char *flags)
{
    if (strstr(flags, "-PSK") || strstr(flags, "FT/PSK")) return PSK;
    if (strstr(flags, "WPA") || strstr(flags, "RSN") || strstr(flags, "WEP") || strstr(flags, "OWE") || strstr(flags, "SAE")) return UNSUPPORTED;
    return OPEN;
}

static const char *refresh_scan(struct access_point *aps, unsigned *count)
{
    char reply[CONTROL_BUFFER], *line, *save = NULL;
    struct profile profiles[MAX_PROFILES];
    unsigned profile_count, i;
    int monitor;

    *count = 0;
    if (simulated) {
        aps[0] = (struct access_point){.ssid = "4c61622d57694669", .security = PSK, .signal = -42};
        aps[1] = (struct access_point){.ssid = "4c61622d4775657374", .security = OPEN, .signal = -60};
        *count = 2;
        return NULL;
    }
    monitor = open_control();
    if (monitor < 0) return "无法访问 wlan0 的 Wi-Fi 管理接口。";
    if (!exchange(monitor, "ATTACH", reply, sizeof(reply)) || strcmp(reply, "OK\n")) {
        close(monitor);
        return "无法监听热点搜索结果。";
    }
    if (!control("SCAN", reply, sizeof(reply)) || (strcmp(reply, "OK\n") && strcmp(reply, "FAIL-BUSY\n"))) {
        exchange(monitor, "DETACH", reply, sizeof(reply));
        close(monitor);
        return "Wi-Fi 模块未接受搜索请求，请稍后重试。";
    }
    for (i = 0; i < 12 && pause_worker(0); i++) {
        if (receive_reply(monitor, reply, sizeof(reply), 500) && strstr(reply, "CTRL-EVENT-SCAN-RESULTS")) break;
    }
    exchange(monitor, "DETACH", reply, sizeof(reply));
    close(monitor);
    if (i == 12) return "热点搜索超时，请稍后重试。";
    if (!control("SCAN_RESULTS", reply, sizeof(reply)) || !strtok_r(reply, "\n", &save))
        return "无法读取热点列表。";

    profile_count = read_profiles(profiles);
    while ((line = strtok_r(NULL, "\n", &save))) {
        struct access_point ap;
        const char *level, *flags;
        if (!strsep(&line, "\t") || !strsep(&line, "\t")) continue;
        level = strsep(&line, "\t");
        flags = strsep(&line, "\t");
        if (!level || !flags || !line || !*line) continue;
        ssid_to_hex(line, ap.ssid);
        ap.security = security_for(flags);
        ap.signal = atoi(level);
        ap.saved = 0;
        for (i = 0; i < profile_count; i++) if (!strcmp(profiles[i].ssid, ap.ssid)) ap.saved = 1;
        for (i = 0; i < *count; i++) {
            if (!strcmp(aps[i].ssid, ap.ssid) && aps[i].security == ap.security) break;
        }
        if (i < *count) {
            if (ap.signal > aps[i].signal) aps[i] = ap;
        } else if (*count < MAX_APS) {
            aps[(*count)++] = ap;
        }
    }
    return NULL;
}

static int derive_key(const char *ssid_hex, const char *pass, char *key)
{
    char ssid[33], input[66], output[768], *start;
    int length, in[2], out[2], status;
    pid_t child;
    size_t used = 0;
    ssize_t count;
    int ok = 0;

    if (strlen(pass) == 64) {
        if (strspn(pass, "0123456789abcdefABCDEF") != 64) return 0;
        memcpy(key, pass, 65);
        return 1;
    }
    length = decode_hex(ssid_hex, ssid, sizeof(ssid));
    if (length <= 0 || strlen(ssid) != (size_t)length || pipe2(in, O_CLOEXEC) < 0) return 0;
    if (pipe2(out, O_CLOEXEC) < 0) { close(in[0]); close(in[1]); return 0; }
    child = fork();
    if (!child) {
        char *const args[] = {WIFI_PASSPHRASE_PATH, ssid, NULL};
        close(in[1]); close(out[0]);
        if (dup2(in[0], STDIN_FILENO) < 0 || dup2(out[1], STDOUT_FILENO) < 0 || dup2(out[1], STDERR_FILENO) < 0) _exit(127);
        close(in[0]); close(out[1]);
        execv(args[0], args);
        _exit(127);
    }
    close(in[0]); close(out[1]);
    if (child < 0) { close(in[1]); close(out[0]); return 0; }
    length = snprintf(input, sizeof(input), "%s\n", pass);
    count = write(in[1], input, length);
    erase(input, sizeof(input));
    close(in[1]);
    if (count != length) kill(child, SIGKILL);
    while (used + 1 < sizeof(output) && (count = read(out[0], output + used, sizeof(output) - used - 1)) > 0) used += count;
    output[used] = '\0';
    close(out[0]);
    do { count = waitpid(child, &status, 0); } while (count < 0 && errno == EINTR);
    start = strstr(output, "\n\tpsk=");
    if (count > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 && start &&
        strspn(start + 6, "0123456789abcdef") == 64) {
        memcpy(key, start + 6, 64);
        key[64] = '\0';
        ok = 1;
    }
    erase(output, sizeof(output));
    return ok;
}

static void publish_connection(struct connection connection)
{
    pthread_mutex_lock(&mutex);
    view.connection = connection;
    pthread_mutex_unlock(&mutex);
}

static const char *connect_network(const struct request *job, int *failed)
{
    struct profile profiles[MAX_PROFILES];
    struct connection previous = read_connection(), current = previous;
    char reply[64], key[65];
    int id = -1, created = 0, selected = 0, restored = 1;
    unsigned count, i;
    *failed = 1;
    if (simulated) {
        if (job->security == PSK && strcmp(job->password, "demo12345")) return "演示密码为 demo12345。";
        current = previous;
        current.connected = 1;
        memcpy(current.ssid, job->ssid, sizeof(current.ssid));
        strcpy(current.address, "192.168.50.23");
        publish_connection(current);
        *failed = 0;
        return "演示连接成功。";
    }
    if (!previous.available) return "无法访问 wlan0 的 Wi-Fi 管理接口。";
    count = read_profiles(profiles);
    if (!job->password[0]) {
        for (i = 0; i < count; i++) {
            if (!strcmp(profiles[i].ssid, job->ssid)) {
                id = profiles[i].id;
                if (profiles[i].current) break;
            }
        }
        if (id == previous.id && id >= 0 && previous.connected) {
            *failed = 0;
            return previous.address[0] ? "当前已经连接到这个热点。" : "已连接热点，正在等 IPv4 地址。";
        }
        if (job->security == PSK && id < 0) return "这个热点需要密码。";
    }
    if (id < 0) {
        if (!control("ADD_NETWORK", reply, sizeof(reply)) || reply[0] < '0' || reply[0] > '9') return "无法建立热点配置。";
        id = atoi(reply);
        created = 1;
        if (!set_profile(id, "ssid", job->ssid) || !set_profile(id, "key_mgmt", job->security == PSK ? "WPA-PSK" : "NONE")) goto rollback;
        if (job->security == PSK) {
            int configured = derive_key(job->ssid, job->password, key) && set_profile(id, "psk", key);
            erase(key, sizeof(key));
            if (!configured) goto rollback;
        }
    }
    selected = 1;
    if (!profile_command("SELECT_NETWORK", id)) goto rollback;
    for (i = 0; i < 30 && pause_worker(600); i++) {
        current = read_connection();
        publish_connection(current);
        if (current.connected && current.id == id && current.address[0]) break;
    }
    if (pause_worker(0) && current.connected && current.id == id) {
        if (temporary_id >= 0 && temporary_id != id) profile_command("REMOVE_NETWORK", temporary_id);
        if (created || temporary_id != id) temporary_id = created ? id : -1;
        *failed = 0;
        return current.address[0] ? "热点已连接，已取得 IPv4 地址。" : "热点已连接，尚未取得 IPv4 地址。";
    }

rollback:
    if (created) restored = profile_command("REMOVE_NETWORK", id);
    if (selected) {
        if (previous.id >= 0 && !profile_command("SELECT_NETWORK", previous.id)) restored = 0;
        for (i = 0; i < count; i++) {
            if (profiles[i].id == previous.id) continue;
            if (!profile_command(profiles[i].enabled ? "ENABLE_NETWORK" : "DISABLE_NETWORK", profiles[i].id)) restored = 0;
        }
        return restored ? "未能连接热点，已尝试恢复原连接。请核对密码或信号。" : "未能连接热点，原连接恢复也未完成。";
    }
    return "无法设置热点参数。";
}

static void *work(void *unused)
{
    (void)unused;
    while (pause_worker(0)) {
        struct request job;
        struct access_point access_points[MAX_APS];
        unsigned count = 0;
        const char *message = NULL;
        int failed = 0;
        pthread_mutex_lock(&mutex);
        job = queued;
        erase(&queued, sizeof(queued));
        pthread_mutex_unlock(&mutex);

        if (job.operation == SCAN) {
            message = refresh_scan(access_points, &count);
            failed = message != NULL;
            if (!failed) message = "搜索完成。";
        } else if (job.operation == CONNECT) {
            message = connect_network(&job, &failed);
        }
        publish_connection(read_connection());
        pthread_mutex_lock(&mutex);
        if (job.operation != IDLE) {
            if (job.operation == SCAN && !failed) {
                memcpy(view.aps, access_points, count * sizeof(access_points[0]));
                view.count = count;
            }
            view.message = message;
            view.failed = failed;
            view.operation = IDLE;
        }
        pthread_mutex_unlock(&mutex);
        erase(&job, sizeof(job));
        if (!pause_worker(1500)) break;
    }
    return NULL;
}

static void shutdown_wifi(void)
{
    pthread_mutex_lock(&mutex);
    stopping = 1;
    erase(&queued, sizeof(queued));
    pthread_cond_signal(&wake);
    pthread_mutex_unlock(&mutex);
    pthread_join(worker, NULL);
}

int wifi_init(int demo)
{
    simulated = demo;
    if (simulated) view.connection.available = 1;
    if (pthread_create(&worker, NULL, work, NULL) != 0) return -1;
    atexit(shutdown_wifi);
    return 0;
}

void wifi_status(FILE *out)
{
    static const char *const operations[] = {"idle", "scan", "connect"};
    static const char *const security[] = {"open", "psk", "unsupported"};
    struct connection connection;
    struct access_point aps[MAX_APS];
    enum operation operation;
    const char *message;
    int failed;
    unsigned count, i;
    pthread_mutex_lock(&mutex);
    connection = view.connection;
    operation = view.operation;
    message = view.message;
    failed = view.failed;
    count = view.count;
    memcpy(aps, view.aps, count * sizeof(aps[0]));
    pthread_mutex_unlock(&mutex);
    fprintf(out, "{\"demo\":%s,\"available\":%s,\"connected\":%s,\"ssid\":\"%s\",\"address\":\"%s\","
            "\"operation\":\"%s\",\"message\":\"%s\",\"failed\":%s,\"aps\":[",
            simulated ? "true" : "false", connection.available ? "true" : "false", connection.connected ? "true" : "false",
            connection.ssid, connection.address, operations[operation], message ? message : "", failed ? "true" : "false");
    for (i = 0; i < count; i++) {
        fprintf(out, "%s{\"ssid\":\"%s\",\"security\":\"%s\",\"signal\":%d,\"saved\":%s}",
                i ? "," : "", aps[i].ssid, security[aps[i].security], aps[i].signal, aps[i].saved ? "true" : "false");
    }
    fputs("]}", out);
}

const char *wifi_action(const char *action, char *body)
{
    struct request job = {.operation = IDLE};
    const char *error = NULL;
    if (!strcmp(action, "scan") && !strcmp(body, "wlan0")) {
        job.operation = SCAN;
    } else if (!strcmp(action, "connect")) {
        char *save = NULL, *ssid = strtok_r(body, " ", &save), *security = strtok_r(NULL, " ", &save);
        char *secret = strtok_r(NULL, " ", &save);
        char decoded[33];
        int length = 0;
        if (!ssid || decode_hex(ssid, decoded, sizeof(decoded)) <= 0 || !security ||
            (strcmp(security, "open") && strcmp(security, "psk")) || !secret || strtok_r(NULL, " ", &save)) {
            error = "热点参数无效。";
        } else {
            job.security = !strcmp(security, "psk") ? PSK : OPEN;
            if (strcmp(secret, "-")) length = decode_hex(secret, job.password, sizeof(job.password));
            if (length < 0 || (size_t)length != strlen(job.password) || strcspn(job.password, "\r\n") != (size_t)length ||
                (job.security == OPEN && length) || (job.security == PSK && length > 0 && length < 8)) {
                error = "Wi-Fi 密码格式无效。";
            } else {
                job.operation = CONNECT;
                strcpy(job.ssid, ssid);
            }
        }
        if (secret) erase(secret, strlen(secret));
    } else {
        error = "参数无效。";
    }

    pthread_mutex_lock(&mutex);
    if (!error) {
        if (view.operation != IDLE) error = "已有 Wi-Fi 操作正在运行。";
        else if (!view.connection.available) error = "wlan0 当前不可用。";
        else {
            queued = job;
            view.operation = job.operation;
            view.message = NULL;
            view.failed = 0;
            pthread_cond_signal(&wake);
        }
    }
    pthread_mutex_unlock(&mutex);
    erase(&job, sizeof(job));
    return error;
}
