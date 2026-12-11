
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <sys/time.h>
#include <libusb.h>

#include "atport_lock.h"

#define IFACE  3
#define EP_OUT 0x03
#define EP_IN  0x84

static libusb_device_handle *open_modem(libusb_context *ctx)
{
    libusb_device_handle *h;

    /*
     * U9311 / EM7430 适配补丁 #3：
     * 上游只试 1199:9071；本机 EM7430 因 DOCOMO PRI 固件锁定
     * AT!USBCOMP，上报 1199:9077。按已知身份依次尝试，
     * 并允许环境变量 CELLULAR_PID 覆盖。
     * AT 口在所有已知身份上均为 IF3 / OUT 0x03 / IN 0x84。
     */
    {
        static const uint16_t known_pids[] = {
            0x9071, 0x9077, 0x9079, 0x901c, 0x901d, 0x9041, 0x9042,
        };
        const char *envpid = getenv("CELLULAR_PID");
        size_t k;

        if (envpid && *envpid) {
            long v = strtol(envpid, NULL, 0);
            if (v > 0 && v <= 0xffff) {
                h = libusb_open_device_with_vid_pid(ctx, 0x1199, (uint16_t)v);
                if (h) return h;
            }
        }
        for (k = 0; k < sizeof(known_pids)/sizeof(known_pids[0]); k++) {
            h = libusb_open_device_with_vid_pid(ctx, 0x1199, known_pids[k]);
            if (h) return h;
        }
    }

    /* Dell-branded fallback, daca firmware-ul expune acest ID. */
    return libusb_open_device_with_vid_pid(ctx, 0x413c, 0x81b6);
}

/*
 * 补丁 #14：drain() 无上限 for(;;) 会在设备持续返回成功但 0 字节时
 * 永久空转（同 em7455_status.c 的修复）。加迭代上限 + 零字节退出 +
 * 总时间预算三重保护。
 */
#define DRAIN_MAX_ROUNDS 32
#define DRAIN_BUDGET_US  300000  /* 300 ms 总预算 */

static void drain(libusb_device_handle *h)
{
    unsigned char buf[2048];
    struct timeval tv;
    long deadline;
    int got = 0;
    int round;

    gettimeofday(&tv, NULL);
    deadline = (tv.tv_sec * 1000000L) + tv.tv_usec + DRAIN_BUDGET_US;

    for (round = 0; round < DRAIN_MAX_ROUNDS; round++) {
        int r = libusb_bulk_transfer(
            h, EP_IN, buf, sizeof(buf), &got, 60
        );

        if (r != 0)
            break;

        if (got <= 0)
            break;

        gettimeofday(&tv, NULL);

        if ((tv.tv_sec * 1000000L) + tv.tv_usec > deadline)
            break;
    }
}

static int send_command(
    libusb_device_handle *h,
    const char *cmd,
    char *out,
    size_t outsz)
{
    char wire[256];
    int sent = 0;
    int r;

    if (out && outsz)
        out[0] = 0;

    snprintf(wire, sizeof(wire), "%s\r", cmd);

    drain(h);

    r = libusb_bulk_transfer(
        h,
        EP_OUT,
        (unsigned char *)wire,
        (int)strlen(wire),
        &sent,
        1200
    );

    if (r != 0)
        return r;

    if (!out || outsz == 0)
        return 0;

    size_t used = 0;

    for (int i = 0; i < 24 && used + 1 < outsz; i++) {
        unsigned char buf[1024];
        int got = 0;

        r = libusb_bulk_transfer(
            h,
            EP_IN,
            buf,
            sizeof(buf),
            &got,
            250
        );

        if (r == LIBUSB_ERROR_TIMEOUT)
            continue;

        if (r != 0)
            return r;

        if (got > 0) {
            size_t copy = (size_t)got;

            if (copy > outsz - used - 1)
                copy = outsz - used - 1;

            memcpy(out + used, buf, copy);
            used += copy;
            out[used] = 0;

            if (strstr(out, "\r\nOK\r\n") ||
                strstr(out, "\r\nERROR\r\n"))
                break;
        }
    }

    return 0;
}

