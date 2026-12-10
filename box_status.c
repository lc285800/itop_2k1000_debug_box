#define _GNU_SOURCE
#include "box_status.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/rtc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

#define GPIO "/sys/class/gpio/"
#define LED GPIO "gpio0/"
#define LED_I2C_OWNER "/sys/bus/platform/drivers/i2c-gpio/soc:i2c@2"
#define PWM "/sys/devices/platform/soc/1fe02030.pwm/pwm/pwmchip3/"
#define BEEP PWM "pwm0/"
#define MUX_REGISTER 0x1fe10420U
#define PWM3_SELECT (1U << 15)

enum test_device { TEST_NONE, TEST_LED, TEST_BUZZER };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t requested = PTHREAD_COND_INITIALIZER;
static pthread_t worker;
static enum test_device test;
static int shutdown_requested;
static int simulated;
static int supported;
static const char *result = "";
static int successful;

static int read_text(const char *path, char *text, size_t capacity)
{
    FILE *file = fopen(path, "r");
    int ok;
    if (!file) return 0;
    ok = fgets(text, capacity, file) != NULL;
    fclose(file);
    if (ok) text[strcspn(text, "\r\n")] = '\0';
    return ok;
}

static int write_text(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    ssize_t written;
    size_t size = strlen(text);
    if (fd < 0) return 0;
    do { written = write(fd, text, size); } while (written < 0 && errno == EINTR);
    close(fd);
    return written == (ssize_t)size;
}

static void pulse_delay(long duration_ms)
{
    struct timespec remaining = { .tv_nsec = duration_ms * 1000000 };
    while (nanosleep(&remaining, &remaining) < 0 && errno == EINTR) {}
}

static int led_test(void)
{
    char direction[16], value[8];
    const char *previous;
    int ok = 0;
    if (!write_text(GPIO "export", "0")) return 0;
    if (read_text(LED "direction", direction, sizeof(direction)) &&
        read_text(LED "value", value, sizeof(value))) {
        previous = !strcmp(direction, "in") ? "in" : !strcmp(value, "1") ? "high" : "low";
        if (write_text(LED "direction", "high")) {
            pulse_delay(500);
            ok = write_text(LED "direction", previous);
        }
    }
    return write_text(GPIO "unexport", "0") && ok;
}

static int buzzer_test(void)
{
    long page_size = sysconf(_SC_PAGESIZE);
    off_t base;
    int fd, ok = 0;
    void *page;
    volatile uint32_t *mux;
    uint32_t previous;

    if (page_size <= 0 || !write_text(GPIO "export", "23")) return 0;
    if (!write_text(PWM "export", "0")) goto release_pin;
    fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) goto release_pwm;
    base = MUX_REGISTER / page_size * page_size;
    page = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
    close(fd);
    if (page == MAP_FAILED) goto release_pwm;
    mux = (volatile uint32_t *)((char *)page + MUX_REGISTER - base);
    if (write_text(BEEP "enable", "0") &&
        (write_text(BEEP "period", "250000") ||
         (write_text(BEEP "duty_cycle", "0") && write_text(BEEP "period", "250000"))) &&
        write_text(BEEP "duty_cycle", "125000")) {
        previous = *mux & PWM3_SELECT;
        *mux |= PWM3_SELECT;
        if (write_text(BEEP "enable", "1")) {
            pulse_delay(300);
            ok = write_text(BEEP "enable", "0");
        }
        *mux = (*mux & ~PWM3_SELECT) | previous;
    }
    munmap(page, page_size);
release_pwm:
    if (!write_text(PWM "unexport", "0")) ok = 0;
release_pin:
    return write_text(GPIO "unexport", "23") && ok;
}

