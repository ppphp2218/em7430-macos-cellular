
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
     * 上游只试 1199:9071（Sierra Generic MBIM 身份）。
     * 本机 EM7430 因 DOCOMO PRI 固件锁定 AT!USBCOMP，
     * 上报 1199:9077，故按优先级依次尝试已知身份，
     * 并允许用环境变量 CELLULAR_PID 覆盖。
     * AT 口在所有已知身份上均为 IF3 / OUT 0x03 / IN 0x84。
     */
    static const uint16_t known_pids[] = {
        0x9071,  /* Sierra Generic MBIM */
        0x9077,  /* 本机 EM7430 实测 */
        0x9079,  /* QMI composition */
        0x901c, 0x901d, 0x9041, 0x9042,
    };
    const char *envpid;
    size_t k;

    if ((envpid = getenv("CELLULAR_PID")) && *envpid) {
        long v = strtol(envpid, NULL, 0);
        if (v > 0 && v <= 0xffff) {
            h = libusb_open_device_with_vid_pid(ctx, 0x1199, (uint16_t)v);
            if (h) return h;
        }
    }

    for (k = 0; k < sizeof(known_pids) / sizeof(known_pids[0]); k++) {
        h = libusb_open_device_with_vid_pid(ctx, 0x1199, known_pids[k]);
        if (h) return h;
    }

    h = libusb_open_device_with_vid_pid(ctx, 0x413c, 0x81b6);
    if (h) return h;

    /* 兜底：任意 VID=0x1199 且 IF3 为 vendor-specific bulk 的设备 */
    {
        libusb_device **list;
        ssize_t n, i;
        n = libusb_get_device_list(ctx, &list);
        for (i = 0; i < n; i++) {
            struct libusb_device_descriptor dd;
            if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
            if (dd.idVendor != 0x1199) continue;
            if (dd.idProduct == 0x9070 || dd.idProduct == 0x9078) continue;
            if (libusb_open(list[i], &h) == 0) {
                libusb_free_device_list(list, 1);
                return h;
            }
            h = NULL;
        }
        libusb_free_device_list(list, 1);
    }
    return NULL;
}