static int parse_operator(
    const char *response,
    char *name,
    size_t namesz)
{
    const char *p = strstr(response, "+COPS:");

    if (!p)
        return 0;

    const char *q1 = strchr(p, '"');

    if (q1) {
        const char *q2 = strchr(q1 + 1, '"');

        if (q2 && q2 > q1 + 1) {
            size_t n = (size_t)(q2 - q1 - 1);

            if (n >= namesz)
                n = namesz - 1;

            memcpy(name, q1 + 1, n);
            name[n] = 0;

            return 1;
        }
    }

    /*
     * Fallback numeric.
     */
    const char *c1 = strchr(p, ',');
    if (!c1)
        return 0;

    const char *c2 = strchr(c1 + 1, ',');
    if (!c2)
        return 0;

    const char *start = c2 + 1;

    while (*start == ' ' || *start == '\t')
        start++;

    const char *end = start;

    while (*end &&
           *end != ',' &&
           *end != '\r' &&
           *end != '\n')
        end++;

    if (end <= start)
        return 0;

    size_t n = (size_t)(end - start);

    if (n >= namesz)
        n = namesz - 1;

    memcpy(name, start, n);
    name[n] = 0;

    return 1;
}

/*
 * U9311 / EM7430 适配补丁 #3b：
 * 富士通 PRI 固件的 AT+COPS? 在字母格式（=3,0）下返回空名：
 *   +COPS: 0,0,"",7
 * 但数字格式（=3,2）正常返回 PLMN：
 *   +COPS: 0,2,"46001",7
 * 因此字母名为空时回退到数字 PLMN，并按常见中国大陆
 * PLMN 映射为可读名称；未知 PLMN 原样输出数字。
 */
static const char *plmn_to_name(const char *plmn)
{
    static const struct { const char *plmn; const char *name; } tbl[] = {
        { "46000", "China Mobile" }, { "46002", "China Mobile" },
        { "46004", "China Mobile" }, { "46007", "China Mobile" },
        { "46008", "China Mobile" },
        { "46001", "China Unicom" }, { "46006", "China Unicom" },
        { "46009", "China Unicom" },
        { "46003", "China Telecom" }, { "46005", "China Telecom" },
        { "46011", "China Telecom" }, { "46012", "China Telecom" },
    };
    size_t i;

    for (i = 0; i < sizeof(tbl)/sizeof(tbl[0]); i++)
        if (strcmp(plmn, tbl[i].plmn) == 0)
            return tbl[i].name;

    return NULL;
}

/*
 * 原地剥掉引号与空白，返回是否为空。
 * 富士通固件 +COPS: 0,0,"",7 会被 parse_operator 的数字回退
 * 解析成字面的两个引号字符 ""，因此必须先剥引号再判空。
 */
static int is_blank_oper(char *s)
{
    char *read = s;
    char *write = s;

    while (*read) {
        if (*read != '"' && *read != ' ' && *read != '\t')
            *write++ = *read;
        read++;
    }
    *write = 0;

    return write == s;   /* 全部字符都被剥掉 => 空 */
}

int main(void)
{
    libusb_context *ctx = NULL;
    libusb_device_handle *h = NULL;

    char response[8192];
    char oper[256];

    int r = libusb_init(&ctx);

    if (r != 0)
        return 2;

    h = open_modem(ctx);

    if (!h) {
        libusb_exit(ctx);
        return 3;
    }

    /* 与 em74xx_sms 共享 IF3，全局 flock 串行化 */
    int lockfd = atport_lock_acquire(15);
    if (lockfd < 0) {
        libusb_close(h);
        libusb_exit(ctx);
        return 4;
    }

    r = libusb_claim_interface(h, IFACE);

    if (r != 0) {
        atport_lock_release(lockfd);
        libusb_close(h);
        libusb_exit(ctx);
        return 4;
    }

    /*
     * Cerem format alfanumeric lung pentru numele operatorului.
     * Nu schimbam inregistrarea in retea.
     */
    oper[0] = 0;
    send_command(h, "AT+COPS=3,0", response, sizeof(response));

    r = send_command(
        h,
        "AT+COPS?",
        response,
        sizeof(response)
    );

    if (r == 0 &&
        parse_operator(response, oper, sizeof(oper)) &&
        is_blank_oper(oper)) {

        /* 补丁 #3b：字母名为空 -> 数字 PLMN 回退 */
        char plmn[64];

        oper[0] = 0;
        send_command(h, "AT+COPS=3,2", response, sizeof(response));

        if (send_command(h, "AT+COPS?", response, sizeof(response)) == 0 &&
            parse_operator(response, plmn, sizeof(plmn)) &&
            !is_blank_oper(plmn)) {

            const char *mapped = plmn_to_name(plmn);

            if (mapped)
                snprintf(oper, sizeof(oper), "%s (%s)", mapped, plmn);
            else
                snprintf(oper, sizeof(oper), "%s", plmn);
        }
    }

    if (oper[0])
        printf("OPERATOR=%s\n", oper);
    else
        printf("OPERATOR=\n");

    libusb_release_interface(h, IFACE);
    libusb_close(h);
    libusb_exit(ctx);
    atport_lock_release(lockfd);

    return r == 0 ? 0 : 5;
}