static void *run_tests(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&lock);
    while (!shutdown_requested) {
        int ok = 0, fd = -1;
        enum test_device device;
        while (!shutdown_requested && !test) pthread_cond_wait(&requested, &lock);
        if (shutdown_requested) break;
        device = test;
        pthread_mutex_unlock(&lock);

        if (simulated) {
            pulse_delay(device == TEST_LED ? 500 : 300);
            ok = 1;
        } else {
            fd = open("/run/lock/2k1000-box-status.lock", O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0) ok = device == TEST_LED ? led_test() : buzzer_test();
            if (fd >= 0) close(fd);
        }

        pthread_mutex_lock(&lock);
        successful = ok;
        result = ok ? device == TEST_LED ? "LED3 短测结束，已恢复输出。" : "蜂鸣器短测结束，已关闭输出。" :
                      "短测未完成，请检查设备占用和驱动。";
        test = TEST_NONE;
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

static void stop_worker(void)
{
    pthread_mutex_lock(&lock);
    shutdown_requested = 1;
    pthread_cond_signal(&requested);
    pthread_mutex_unlock(&lock);
    pthread_join(worker, NULL);
}

int box_status_init(int demo)
{
    char model[96];
    simulated = demo;
    supported = read_text("/proc/device-tree/model", model, sizeof(model)) && !strcmp(model, "loongson,LS2k1000-EVP");
    if (pthread_create(&worker, NULL, run_tests, NULL)) return -1;
    atexit(stop_worker);
    return 0;
}

static int led_i2c_owned(void)
{
    return !simulated && supported && access(LED_I2C_OWNER, F_OK) == 0;
}

static int available(enum test_device device)
{
    if (simulated) return 1;
    if (!supported || access(GPIO "export", W_OK) < 0) return 0;
    if (device == TEST_LED) return !led_i2c_owned();
    return access(PWM "export", W_OK) == 0 && access("/dev/mem", R_OK | W_OK) == 0;
}

const char *box_status_test(const char *device)
{
    enum test_device selected;
    const char *error = NULL;
    if (!strcmp(device, "led")) selected = TEST_LED;
    else if (!strcmp(device, "buzzer")) selected = TEST_BUZZER;
    else return "未知硬件测试。";
    if (selected == TEST_LED && led_i2c_owned()) return "LED3 的 GPIO0 被板载 I²C 占用。";
    if (!available(selected)) return "这块板的硬件接口不可用。";
    pthread_mutex_lock(&lock);
    if (test) error = "请等待当前短测结束。";
    else {
        result = "";
        test = selected;
        pthread_cond_signal(&requested);
    }
    pthread_mutex_unlock(&lock);
    return error;
}

static int cpu_temperature(long *temperature)
{
    glob_t matches;
    size_t i;
    int found = 0;
    if (glob("/sys/class/hwmon/hwmon*/name", 0, NULL, &matches)) return 0;
    for (i = 0; i < matches.gl_pathc && !found; i++) {
        const char *path = matches.gl_pathv[i];
        char text[48], input[256], *end;
        long reading;
        if (!read_text(path, text, sizeof(text)) || strcmp(text, "cpu-hwmon")) continue;
        snprintf(input, sizeof(input), "%.*s/temp1_input", (int)(strlen(path) - 5), path);
        if (!read_text(input, text, sizeof(text))) continue;
        errno = 0;
        reading = strtol(text, &end, 10);
        if (end != text && !*end && !errno) { *temperature = reading; found = 1; }
    }
    globfree(&matches);
    return found;
}

static void print_fan(FILE *out)
{
    glob_t chips;
    char path[256], enabled[8], value[24];
    unsigned long period = 0, low_time = 0;

    if (!supported || glob("/sys/devices/platform/soc/1fe02020.pwm/pwm/pwmchip*/pwm0", 0, NULL, &chips)) {
        fputs("null", out);
        return;
    }
    if (chips.gl_pathc != 1) {
        fputs("null", out);
        globfree(&chips);
        return;
    }
    snprintf(path, sizeof(path), "%s/enable", chips.gl_pathv[0]);
    if (!read_text(path, enabled, sizeof(enabled)) ||
        (strcmp(enabled, "0") && strcmp(enabled, "1"))) {
        fputs("null", out);
    } else {
        int timing_known;
        snprintf(path, sizeof(path), "%s/period", chips.gl_pathv[0]);
        timing_known = read_text(path, value, sizeof(value)) && sscanf(value, "%lu", &period) == 1;
        snprintf(path, sizeof(path), "%s/duty_cycle", chips.gl_pathv[0]);
        timing_known = timing_known && read_text(path, value, sizeof(value)) && sscanf(value, "%lu", &low_time) == 1;
        fprintf(out, "{\"enabled\":%s,\"duty\":", !strcmp(enabled, "1") ? "true" : "false");
        /* The vendor PWM driver exposes the low-pulse duration as duty_cycle. */
        if (timing_known && period && low_time <= period) fprintf(out, "%.2f", 100.0 * (period - low_time) / period);
        else fputs("null", out);
        fputc('}', out);
    }
    globfree(&chips);
}

static void print_rtc(FILE *out, const char *device)
{
    struct rtc_time rtc;
    int fd = open(device, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { fputs("null", out); return; }
    if (ioctl(fd, RTC_RD_TIME, &rtc) == 0) {
        fprintf(out, "\"%04d-%02d-%02d %02d:%02d:%02d\"", rtc.tm_year + 1900, rtc.tm_mon + 1,
                rtc.tm_mday, rtc.tm_hour, rtc.tm_min, rtc.tm_sec);
    } else {
        fputs("null", out);
    }
    close(fd);
}

void box_status_read(FILE *out)
{
    struct timex clock_state;
    long temperature;
    enum test_device running;
    int ok;
    const char *message;
    pthread_mutex_lock(&lock);
    running = test;
    ok = successful;
    message = result;
    pthread_mutex_unlock(&lock);
    fprintf(out, "{\"demo\":%s,\"systemTime\":%lld,\"temperature\":", simulated ? "true" : "false", (long long)time(NULL));
    if (simulated) fputs("42.000", out);
    else if (cpu_temperature(&temperature)) fprintf(out, "%.3f", temperature / 1000.0);
    else fputs("null", out);
    fputs(",\"fan\":", out);
    if (simulated) fputs("{\"enabled\":true,\"duty\":99.98}", out);
    else print_fan(out);
    memset(&clock_state, 0, sizeof(clock_state));
    fputs(",\"synchronized\":", out);
    if (simulated || adjtimex(&clock_state) < 0) fputs("null", out);
    else fputs(clock_state.status & STA_UNSYNC ? "false" : "true", out);
    fputs(",\"rtc0\":", out);
    if (simulated) fputs("null", out); else print_rtc(out, "/dev/rtc0");
    fputs(",\"rtc1\":", out);
    if (simulated) fputs("null", out); else print_rtc(out, "/dev/rtc1");
    fprintf(out, ",\"led\":%s,\"ledI2cOwned\":%s,\"buzzer\":%s,\"running\":\"%s\",\"successful\":%s,\"result\":\"%s\"}",
            available(TEST_LED) ? "true" : "false", led_i2c_owned() ? "true" : "false",
            available(TEST_BUZZER) ? "true" : "false",
            running == TEST_LED ? "led" : running == TEST_BUZZER ? "buzzer" : "", ok ? "true" : "false", message);
}