/*
 * 补丁 #14：drain() 原来是 for(;;) 无上限循环，只在 bulk_transfer
 * 返回错误时退出。当设备持续返回成功但 0 字节（Hackintosh USB 栈
 * 上常见），或不断推送 URC 指示报文时，这里会永久空转——实测
 * em74xx_status 子进程卡在 R 状态，Helper 侧再叠加 pipe fd 泄漏，
 * 最终导致引擎无法启动。
 *
 * 现在三重保护：迭代上限 + 零字节立即退出 + 总时间预算。
 * drain() 只是发命令前清理残留报文，清空不完也无害。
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

        /* 成功但没读到数据：管道已空，没必要再转 */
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

    for (int i = 0; i < 20 && used + 1 < outsz; i++) {
        unsigned char buf[1024];
        int got = 0;

        r = libusb_bulk_transfer(
            h,
            EP_IN,
            buf,
            sizeof(buf),
            &got,
            180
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

    return 0;
}

static int parse_csq(const char *response, int *rssi)
{
    const char *p = strstr(response, "+CSQ:");

    if (!p)
        return 0;

    p += 5;

    while (*p == ' ' || *p == '\t')
        p++;

    char *end = NULL;
    long value = strtol(p, &end, 10);

    if (end == p)
        return 0;

    *rssi = (int)value;
    return 1;
}

static int rssi_to_dbm(int rssi)
{
    if (rssi < 0 || rssi > 31)
        return 0;

    return -113 + 2 * rssi;
}

static int dbm_to_bars(int dbm)
{
    /*
     * 4 bare, orientativ pentru afisare de tip telefon.
     * Nu pretindem algoritmul proprietar al unui anumit telefon.
     */
    if (dbm <= -105)
        return 1;
    if (dbm <= -95)
        return 2;
    if (dbm <= -85)
        return 3;
    return 4;
}

static void print_signal(libusb_device_handle *h)
{
    char response[4096];
    int rssi = 99;

    int r = send_command(
        h,
        "AT+CSQ",
        response,
        sizeof(response)
    );

    if (r == 0 && parse_csq(response, &rssi) &&
        rssi >= 0 && rssi <= 31) {

        int dbm = rssi_to_dbm(rssi);
        int bars = dbm_to_bars(dbm);

        printf("CSQ=%d\n", rssi);
        printf("DBM=%d\n", dbm);
        printf("BARS=%d\n", bars);
        printf("SIGNAL_KNOWN=1\n");
    } else {
        printf("CSQ=99\n");
        printf("DBM=\n");
        printf("BARS=0\n");
        printf("SIGNAL_KNOWN=0\n");
    }
}

/*
 * U9311 / EM7430 适配补丁 #3b（与 em7455_operator.c 同源）：
 * 富士通 PRI 固件 AT+COPS? 在字母格式下返回空名（+COPS: 0,0,"",7），
 * 但数字格式正常（+COPS: 0,2,"46001",7）。字母名为空时回退 PLMN。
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

static void print_operator(libusb_device_handle *h)
{
    char response[8192];
    char oper[256];

    oper[0] = 0;

    send_command(
        h,
        "AT+COPS=3,0",
        response,
        sizeof(response)
    );

    int r = send_command(
        h,
        "AT+COPS?",
        response,
        sizeof(response)
    );

    /* 字母名是否成功拿到（非空） */
    int got_alpha = (r == 0 &&
                     parse_operator(response, oper, sizeof(oper)) &&
                     !is_blank_oper(oper));

    if (!got_alpha) {
        /*
         * 补丁 #3b：富士通 PRI 固件字母名恒为空（+COPS: 0,0,"",7），
         * 切数字格式取 PLMN（+COPS: 0,2,"46001",7）再映射可读名。
         * 注意：本文件 parse_operator 对空字母名返回 0，故这里不能
         * 用 && 串接，必须独立判断。
         */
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
}


static void print_active_apn(libusb_device_handle *h)
{
    char response[8192];

    int r = send_command(
        h,
        "AT+CGCONTRDP",
        response,
        sizeof(response)
    );

    if (r != 0) {
        printf("ACTIVE_APN=\n");
        return;
    }

    const char *p = strstr(response, "+CGCONTRDP:");

    if (!p) {
        printf("ACTIVE_APN=\n");
        return;
    }

    int cid = -1;
    int bearer = -1;
    char apn[256] = {0};

    /*
     * Exemplu EM7455:
     * +CGCONTRDP: 2,5,Broadband,10.31.117.175,...
     */
    int parsed = sscanf(
        p,
        "+CGCONTRDP: %d,%d,%255[^,]",
        &cid,
        &bearer,
        apn
    );

    if (parsed >= 3) {
        size_t n = strlen(apn);

        while (n > 0 &&
               (apn[n - 1] == ' ' ||
                apn[n - 1] == '\r' ||
                apn[n - 1] == '\n' ||
                apn[n - 1] == '"')) {
            apn[--n] = 0;
        }

        char *start = apn;

        while (*start == ' ' || *start == '"')
            start++;

        printf("ACTIVE_APN=%s\n", start);
        printf("ACTIVE_CID=%d\n", cid);
        printf("ACTIVE_BEARER=%d\n", bearer);
    } else {
        printf("ACTIVE_APN=\n");
    }
}

int main(int argc, char **argv)
{
    int signal_only =
        argc >= 2 && strcmp(argv[1], "signal") == 0;

    int active_only =
        argc >= 2 && strcmp(argv[1], "active") == 0;

    libusb_context *ctx = NULL;
    libusb_device_handle *h = NULL;

    int r = libusb_init(&ctx);

    if (r != 0)
        return 2;

    h = open_modem(ctx);

    if (!h) {
        libusb_exit(ctx);
        return 3;
    }

    /* 与 em74xx_sms 共享 IF3，用全局 flock 串行化，避免并发 claim -3 */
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

    if (active_only) {
        print_active_apn(h);
    } else {
        if (!signal_only)
            print_operator(h);

        print_signal(h);
    }

    libusb_release_interface(h, IFACE);
    libusb_close(h);
    libusb_exit(ctx);
    atport_lock_release(lockfd);

    return 0;
}
