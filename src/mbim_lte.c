#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <libusb.h>
#include <stdlib.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <poll.h>
#include <arpa/inet.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/kern_control.h>
#include <sys/sys_domain.h>
#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SystemConfiguration.h>


/*
 * ===== U9311 / EM7430 适配补丁 #1：PID 自适应 =====
 *
 * 原实现硬编码 PID 0x9071（Sierra Generic MBIM 身份）。
 * 本机 EM7430 上报的是 PID 0x9077（DOCOMO PRI 固件锁定，
 * AT!USBCOMP? / AT!USBPID? 均返回 ERROR，无法切换到 0x9071）。
 *
 * 实测本机接口布局与原实现验证过的布局【完全一致】：
 *   MBIM 控制 IF 12, EP_INT 0x87
 *   MBIM 数据 IF 13, alt1, bulk OUT 0x04, bulk IN 0x86
 *   AT        IF 3,  bulk OUT 0x03, bulk IN 0x84
 * 因此只需把"按固定 PID 打开"改成"按 VID 枚举 + 校验接口布局"。
 *
 * PID 可用环境变量 CELLULAR_PID 覆盖（十六进制），便于将来换卡。
 */
#define VID      0x1199
#define PID      0x9071        /* 保留作回退默认值 */
#define IF_CTRL  12
#define IF_DATA  13
#define EP_INT   0x87

/* 由补丁引入：实际打开的 PID（运行时确定） */
static uint16_t g_actual_pid = PID;

/*
 * 打开任意 VID=0x1199 且具备 MBIM 控制接口(IF_CTRL, class 0x02)的设备。
 * 不硬编码 PID，跳过 QDL/引导模式(0x9070/0x9078)。
 */
static libusb_device_handle *open_sierra_mbim(libusb_context *ctx)
{
    libusb_device **list;
    libusb_device_handle *h = NULL;
    ssize_t n, i;
    const char *envpid;

    if ((envpid = getenv("CELLULAR_PID")) && *envpid) {
        long v = strtol(envpid, NULL, 0);
        if (v > 0 && v <= 0xffff) {
            h = libusb_open_device_with_vid_pid(ctx, VID, (uint16_t)v);
            if (h) {
                g_actual_pid = (uint16_t)v;
                printf("[open] 使用 CELLULAR_PID 指定身份 1199:%04lX\n", v);
                return h;
            }
            printf("[open] CELLULAR_PID=%s 未匹配到设备，回退到自动枚举\n", envpid);
        }
    }

    n = libusb_get_device_list(ctx, &list);
    if (n < 0) return NULL;

    for (i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        struct libusb_config_descriptor *cfg = NULL;
        int has_mbim_ctrl = 0, k;

        if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
        if (dd.idVendor != VID) continue;
        /* 跳过引导/下载模式 */
        if (dd.idProduct == 0x9070 || dd.idProduct == 0x9078) {
            printf("[open] 跳过引导模式设备 PID %04X\n", dd.idProduct);
            continue;
        }
        /* 校验是否存在 MBIM 控制接口（CDC Comm, subclass 0x0e） */
        for (k = 0; k < dd.bNumConfigurations && !has_mbim_ctrl; k++) {
            int ii, aa;
            if (libusb_get_config_descriptor(list[i], k, &cfg) != 0) continue;
            for (ii = 0; ii < cfg->bNumInterfaces; ii++) {
                const struct libusb_interface *in = &cfg->interface[ii];
                for (aa = 0; aa < in->num_altsetting; aa++) {
                    const struct libusb_interface_descriptor *al = &in->altsetting[aa];
                    if (al->bInterfaceNumber == IF_CTRL &&
                        al->bInterfaceClass == 0x02) {
                        has_mbim_ctrl = 1;
                        break;
                    }
                }
                if (has_mbim_ctrl) break;
            }
            libusb_free_config_descriptor(cfg);
            cfg = NULL;
        }
        if (!has_mbim_ctrl) {
            printf("[open] 跳过 PID %04X（IF%d 无 MBIM 控制接口）\n",
                   dd.idProduct, IF_CTRL);
            continue;
        }
        if (libusb_open(list[i], &h) == 0) {
            g_actual_pid = dd.idProduct;
            printf("[open] 已打开 Sierra 设备 1199:%04X\n", dd.idProduct);
            break;
        }
        h = NULL;
    }
    libusb_free_device_list(list, 1);
    return h;
}

static const unsigned char basic_uuid[16] = {
    0xa2,0x89,0xcc,0x33,0xbc,0xbb,0x8b,0x4f,
    0xb6,0xb0,0x13,0x3e,0xc2,0xaa,0xe6,0xdf
};

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t le64(const unsigned char *p)
{
    return (uint64_t)le32(p) |
           ((uint64_t)le32(p + 4) << 32);
}

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static const char *msg_name(uint32_t t)
{
    switch (t) {
        case 0x80000001: return "OPEN_DONE";
        case 0x80000002: return "CLOSE_DONE";
        case 0x80000003: return "COMMAND_DONE";
        case 0x80000004: return "FUNCTION_ERROR";
        case 0x80000007: return "INDICATE_STATUS";
        default: return "OTHER";
    }
}

static int receive_one(libusb_device_handle *h,
                       unsigned char *resp, int max)
{
    unsigned char intr[64];
    int got = 0;

    int r = libusb_interrupt_transfer(
        h, EP_INT, intr, sizeof(intr), &got, 3000
    );

    if (r != 0)
        return r;

    memset(resp, 0, max);

    r = libusb_control_transfer(
        h, 0xA1, 0x01, 0, IF_CTRL,
        resp, max, 5000
    );

    if (r >= 12) {
        printf("RX %-15s TID=%u LEN=%u\n",
               msg_name(le32(resp)),
               le32(resp + 8),
               le32(resp + 4));
    }

    return r;
}

static int wait_for(libusb_device_handle *h,
                    uint32_t type, uint32_t tid,
                    unsigned char *resp, int max)
{
    int timeouts = 0;

    for (int i = 0; i < 60; i++) {
        int r = receive_one(h, resp, max);

        if (r == LIBUSB_ERROR_TIMEOUT) {
            if (++timeouts >= 20)
                return r;
            continue;
        }

        if (r < 0)
            return r;

        if (r < 12)
            continue;

        uint32_t rt = le32(resp);
        uint32_t id = le32(resp + 8);

        if (id == tid && rt == 0x80000004) {
            printf("FUNCTION_ERROR TID=%u cod=%u\n",
                   tid, r >= 16 ? le32(resp + 12) : 0);
            return -100;
        }

        if (rt == type && id == tid)
            return r;
    }

    return -101;
}

static int send_query(libusb_device_handle *h,
                      uint32_t cid, uint32_t tid,
                      unsigned char *resp, int max)
{
    unsigned char q[48];
    memset(q, 0, sizeof(q));

    put32(q + 0,  3);      /* MBIM_COMMAND_MSG */
    put32(q + 4,  48);
    put32(q + 8,  tid);

    put32(q + 12, 1);      /* TotalFragments */
    put32(q + 16, 0);      /* CurrentFragment */

    memcpy(q + 20, basic_uuid, 16);

    put32(q + 36, cid);
    put32(q + 40, 0);      /* QUERY */
    put32(q + 44, 0);      /* InformationBufferLength */

    printf("\n===== QUERY CID %u / TID %u =====\n", cid, tid);

    int r = libusb_control_transfer(
        h, 0x21, 0x00, 0, IF_CTRL,
        q, sizeof(q), 3000
    );

    printf("SEND: %d\n", r);

    if (r < 0)
        return r;

    r = wait_for(h, 0x80000003, tid, resp, max);

    if (r < 48)
        return r;

    printf("CID=%u STATUS=%u INFOLEN=%u\n",
           le32(resp + 36),
           le32(resp + 40),
           le32(resp + 44));

    return r;
}

static const char *ready_name(uint32_t s)
{
    switch (s) {
        case 0: return "NOT_INITIALIZED";
        case 1: return "INITIALIZED";
        case 2: return "SIM_NOT_INSERTED";
        case 3: return "BAD_SIM";
        case 4: return "FAILURE";
        case 5: return "NOT_ACTIVATED";
        case 6: return "DEVICE_LOCKED";
        default: return "UNKNOWN";
    }
}

static const char *reg_name(uint32_t s)
{
    switch (s) {
        case 0: return "UNKNOWN";
        case 1: return "DEREGISTERED";
        case 2: return "SEARCHING";
        case 3: return "HOME";
        case 4: return "ROAMING";
        case 5: return "PARTNER";
        case 6: return "DENIED";
        default: return "?";
    }
}

static const char *packet_name(uint32_t s)
{
    switch (s) {
        case 0: return "UNKNOWN";
        case 1: return "ATTACHING";
        case 2: return "ATTACHED";
        case 3: return "DETACHING";
        case 4: return "DETACHED";
        default: return "?";
    }
}


#define UTUN_CONTROL_NAME "com.apple.net.utun_control"
#define UTUN_OPT_IFNAME 2


static SCDynamicStoreRef publish_lte_state(
    const char *ifname,
    const char *ip,
    const char *gateway,
    const char *dns1,
    const char *dns2)
{
    SCDynamicStoreRef store = NULL;

    CFStringRef cf_if = NULL;
    CFStringRef cf_ip = NULL;
    CFStringRef cf_gw = NULL;
    CFStringRef cf_dns1 = NULL;
    CFStringRef cf_dns2 = NULL;

    CFStringRef service = NULL;
    CFStringRef ipv4_key = NULL;
    CFStringRef dns_key = NULL;

    CFMutableDictionaryRef ipv4 = NULL;
    CFMutableDictionaryRef dns = NULL;

    CFArrayRef addresses = NULL;
    CFArrayRef masks = NULL;
    CFArrayRef servers = NULL;
    CFArrayRef match_domains = NULL;

    CFNumberRef one = NULL;
    CFNumberRef order = NULL;

    int one_i = 1;
    int order_i = 1;

    store = SCDynamicStoreCreate(
        NULL,
        CFSTR("EM7455 LTE"),
        NULL,
        NULL
    );

    if (!store) {
        fprintf(stderr, "SCDynamicStoreCreate a eȃ�uat\n");
        return NULL;
    }

    cf_if = CFStringCreateWithCString(
        NULL, ifname, kCFStringEncodingUTF8);

    cf_ip = CFStringCreateWithCString(
        NULL, ip, kCFStringEncodingUTF8);

    cf_gw = CFStringCreateWithCString(
        NULL, gateway, kCFStringEncodingUTF8);

    cf_dns1 = CFStringCreateWithCString(
        NULL, dns1, kCFStringEncodingUTF8);

    cf_dns2 = CFStringCreateWithCString(
        NULL, dns2, kCFStringEncodingUTF8);

    service = CFStringCreateWithFormat(
        NULL,
        NULL,
        CFSTR("State:/Network/Service/EM7455-LTE-%@"),
        cf_if
    );

    ipv4_key = CFStringCreateWithFormat(
        NULL, NULL, CFSTR("%@/IPv4"), service);

    dns_key = CFStringCreateWithFormat(
        NULL, NULL, CFSTR("%@/DNS"), service);

    /* ---------------- IPv4 state ---------------- */

    ipv4 = CFDictionaryCreateMutable(
        NULL,
        0,
        &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks
    );

    const void *addr_values[] = { cf_ip };

    addresses = CFArrayCreate(
        NULL,
        addr_values,
        1,
        &kCFTypeArrayCallBacks
    );

    CFStringRef mask = CFSTR("255.255.255.252");
    const void *mask_values[] = { mask };

    masks = CFArrayCreate(
        NULL,
        mask_values,
        1,
        &kCFTypeArrayCallBacks
    );

    one = CFNumberCreate(
        NULL,
        kCFNumberIntType,
        &one_i
    );

    CFDictionarySetValue(
        ipv4, CFSTR("Addresses"), addresses);

    CFDictionarySetValue(
        ipv4, CFSTR("SubnetMasks"), masks);

    CFDictionarySetValue(
        ipv4, CFSTR("Router"), cf_gw);

    CFDictionarySetValue(
        ipv4, CFSTR("InterfaceName"), cf_if);

    CFDictionarySetValue(
        ipv4, CFSTR("OverridePrimary"), one);

    /* ---------------- DNS state ---------------- */

    dns = CFDictionaryCreateMutable(
        NULL,
        0,
        &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks
    );

    const void *server_values[2];
    CFIndex server_count = 1;

    server_values[0] = cf_dns1;

    if (dns2 && dns2[0] && strcmp(dns1, dns2) != 0) {
        server_values[1] = cf_dns2;
        server_count = 2;
    }

    servers = CFArrayCreate(
        NULL,
        server_values,
        server_count,
        &kCFTypeArrayCallBacks
    );

    /*
     * Domeniul gol => resolver implicit.
     */
    const void *domain_values[] = { CFSTR("") };

    match_domains = CFArrayCreate(
        NULL,
        domain_values,
        1,
        &kCFTypeArrayCallBacks
    );

    order = CFNumberCreate(
        NULL,
        kCFNumberIntType,
        &order_i
    );

    CFDictionarySetValue(
        dns,
        CFSTR("ServerAddresses"),
        servers
    );

    CFDictionarySetValue(
        dns,
        CFSTR("SupplementalMatchDomains"),
        match_domains
    );

    CFDictionarySetValue(
        dns,
        CFSTR("SupplementalMatchDomainsNoSearch"),
        one
    );

    CFDictionarySetValue(
        dns,
        CFSTR("SearchOrder"),
        order
    );

    /*
     * Valorile sunt TEMPORARE ȃ�i aparȃ�in acestei
     * sesiuni SCDynamicStore.
     */
    Boolean ok_ipv4 =
        SCDynamicStoreAddTemporaryValue(
            store,
            ipv4_key,
            ipv4
        );

    Boolean ok_dns =
        SCDynamicStoreAddTemporaryValue(
            store,
            dns_key,
            dns
        );

    if (!ok_ipv4 || !ok_dns) {
        fprintf(
            stderr,
            "Publicarea SystemConfiguration a eȃ�uat: %s\n",
            SCErrorString(SCError())
        );

        CFRelease(store);
        store = NULL;
    } else {
        printf("SystemConfiguration LTE publicat temporar.\n");
        printf("DNS LTE: %s, %s\n", dns1, dns2);
    }

    if (order) CFRelease(order);
    if (one) CFRelease(one);

    if (match_domains) CFRelease(match_domains);
    if (servers) CFRelease(servers);
    if (masks) CFRelease(masks);
    if (addresses) CFRelease(addresses);

    if (dns) CFRelease(dns);
    if (ipv4) CFRelease(ipv4);

    if (dns_key) CFRelease(dns_key);
    if (ipv4_key) CFRelease(ipv4_key);
    if (service) CFRelease(service);

    if (cf_dns2) CFRelease(cf_dns2);
    if (cf_dns1) CFRelease(cf_dns1);
    if (cf_gw) CFRelease(cf_gw);
    if (cf_ip) CFRelease(cf_ip);
    if (cf_if) CFRelease(cf_if);

    return store;
}


static volatile sig_atomic_t bridge_stop = 0;

static void bridge_signal_handler(int sig)
{
    (void)sig;
    bridge_stop = 1;
}

static int install_bridge_signal_handlers(void)
{
    /*
     * Procesul poate fi pornit de un shell asincron/background.
     * Resetam explicit actiunile si deblocam semnalele folosite
     * pentru oprire, ca sa nu depindem de starea mostenita.
     */
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGUSR1);

    if (pthread_sigmask(SIG_UNBLOCK, &set, NULL) != 0) {
        perror("pthread_sigmask");
        return -1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = bridge_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGINT, &sa, NULL) < 0) {
        perror("sigaction SIGINT");
        return -1;
    }

    if (sigaction(SIGTERM, &sa, NULL) < 0) {
        perror("sigaction SIGTERM");
        return -1;
    }

    if (sigaction(SIGUSR1, &sa, NULL) < 0) {
        perror("sigaction SIGUSR1");
        return -1;
    }

    return 0;
}

static uint16_t get16le(const unsigned char *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void put16le(unsigned char *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
}

/*
 * ===== U9311 / EM7430 适配补丁 #2：路由策略可控 =====
 *
 * 原实现无条件添加 0.0.0.0/1 + 128.0.0.0/1 两条路由，
 * 这会【顶掉当前 Wi-Fi 的默认路由】，全部流量改走蜂窝。
 * 本机日常在用 Wi-Fi（en1, 192.168.1.211），首次调通阶段
 * 不应静默改变全局路由。
 *
 * 由环境变量 CELLULAR_ROUTE_MODE 控制：
 *   "override"  上游原始行为：加两条 /1，蜂窝接管默认路由
 *   "keep"      （默认，推荐）只配 IP，不改任何路由。
 *               验证用 ping -b <utun> 绑定接口，无需改路由。
 *   "net:A,B"   只为指定网段加路由（如 net:1.1.1.0/24）
 *   "none"      不加路由
 */
static const char *route_mode(void)
{
    const char *m = getenv("CELLULAR_ROUTE_MODE");
    return (m && *m) ? m : "keep";
}

/*
 * DNS 发布独立开关（与路由模式解耦）。
 *
 * 原实现的语义是"只要建链就改系统 DNS"。但在 net:<CIDR> 这种
 * 只给单个测试 IP 加路由的验证场景下，改系统 DNS 会让【所有】
 * 域名解析改走蜂窝 DNS，属于不必要的副作用。
 *
 * 优先级：
 *   CELLULAR_PUBLISH_DNS=1 / 0   显式指定（最高优先）
 *   未设置                       仅 override 模式下发布
 */
static int dns_publish_enabled(void)
{
    const char *e = getenv("CELLULAR_PUBLISH_DNS");

    if (e && *e) {
        if (strcmp(e, "1") == 0 || strcmp(e, "yes") == 0 ||
            strcmp(e, "true") == 0)
            return 1;
        if (strcmp(e, "0") == 0 || strcmp(e, "no") == 0 ||
            strcmp(e, "false") == 0)
            return 0;
        printf("[dns] CELLULAR_PUBLISH_DNS='%s' 无法识别，按默认策略处理\n", e);
    }
    return strcmp(route_mode(), "override") == 0;
}

/*
 * ===== 适配补丁 #5：路由 dry-run 审计开关 =====
 *
 * 设 CELLULAR_ROUTE_DRYRUN=1 时，只【打印】将要执行的 route 命令，
 * 不真正改动路由表。用于在执行前人工确认命令内容与目标网段，
 * 也便于在无 root 环境下校验命令拼接是否正确。
 */
static int route_dryrun(void)
{
    const char *e = getenv("CELLULAR_ROUTE_DRYRUN");
    if (!e || !*e) return 0;
    if (strcmp(e, "0") == 0 || strcmp(e, "no") == 0 || strcmp(e, "false") == 0)
        return 0;
    return 1;
}

/*
 * ===== U9311 / EM7430 适配补丁 #13：standby 热备模式 =====
 *
 * 目标：蜂窝链路【常驻】待命，但不抢 Wi-Fi；Wi-Fi 一断，毫秒级
 * 接管默认路由与 DNS；Wi-Fi 恢复后立刻让出。区别于：
 *   keep     常驻但永不接管（Wi-Fi 断了也不通）
 *   override 常驻且一直抢着 Wi-Fi（Wi-Fi 变成摆设）
 *   冷启动回落 断了才建链，需 3~35 秒真空期
 *
 * 分工：
 *   引擎（本文件）负责持有 MBIM 会话与 utun bridge，并按控制文件
 *     在运行时加/撤路由与 DNS —— 复用已验证的 build_route_* 与
 *     publish_lte_state()，不新增第二套网络配置代码。
 *   Helper（root，已有 NWPathMonitor）负责【事件驱动】探测 Wi-Fi/
 *     以太网状态并写控制文件。引擎以 250ms 轮询响应。
 *
 * 之所以用控制文件而非信号：文件天然可持久查询、便于人工调试
 * （cat 一下就知道当前该不该接管），且 250ms 轮询的延迟远小于
 * Wi-Fi 断开本身的检测时间，不构成瓶颈。
 */
#define STANDBY_CONTROL_PATH \
    "/Library/Application Support/EM7430Cellular/standby.control"

static int standby_enabled(void)
{
    return strcmp(route_mode(), "standby") == 0;
}

/*
 * 读取接管意图：1=接管（加路由+发DNS），0=让出。
 * CELLULAR_STANDBY_TAKEOVER 环境变量可覆盖，便于无 root 测试与审计。
 */
static int standby_read_control(void)
{
    const char *e = getenv("CELLULAR_STANDBY_TAKEOVER");

    if (e && *e) {
        if (strcmp(e, "1") == 0) return 1;
        if (strcmp(e, "0") == 0) return 0;
    }

    FILE *f = fopen(STANDBY_CONTROL_PATH, "r");

    if (!f)
        return 0;

    char buf[16];
    memset(buf, 0, sizeof(buf));

    int got = (fgets(buf, sizeof(buf), f) != NULL);
    fclose(f);

    if (!got)
        return 0;

    /* 接受 "1" / "ON" / "on" / "true" */
    if (buf[0] == '1')
        return 1;
    if ((buf[0] == 'O' || buf[0] == 'o') && (buf[1] == 'N' || buf[1] == 'n'))
        return 1;
    if (strncmp(buf, "true", 4) == 0 || strncmp(buf, "TRUE", 4) == 0)
        return 1;

    return 0;
}

/* 前向声明：standby_takeover/release 复用补丁 #2 的路由命令构造器，
 * 而后两者定义在本节之后（保持上游代码顺序不动）。 */
static int build_route_add(char *cmd, size_t sz, const char *ifname);
static int build_route_del(char *cmd, size_t sz, const char *ifname);

/*
 * 接管：加两条 /1 路由（覆盖默认路由但不删除它，Wi-Fi 恢复即可让回）
 * 并发布蜂窝 DNS。幂等：已发布则不重复发布。
 */
static void standby_takeover(
    const char *ifname,
    const char *ip,
    const char *gateway,
    const char *dns1,
    const char *dns2,
    SCDynamicStoreRef *store_out)
{
    char cmd[1024];

    printf("\n[standby] === Wi-Fi 不可用，接管网络 ===\n");

    if (build_route_add(cmd, sizeof(cmd), ifname)) {
        printf("[standby] $ %s\n", cmd);

        if (route_dryrun()) {
            printf("[standby] DRY-RUN：跳过路由添加\n");
        } else {
            int rr = system(cmd);

            if (rr != 0)
                printf("[standby] 路由添加返回非零(%d)\n", rr);
        }
    }

    if (store_out && *store_out == NULL) {
        *store_out = publish_lte_state(ifname, ip, gateway, dns1, dns2);

        if (*store_out)
            printf("[standby] 已发布蜂窝 DNS（%s / %s）\n", dns1, dns2);
        else
            printf("[standby] 警告：蜂窝 DNS 发布失败\n");
    }
}

/*
 * 让出：撤回 DNS 与两条 /1 路由。幂等且安全——
 * route delete 对不存在的路由静默失败（已重定向）。
 */
static void standby_release(const char *ifname, SCDynamicStoreRef *store_out)
{
    char cmd[1024];

    printf("\n[standby] === 主链路已恢复，让出网络 ===\n");

    if (store_out && *store_out) {
        CFRelease(*store_out);
        *store_out = NULL;
        printf("[standby] 已撤回蜂窝 DNS\n");
    }

    if (build_route_del(cmd, sizeof(cmd), ifname)) {
        printf("[standby] $ %s\n", cmd);

        if (route_dryrun())
            printf("[standby] DRY-RUN：跳过路由清理\n");
        else
            system(cmd);
    }
}

/* 构造 route add 命令；返回 0 表示无需执行 */
static int build_route_add(char *cmd, size_t sz, const char *ifname)
{
    const char *mode = route_mode();

    if (strcmp(mode, "keep") == 0 || strcmp(mode, "none") == 0) {
        printf("[route] CELLULAR_ROUTE_MODE=%s -> 不修改路由表\n", mode);
        return 0;
    }
    /*
     * standby 与 override 生成【相同】的路由命令（两条 /1）。
     * 区别只在调用时机：override 在建链时立即执行，
     * standby 由 standby_takeover() 在 Wi-Fi 断开时才执行。
     */
    if (strcmp(mode, "override") == 0 || strcmp(mode, "standby") == 0) {
        snprintf(cmd, sz,
                 "/sbin/route -n add -net 0.0.0.0/1 -interface %s && "
                 "/sbin/route -n add -net 128.0.0.0/1 -interface %s",
                 ifname, ifname);
        return 1;
    }
    if (strncmp(mode, "net:", 4) == 0) {
        char list[512];
        char *tok, *save = NULL;
        size_t used = 0;
        int first = 1;

        snprintf(list, sizeof(list), "%s", mode + 4);
        cmd[0] = 0;
        for (tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            char one[256];
            while (*tok == ' ') tok++;
            if (!*tok) continue;
            snprintf(one, sizeof(one), "%s/sbin/route -n add -net %s -interface %s",
                     first ? "" : " && ", tok, ifname);
            first = 0;
            used += strlen(one);
            if (used >= sz - 1) { printf("[route] 网段列表过长，已截断\n"); break; }
            strncat(cmd, one, sz - strlen(cmd) - 1);
        }
        return cmd[0] ? 1 : 0;
    }
    printf("[route] 未知 CELLULAR_ROUTE_MODE='%s'，按 keep 处理\n", mode);
    return 0;
}

/* 构造 route delete 命令；返回 0 表示无需执行 */
static int build_route_del(char *cmd, size_t sz, const char *ifname)
{
    const char *mode = route_mode();

    if (strcmp(mode, "keep") == 0 || strcmp(mode, "none") == 0)
        return 0;
    /* patch #13: standby 与 override 用同一组 /1 路由，清理命令也相同。
     * route delete 对不存在的路由静默失败（已重定向），幂等安全。 */
    if (strcmp(mode, "override") == 0 || strcmp(mode, "standby") == 0) {
        snprintf(cmd, sz,
                 "/sbin/route -n delete -net 0.0.0.0/1 -interface %s >/dev/null 2>&1; "
                 "/sbin/route -n delete -net 128.0.0.0/1 -interface %s >/dev/null 2>&1",
                 ifname, ifname);
        return 1;
    }
    if (strncmp(mode, "net:", 4) == 0) {
        char list[512];
        char *tok, *save = NULL;
        int first = 1;

        snprintf(list, sizeof(list), "%s", mode + 4);
        cmd[0] = 0;
        for (tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            char one[256];
            while (*tok == ' ') tok++;
            if (!*tok) continue;
            snprintf(one, sizeof(one),
                     "%s/sbin/route -n delete -net %s -interface %s >/dev/null 2>&1",
                     first ? "" : "; ", tok, ifname);
            first = 0;
            strncat(cmd, one, sz - strlen(cmd) - 1);
        }
        return cmd[0] ? 1 : 0;
    }
    return 0;
}

/*
 * ===== U9311 / EM7430 适配补丁 #6：可固定的 utun 单元号 =====
 *
 * 上游写死 addr.sc_unit = 0，即由内核动态分配 utun 编号，每次连接
 * 可能是 utun4 / utun5 / utun6...，不便识别与排障。
 *
 * 设 CELLULAR_UTUN_UNIT=<N> 可请求固定编号（得到 utunN）。
 *
 * 实现要点（与上游的差异仅在"候选 unit 列表"）：
 *   候选列表 = [用户指定值(若有), 0]
 *   对【每个候选都新建一个 socket】再 connect。
 *   不在同一个 fd 上重复 connect —— kern_control socket 在
 *   connect 失败后状态不确定，复用可能产生难以排查的错误。
 *   若所有候选都失败，返回 -1（与上游行为一致）。
 *
 * 未设置 CELLULAR_UTUN_UNIT 时，候选列表只有 [0]，
 * 行为与上游完全相同。
 */
static int create_utun_with_unit(uint32_t unit, char *ifname, size_t ifname_size)
{
    int fd;
    struct ctl_info ctl;
    struct sockaddr_ctl addr;
    socklen_t len;

    fd = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
    if (fd < 0) {
        perror("socket utun");
        return -1;
    }

    memset(&ctl, 0, sizeof(ctl));
    strncpy(ctl.ctl_name, UTUN_CONTROL_NAME, sizeof(ctl.ctl_name) - 1);

    if (ioctl(fd, CTLIOCGINFO, &ctl) < 0) {
        perror("CTLIOCGINFO");
        close(fd);
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sc_len = sizeof(addr);
    addr.sc_family = AF_SYSTEM;
    addr.ss_sysaddr = AF_SYS_CONTROL;
    addr.sc_id = ctl.ctl_id;
    addr.sc_unit = unit;

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        /* 该 unit 不可用（常见为 EBUSY）。关闭 fd，由调用方尝试下一个候选。 */
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }

    memset(ifname, 0, ifname_size);
    len = (socklen_t)ifname_size;

    if (getsockopt(fd, SYSPROTO_CONTROL, UTUN_OPT_IFNAME, ifname, &len) < 0) {
        perror("UTUN_OPT_IFNAME");
        close(fd);
        return -1;
    }

    return fd;
}

static int create_utun(char *ifname, size_t ifname_size)
{
    uint32_t candidates[2];
    int ncand = 0, i, fd;

    /* 候选 1：用户指定的固定单元号 */
    {
        const char *u = getenv("CELLULAR_UTUN_UNIT");
        if (u && *u) {
            long want = strtol(u, NULL, 10);
            if (want > 0 && want < 1000) {
                candidates[ncand++] = (uint32_t)want;
            } else {
                printf("[utun] CELLULAR_UTUN_UNIT='%s' 非法（需 1-999），忽略\n", u);
            }
        }
    }
    /* 候选 2：0 = 内核动态分配（上游原始行为，也是最终兜底） */
    candidates[ncand++] = 0;

    for (i = 0; i < ncand; i++) {
        fd = create_utun_with_unit(candidates[i], ifname, ifname_size);
        if (fd >= 0) {
            if (candidates[i] != 0)
                printf("[utun] 使用指定单元号 %u\n", candidates[i]);
            return fd;
        }
        if (candidates[i] != 0)
            printf("[utun] 单元号 %u 不可用（%s），回退为动态分配\n",
                   candidates[i], strerror(errno));
    }

    fprintf(stderr, "[utun] 所有候选单元号均失败（需要 root 权限创建 utun）\n");
    return -1;
}

struct bridge_ctx {
    libusb_device_handle *h;
    int utun_fd;

    uint16_t sequence;

    unsigned long long tx_packets;
    unsigned long long rx_packets;
};

/*
 * macOS utun -> MBIM/NCM -> USB 0x04
 */
static void *utun_to_mbim(void *arg)
{
    struct bridge_ctx *ctx = arg;

    while (!bridge_stop) {
        struct pollfd pfd;
        unsigned char frame[4096];

        pfd.fd = ctx->utun_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, 500);

        if (pr < 0) {
            if (errno == EINTR)
                continue;

            perror("poll utun");
            bridge_stop = 1;
            break;
        }

        if (pr == 0)
            continue;

        ssize_t n = read(ctx->utun_fd,
                         frame,
                         sizeof(frame));

        if (n <= 4)
            continue;

        uint32_t afnet;
        memcpy(&afnet, frame, 4);

        uint32_t af = ntohl(afnet);

        /*
         * Primul nostru bearer este IPv4 only.
         */
        if (af != AF_INET)
            continue;

        unsigned char *ip = frame + 4;
        int iplen = (int)n - 4;

        if (iplen <= 0 || iplen > 2000)
            continue;

        if ((ip[0] >> 4) != 4)
            continue;

        /*
         * Acelaȃ�i NTB16 care a funcȃ�ionat deja în testul DNS.
         */
        unsigned char ntb[4096];
        memset(ntb, 0, sizeof(ntb));

        const int ndp_offset = 12;
        const int payload_offset = 88;

        int blocklen = payload_offset + iplen;

        /*
         * NTH16: "NCMH"
         */
        put32(ntb + 0, 0x484d434e);
        put16le(ntb + 4, 12);
        put16le(ntb + 6, ctx->sequence++);
        put16le(ntb + 8, blocklen);
        put16le(ntb + 10, ndp_offset);

        /*
         * NDP16 IPS session 0
         */
        put32(ntb + ndp_offset + 0, 0x00535049);
        put16le(ntb + ndp_offset + 4, 16);
        put16le(ntb + ndp_offset + 6, 0);

        put16le(ntb + ndp_offset + 8, payload_offset);
        put16le(ntb + ndp_offset + 10, iplen);

        put16le(ntb + ndp_offset + 12, 0);
        put16le(ntb + ndp_offset + 14, 0);

        memcpy(ntb + payload_offset, ip, iplen);

        int sent = 0;

        int r = libusb_bulk_transfer(
            ctx->h,
            0x04,
            ntb,
            blocklen,
            &sent,
            5000
        );

        if (r != 0) {
            if (!bridge_stop)
                fprintf(stderr,
                        "USB TX: %s (%d)\n",
                        libusb_error_name(r), r);

            bridge_stop = 1;
            break;
        }

        ctx->tx_packets++;

        if (ctx->tx_packets <= 5 ||
            !(ctx->tx_packets % 50)) {
            printf("TX utun -> LTE: %llu packets\n",
                   ctx->tx_packets);
        }
    }

    return NULL;
}

/*
 * USB 0x86 -> MBIM/NCM -> macOS utun
 */
static void *mbim_to_utun(void *arg)
{
    struct bridge_ctx *ctx = arg;

    while (!bridge_stop) {
        unsigned char rx[16384];
        int got = 0;

        int r = libusb_bulk_transfer(
            ctx->h,
            0x86,
            rx,
            sizeof(rx),
            &got,
            1000
        );

        if (r == LIBUSB_ERROR_TIMEOUT)
            continue;

        if (r != 0) {
            if (!bridge_stop)
                fprintf(stderr,
                        "USB RX: %s (%d)\n",
                        libusb_error_name(r), r);

            bridge_stop = 1;
            break;
        }

        if (got < 28)
            continue;

        if (le32(rx) != 0x484d434e)
            continue;

        int ndpo = get16le(rx + 10);
        int guard = 0;

        while (ndpo &&
               ndpo + 16 <= got &&
               guard++ < 16) {

            uint32_t sig = le32(rx + ndpo);

            int ndplen = get16le(rx + ndpo + 4);
            int next   = get16le(rx + ndpo + 6);

            /*
             * lower 24 bits = "IPS"
             * high byte = session id.
             * Noi acceptă�m numai Session 0.
             */
            if ((sig & 0x00ffffff) == 0x00535049 &&
                ((sig >> 24) & 0xff) == 0) {

                for (int pos = ndpo + 8;
                     pos + 4 <= ndpo + ndplen;
                     pos += 4) {

                    int off = get16le(rx + pos);
                    int len = get16le(rx + pos + 2);

                    if (!off || !len)
                        break;

                    if (off < 0 ||
                        len <= 0 ||
                        off + len > got ||
                        len > 4096)
                        continue;

                    unsigned char *ip = rx + off;

                    if ((ip[0] >> 4) != 4)
                        continue;

                    unsigned char packet[4100];

                    /*
                     * utun ABI:
                     * 4 bytes protocol family in network byte order.
                     */
                    uint32_t af = htonl(AF_INET);

                    memcpy(packet, &af, 4);
                    memcpy(packet + 4, ip, len);

                    ssize_t wr = write(
                        ctx->utun_fd,
                        packet,
                        len + 4
                    );

                    if (wr < 0) {
                        if (!bridge_stop)
                            perror("write utun");

                        bridge_stop = 1;
                        break;
                    }

                    ctx->rx_packets++;

                    if (ctx->rx_packets <= 5 ||
                        !(ctx->rx_packets % 50)) {
                        printf("RX LTE -> utun: %llu packets\n",
                               ctx->rx_packets);
                    }
                }
            }

            ndpo = next;
        }
    }

    return NULL;
}



static const unsigned char internet_context_uuid[16] = {
    0x7e,0x5e,0x2a,0x7e,
    0x4e,0x6f,
    0x72,0x72,
    0x73,0x6b,
    0x65,0x6e,0x7e,0x5e,0x2a,0x7e
};

static int mbim_activate_session0_apn(
    libusb_device_handle *h,
    const char *apn,
    uint32_t tid,
    unsigned char *resp,
    size_t resp_size,
    uint32_t *activation_state_out,
    int max_wait_seconds)
{
    size_t apn_chars = apn ? strlen(apn) : 0;

    if (apn_chars > 100) {
        fprintf(stderr, "APN prea lung\n");
        return 0;
    }

    size_t access_size = apn_chars * 2;
    size_t access_padded = (access_size + 3u) & ~3u;
    size_t info_len = 60 + access_padded;
    size_t msg_len = 48 + info_len;

    if (msg_len > 512) {
        fprintf(stderr, "CONNECT message prea mare\n");
        return 0;
    }

    unsigned char con[512];
    memset(con, 0, sizeof(con));

    put32(con + 0,  3);                  /* MBIM_COMMAND */
    put32(con + 4,  (uint32_t)msg_len);
    put32(con + 8,  tid);

    put32(con + 12, 1);
    put32(con + 16, 0);

    memcpy(con + 20, basic_uuid, 16);

    put32(con + 36, 12);                 /* MBIM_CID_CONNECT */
    put32(con + 40, 1);                  /* SET */
    put32(con + 44, (uint32_t)info_len);

    unsigned char *ci = con + 48;

    put32(ci + 0,  0);                   /* SessionId = 0 */
    put32(ci + 4,  1);                   /* ACTIVATE */

    /*
     * AccessString NULL/empty = network default APN.
     * Daca apn are continut, il trimitem UTF-16LE.
     */
    if (access_size > 0) {
        put32(ci + 8,  60);
        put32(ci + 12, (uint32_t)access_size);

        for (size_t i = 0; i < apn_chars; i++) {
            ci[60 + i * 2]     = (unsigned char)apn[i];
            ci[60 + i * 2 + 1] = 0;
        }
    } else {
        put32(ci + 8,  0);
        put32(ci + 12, 0);
    }

    put32(ci + 16, 0);                   /* UsernameOffset */
    put32(ci + 20, 0);                   /* UsernameSize */
    put32(ci + 24, 0);                   /* PasswordOffset */
    put32(ci + 28, 0);                   /* PasswordSize */
    put32(ci + 32, 0);                   /* Compression NONE */
    put32(ci + 36, 0);                   /* Auth NONE */
    put32(ci + 40, 1);                   /* IPv4 - v2.5 */
    memcpy(ci + 44, internet_context_uuid, 16);

    printf("\n============================================\n");
    printf(" MBIM CONNECT ACTIVATE\n");
    printf("============================================\n");
    printf("Session : 0\n");
    printf("APN     : %s\n",
           access_size ? apn : "(network default / NULL)");
    printf("IP type : IPv4\n");

    int r = libusb_control_transfer(
        h,
        0x21, 0x00, 0, IF_CTRL,
        con, (uint16_t)msg_len, 5000
    );

    printf("CONNECT ACTIVATE SEND: %d\n", r);

    if (r < 0)
        return 0;

    r = wait_for(
        h,
        0x80000003,
        tid,
        resp,
        (int)resp_size
    );

    if (r < 48)
        return 0;

    uint32_t cid = le32(resp + 36);
    uint32_t status = le32(resp + 40);
    uint32_t infolen = le32(resp + 44);

    printf("\n===== CONNECT ACTIVATE RESPONSE =====\n");
    printf("CID            : %u\n", cid);
    printf("Command status : %u\n", status);
    printf("Info length    : %u\n", infolen);

    if (status != 0 || infolen < 36 || r < 84)
        return 0;

    unsigned char *info = resp + 48;
    uint32_t activation_state = le32(info + 4);

    if (activation_state_out)
        *activation_state_out = activation_state;

    printf("Session ID      : %u\n", le32(info + 0));
    printf("Activation state: %u\n", activation_state);
    printf("Voice state     : %u\n", le32(info + 8));
    printf("IP type         : %u\n", le32(info + 12));
    printf("Network error   : %u\n", le32(info + 32));

    if (activation_state == 1) {
        printf("\n*** BEARER ACTIVATED ***\n");
        return 1;
    }

    if (activation_state != 2)
        return 0;

    printf("\nBearer-ul este ACTIVATING; asteptam...\n");

    if (max_wait_seconds < 1)
        max_wait_seconds = 1;

    for (int attempt = 0; attempt < max_wait_seconds; attempt++) {
        sleep(1);

        uint32_t qtid = tid + 10 + (uint32_t)attempt;

        unsigned char cq[84];
        memset(cq, 0, sizeof(cq));

        put32(cq + 0,  3);
        put32(cq + 4,  84);
        put32(cq + 8,  qtid);
        put32(cq + 12, 1);
        put32(cq + 16, 0);

        memcpy(cq + 20, basic_uuid, 16);

        put32(cq + 36, 12);              /* CONNECT */
        put32(cq + 40, 0);               /* QUERY */
        put32(cq + 44, 36);              /* fixed connect query info */

        r = libusb_control_transfer(
            h, 0x21, 0x00, 0, IF_CTRL,
            cq, sizeof(cq), 5000
        );

        if (r < 0)
            break;

        r = wait_for(
            h,
            0x80000003,
            qtid,
            resp,
            (int)resp_size
        );

        if (r >= 84 && le32(resp + 40) == 0) {
            info = resp + 48;
            activation_state = le32(info + 4);

            if (activation_state_out)
                *activation_state_out = activation_state;

            printf(
                "CONNECT QUERY #%d: state=%u, nwerr=%u\n",
                attempt + 1,
                activation_state,
                le32(info + 32)
            );

            if (activation_state == 1) {
                printf("\n*** BEARER ACTIVATED ***\n");
                return 1;
            }

            if (activation_state == 3)
                break;
        }
    }

    return 0;
}

static void mbim_deactivate_session0_quiet(
    libusb_device_handle *h,
    uint32_t tid,
    unsigned char *resp,
    size_t resp_size)
{
    unsigned char deact[108];
    memset(deact, 0, sizeof(deact));

    put32(deact + 0,  3);
    put32(deact + 4,  108);
    put32(deact + 8,  tid);

    put32(deact + 12, 1);
    put32(deact + 16, 0);

    memcpy(deact + 20, basic_uuid, 16);

    put32(deact + 36, 12);                /* CONNECT */
    put32(deact + 40, 1);                 /* SET */
    put32(deact + 44, 60);

    unsigned char *di = deact + 48;

    put32(di + 0,  0);                    /* Session 0 */
    put32(di + 4,  0);                    /* DEACTIVATE */
    put32(di + 32, 0);
    put32(di + 36, 0);
    put32(di + 40, 1);                    /* IPv4 */
    memcpy(di + 44, internet_context_uuid, 16);

    int r = libusb_control_transfer(
        h,
        0x21, 0x00, 0, IF_CTRL,
        deact, sizeof(deact), 5000
    );

    if (r >= 0) {
        (void)wait_for(
            h,
            0x80000003,
            tid,
            resp,
            (int)resp_size
        );
    }
}


static struct timespec cellular_t0;

static void cellular_timer_start(void)
{
    clock_gettime(CLOCK_MONOTONIC, &cellular_t0);
}

static long cellular_elapsed_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    long sec = (long)(now.tv_sec - cellular_t0.tv_sec);
    long nsec = now.tv_nsec - cellular_t0.tv_nsec;

    if (nsec < 0) {
        sec--;
        nsec += 1000000000L;
    }

    return sec * 1000L + nsec / 1000000L;
}

static void cellular_milestone(const char *name)
{
    printf("[TIMING +%ld ms] %s\n", cellular_elapsed_ms(), name);
    fflush(stdout);
}

int main(void)
{
    cellular_timer_start();
    cellular_milestone("engine start");

    /*
     * Instalam handlers imediat, inainte de orice operatie MBIM/USB.
     * Astfel Disconnect functioneaza si daca este cerut in timpul
     * secventei de conectare, nu numai dupa pornirea bridge-ului.
     */
    if (install_bridge_signal_handlers() != 0)
        return 1;

    libusb_context *ctx = NULL;
    libusb_device_handle *h = NULL;
    unsigned char resp[4096], ntb[64];
    int r;

    if (libusb_init(&ctx) != 0)
        return 1;

    h = open_sierra_mbim(ctx);   /* patch #1: PID-adaptive enumeration */
    if (!h) {
        printf("EM7455 nu a fost gă�sit\n");
        return 1;
    }

    r = libusb_claim_interface(h, IF_CTRL);
    printf("CLAIM IF12: %s\n", libusb_error_name(r));
    if (r != 0) goto done;

    r = libusb_claim_interface(h, IF_DATA);
    printf("CLAIM IF13: %s\n", libusb_error_name(r));
    if (r != 0) goto rel12;

    /* Sierra EM7455 / Linux-like initialization */
    libusb_set_interface_alt_setting(h, IF_DATA, 1);
    usleep(20000);
    libusb_set_interface_alt_setting(h, IF_DATA, 0);

    r = libusb_control_transfer(
        h, 0xA1, 0x80, 0, IF_CTRL,
        ntb, sizeof(ntb), 3000
    );
    printf("GET_NTB_PARAMETERS: %d\n", r);
    if (r < 0) goto cleanup;

    usleep(20000);
    libusb_set_interface_alt_setting(h, IF_DATA, 1);
    usleep(20000);

    /* OPEN TID 500 */
    unsigned char openmsg[16] = {0};
    put32(openmsg + 0, 1);
    put32(openmsg + 4, 16);
    put32(openmsg + 8, 500);
    put32(openmsg + 12, 4096);

    r = libusb_control_transfer(
        h, 0x21, 0x00, 0, IF_CTRL,
        openmsg, sizeof(openmsg), 3000
    );

    printf("MBIM_OPEN SEND: %d\n", r);
    if (r < 0) goto cleanup;

    r = wait_for(h, 0x80000001, 500, resp, sizeof(resp));
    if (r < 16 || le32(resp + 12) != 0) {
        printf("MBIM_OPEN NU A REUȃ�IT\n");
        goto cleanup;
    }

    printf("\n*** MBIM OPEN OK ***\n");
    cellular_milestone("MBIM OPEN complete");

    cellular_milestone("preflight begin");

    /* CID 2: Subscriber Ready */
    r = send_query(h, 2, 501, resp, sizeof(resp));
    if (r >= 52 && le32(resp + 40) == 0) {
        unsigned char *info = resp + 48;
        printf("Subscriber Ready: %u (%s)\n",
               le32(info), ready_name(le32(info)));
    }

    /* CID 9: Register State */
    r = send_query(h, 9, 502, resp, sizeof(resp));
    if (r >= 56 && le32(resp + 40) == 0) {
        unsigned char *info = resp + 48;
        printf("Network error : %u\n", le32(info + 0));
        printf("Register state: %u (%s)\n",
               le32(info + 4), reg_name(le32(info + 4)));
        printf("Register mode : %u\n", le32(info + 8));
        printf("Data classes  : 0x%08x\n", le32(info + 12));
    }

    /* CID 10: Packet Service */
    r = send_query(h, 10, 503, resp, sizeof(resp));
    if (r >= 76 && le32(resp + 40) == 0) {
        unsigned char *info = resp + 48;
        printf("Network error : %u\n", le32(info + 0));
        printf("Packet service: %u (%s)\n",
               le32(info + 4), packet_name(le32(info + 4)));
        printf("Data class    : 0x%08x\n", le32(info + 8));
        printf("Uplink        : %llu bit/s\n",
               (unsigned long long)le64(info + 12));
        printf("Downlink      : %llu bit/s\n",
               (unsigned long long)le64(info + 20));
    }

    /* CID 11: Signal State */
    r = send_query(h, 11, 504, resp, sizeof(resp));
    if (r >= 68 && le32(resp + 40) == 0) {
        unsigned char *info = resp + 48;
        printf("RSSI           : %u\n", le32(info + 0));
        printf("Error rate     : %u\n", le32(info + 4));
        printf("Signal interval: %u\n", le32(info + 8));
        printf("RSSI threshold : %u\n", le32(info + 12));
    }


    cellular_milestone("preflight complete");

    /*
     * ================================================================
     * CONNECT ACTIVATE - SESSION 0
     *
     * Cellular 2.5 APN AUTO:
     *  1) AccessString NULL / network default
     *  2) daca reteaua/modemul refuza -> fallback "broadband"
     *
     * IPv4 ramane neschimbat in aceasta versiune.
     * ================================================================
     */
    {
        static const unsigned char internet_uuid[16] = {
            0x7e,0x5e,0x2a,0x7e,
            0x4e,0x6f,
            0x72,0x72,
            0x73,0x6b,
            0x65,0x6e,0x7e,0x5e,0x2a,0x7e
        };

        int bearer_activated = 0;
        uint32_t activation_state = 0;
        const char *apn_result = "none";

        const char *preferred_env = getenv("CELLULAR_APN_PREFERRED");
        char preferred[101] = {0};

        if (preferred_env && preferred_env[0])
            snprintf(preferred, sizeof(preferred), "%s", preferred_env);

        cellular_milestone("CONNECT strategy begin");
        printf("\n============================================\n");
        printf(" CELLULAR APN AUTO 2.6\n");
        printf("============================================\n");

        /*
         * Daca helper-ul a invatat deja APN-ul pentru operatorul curent,
         * il incercam direct. Pentru TELEKOM.RO cache-ul este seed-uit
         * cu broadband pe baza bearer-ului activ demonstrat prin
         * AT+CGCONTRDP.
         *
         * Asta elimina discovery-ul lent la fiecare reconectare.
         */
        if (preferred[0]) {
            printf("Cached APN first: %s\n", preferred);

            bearer_activated = mbim_activate_session0_apn(
                h,
                preferred,
                700,
                resp,
                sizeof(resp),
                &activation_state,
                8
            );

            if (bearer_activated) {
                apn_result = preferred;
                printf("\n*** APN CACHE HIT: %s ***\n", preferred);
                cellular_milestone("bearer activated via cached APN");
            } else {
                printf("\n*** CACHED APN FAILED: %s ***\n", preferred);

                mbim_deactivate_session0_quiet(
                    h,
                    740,
                    resp,
                    sizeof(resp)
                );

                sleep(1);
                activation_state = 0;
            }
        }

        /*
         * Operator necunoscut sau cache invalid:
         * incercam network-default o singura data, cu timeout redus.
         */
        if (!bearer_activated) {
            printf("Discovery: network default (NULL APN)\n");

            bearer_activated = mbim_activate_session0_apn(
                h,
                "",
                750,
                resp,
                sizeof(resp),
                &activation_state,
                8
            );

            if (bearer_activated) {
                apn_result = "network-default";
                printf("\n*** APN DISCOVERY: NETWORK DEFAULT OK ***\n");
                cellular_milestone("bearer activated via network default");
            } else {
                printf("\n*** APN DISCOVERY: NETWORK DEFAULT FAILED ***\n");

                mbim_deactivate_session0_quiet(
                    h,
                    790,
                    resp,
                    sizeof(resp)
                );

                sleep(1);
                activation_state = 0;
            }
        }

        /*
         * Fallback universal deja validat pe acest modem.
         * Nu il repetam daca tocmai acesta a fost cache-ul esuat.
         */
        if (!bearer_activated &&
            strcasecmp(preferred, "broadband") != 0) {

            printf("Fallback: broadband\n");

            bearer_activated = mbim_activate_session0_apn(
                h,
                "broadband",
                800,
                resp,
                sizeof(resp),
                &activation_state,
                8
            );

            if (bearer_activated) {
                apn_result = "broadband";
                printf("\n*** APN FALLBACK: BROADBAND OK ***\n");
                cellular_milestone("bearer activated via broadband fallback");
            }
        }

        if (!bearer_activated)
            printf("\n*** APN AUTO: ALL ATTEMPTS FAILED ***\n");

        printf("APN strategy result: %s\n", apn_result);

        /*
         * ============================================================
         * IP CONFIGURATION QUERY
         * ============================================================
         */
        if (bearer_activated) {
            cellular_milestone("IP configuration query #1 begin");
            printf("\n============================================\n");
            printf(" MBIM IP CONFIGURATION\n");
            printf("============================================\n");

            /*
             * MBIM_IP_CONFIGURATION query:
             * fixed InformationBuffer = 60 bytes
             * numai SessionId trebuie setat; restul zero.
             */
            unsigned char ipq[108];
            memset(ipq, 0, sizeof(ipq));

            put32(ipq + 0,  3);
            put32(ipq + 4,  108);
            put32(ipq + 8,  730);

            put32(ipq + 12, 1);
            put32(ipq + 16, 0);

            memcpy(ipq + 20, basic_uuid, 16);

            put32(ipq + 36, 15);       /* IP_CONFIGURATION */
            put32(ipq + 40, 0);        /* QUERY */
            put32(ipq + 44, 60);

            /* ipq + 48: SessionId = 0 ȃ�i restul zero */

            r = libusb_control_transfer(
                h,
                0x21, 0x00, 0, IF_CTRL,
                ipq, sizeof(ipq), 5000
            );

            printf("IP CONFIG SEND: %d\n", r);

            if (r >= 0) {
                r = wait_for(
                    h,
                    0x80000003,
                    730,
                    resp,
                    sizeof(resp)
                );

                if (r >= 108) {
                    uint32_t status  = le32(resp + 40);
                    uint32_t infolen = le32(resp + 44);

                    printf("Command status : %u\n", status);
                    printf("Info length    : %u\n", infolen);

                    if (status == 0 && infolen >= 60) {
                        unsigned char *ip = resp + 48;

                        uint32_t session = le32(ip + 0);

                        uint32_t v4flags = le32(ip + 4);
                        uint32_t v6flags = le32(ip + 8);

                        uint32_t v4count = le32(ip + 12);
                        uint32_t v4off   = le32(ip + 16);

                        uint32_t v6count = le32(ip + 20);
                        uint32_t v6off   = le32(ip + 24);

                        uint32_t gw4off  = le32(ip + 28);
                        uint32_t gw6off  = le32(ip + 32);

                        uint32_t dns4count = le32(ip + 36);
                        uint32_t dns4off   = le32(ip + 40);

                        uint32_t dns6count = le32(ip + 44);
                        uint32_t dns6off   = le32(ip + 48);

                        uint32_t mtu4 = le32(ip + 52);
                        uint32_t mtu6 = le32(ip + 56);

                        printf("\n===== NEGOTIATED IP SETTINGS =====\n");
                        printf("Session ID : %u\n", session);
                        printf("IPv4 flags : 0x%08x\n", v4flags);
                        printf("IPv6 flags : 0x%08x\n", v6flags);

                        if ((v4flags & 0x1) &&
                            v4count > 0 &&
                            v4off != 0 &&
                            v4off + 8 <= infolen) {

                            unsigned char *e = ip + v4off;
                            uint32_t prefix = le32(e);

                            printf("IPv4       : %u.%u.%u.%u/%u\n",
                                   e[4], e[5], e[6], e[7], prefix);
                        } else {
                            printf("IPv4       : indisponibil\n");
                        }

                        if ((v4flags & 0x2) &&
                            gw4off != 0 &&
                            gw4off + 4 <= infolen) {

                            unsigned char *g = ip + gw4off;

                            printf("Gateway    : %u.%u.%u.%u\n",
                                   g[0], g[1], g[2], g[3]);
                        }

                        if ((v4flags & 0x4) &&
                            dns4count > 0 &&
                            dns4off != 0 &&
                            dns4off + (dns4count * 4) <= infolen) {

                            for (uint32_t i = 0; i < dns4count; i++) {
                                unsigned char *d = ip + dns4off + i * 4;

                                printf("DNS %-6u : %u.%u.%u.%u\n",
                                       i + 1,
                                       d[0], d[1], d[2], d[3]);
                            }
                        }

                        if (v4flags & 0x8)
                            printf("IPv4 MTU   : %u\n", mtu4);

                        printf("IPv6 count : %u\n", v6count);
                        printf("IPv6 offset: %u\n", v6off);
                        printf("IPv6 GW off: %u\n", gw6off);
                        printf("IPv6 DNS   : %u\n", dns6count);
                        printf("IPv6 DNSoff: %u\n", dns6off);
                        printf("IPv6 MTU   : %u\n", mtu6);

                        printf("\n*** IP CONFIGURATION REUSIT ***\n");
                        cellular_milestone("IP configuration query #1 complete");
                    }
                }
            }
        }

        cellular_milestone("bridge/IP configuration #2 begin");

        /*
         * ============================================================
         * REAL macOS UTUN <-> MBIM BRIDGE
         * ============================================================
         */
        if (bearer_activated) {

            printf("\n============================================\n");
            printf(" CREATE REAL macOS LTE INTERFACE\n");
            printf("============================================\n");

            /*
             * Citim din nou IP_CONFIGURATION, ca să� configură�m
             * interfaȃ�a utun cu valorile reale negociate.
             */
            unsigned char bq[108];
            memset(bq, 0, sizeof(bq));

            put32(bq + 0,  3);
            put32(bq + 4,  108);
            put32(bq + 8,  741);
            put32(bq + 12, 1);
            put32(bq + 16, 0);

            memcpy(bq + 20, basic_uuid, 16);

            put32(bq + 36, 15);   /* IP_CONFIGURATION */
            put32(bq + 40, 0);    /* QUERY */
            put32(bq + 44, 60);

            r = libusb_control_transfer(
                h,
                0x21, 0x00, 0, IF_CTRL,
                bq, sizeof(bq), 5000
            );

            if (r >= 0) {
                r = wait_for(
                    h,
                    0x80000003,
                    741,
                    resp,
                    sizeof(resp)
                );
            }

            if (r >= 108 &&
                le32(resp + 40) == 0) {

                unsigned char *ipcfg = resp + 48;

                uint32_t flags     = le32(ipcfg + 4);
                uint32_t v4count   = le32(ipcfg + 12);
                uint32_t v4off     = le32(ipcfg + 16);
                uint32_t gwoff     = le32(ipcfg + 28);
                uint32_t dnscount  = le32(ipcfg + 36);
                uint32_t dnsoff    = le32(ipcfg + 40);
                uint32_t mtu       = le32(ipcfg + 52);
                uint32_t infolen   = le32(resp + 44);

                if ((flags & 0x0f) == 0x0f &&
                    v4count > 0 &&
                    dnscount > 0 &&
                    v4off + 8 <= infolen &&
                    gwoff + 4 <= infolen &&
                    dnsoff + 4 <= infolen) {

                    unsigned char *v4e = ipcfg + v4off;
                    unsigned char *src = v4e + 4;
                    unsigned char *gw  = ipcfg + gwoff;
                    unsigned char *dns = ipcfg + dnsoff;

                    char srcs[32], gws[32], dnss[32], dns2s[32];

                    snprintf(srcs, sizeof(srcs),
                             "%u.%u.%u.%u",
                             src[0],src[1],src[2],src[3]);

                    snprintf(gws, sizeof(gws),
                             "%u.%u.%u.%u",
                             gw[0],gw[1],gw[2],gw[3]);

                    snprintf(dnss, sizeof(dnss),
                             "%u.%u.%u.%u",
                             dns[0],dns[1],dns[2],dns[3]);

                    if (dnscount > 1 &&
                        dnsoff + 8 <= infolen) {
                        unsigned char *dns2 = ipcfg + dnsoff + 4;

                        snprintf(dns2s, sizeof(dns2s),
                                 "%u.%u.%u.%u",
                                 dns2[0],dns2[1],dns2[2],dns2[3]);
                    } else {
                        snprintf(dns2s, sizeof(dns2s),
                                 "%s", dnss);
                    }

                    if (!mtu)
                        mtu = 1430;

                    char ifname[64];
                    int utun_fd = create_utun(
                        ifname,
                        sizeof(ifname)
                    );

                    if (utun_fd >= 0) {

                        printf("UTUN       : %s\n", ifname);
                        printf("IPv4       : %s\n", srcs);
                        printf("Peer/GW    : %s\n", gws);
                        printf("DNS test   : %s\n", dnss);
                        printf("MTU        : %u\n", mtu);

                        char cmd[512];

                        snprintf(
                            cmd, sizeof(cmd),
                            "/sbin/ifconfig %s inet %s %s mtu %u up",
                            ifname, srcs, gws, mtu
                        );

                        printf("\n$ %s\n", cmd);

                        int cfg = system(cmd);

                        if (cfg == 0) {

                            /*
                             * Nu schimbă�m default route.
                             * Numai DNS1 este trimis prin LTE.
                             */
                            /* patch #2: route policy via CELLULAR_ROUTE_MODE */
                            /* patch #13: standby 模式建链时【不】加路由——
                             * 链路常驻待命，由 bridge 循环按控制文件接管。
                             * 若建链瞬间 Wi-Fi 已断（控制文件=1），立即接管。 */
                            int rr = 0;
                            if (standby_enabled()) {
                                printf("[standby] 热备模式：链路已建立，"
                                       "初始状态=%s（路由/DNS 由 Wi-Fi "
                                       "状态控制文件驱动）\n",
                                       standby_read_control() ? "接管" : "让出");
                            } else if (build_route_add(cmd, sizeof(cmd), ifname)) {
                                printf("$ %s\n", cmd);
                                if (route_dryrun()) {
                                    printf("[route] DRY-RUN：已跳过执行"
                                           "（CELLULAR_ROUTE_DRYRUN=1）\n");
                                    rr = 0;
                                } else {
                                    rr = system(cmd);
                                    if (rr != 0)
                                        printf("[route] 路由添加返回非零(%d)\n", rr);
                                }
                            } else {
                                printf("[route] CELLULAR_ROUTE_MODE=%s：未改动路由表\n",
                                       route_mode());
                            }

                            if (rr == 0) {

                                /*
                                 * ===== 适配补丁 #4：DNS 发布策略 =====
                                 *
                                 * 原实现在此无条件调用 publish_lte_state()，
                                 * 通过 SCDynamicStoreAddTemporaryValue 把蜂窝
                                 * DNS 注入系统解析器。keep/none 模式下我们不改
                                 * 路由，此时再改系统 DNS 会干扰 Wi-Fi 正常解析。
                                 *
                                 * 因此：仅在 override / net: 模式下发布；
                                 * keep / none 模式下跳过，改为打印 DNS 供
                                 * 手动验证（如 dig @<dns> -b <utun>）。
                                 */
                                SCDynamicStoreRef lte_store = NULL;
                                int publish_required = dns_publish_enabled();
                                {
                                    if (publish_required) {
                                        lte_store = publish_lte_state(
                                            ifname, srcs, gws, dnss, dns2s);
                                    } else {
                                        printf("[dns] 不发布系统 DNS"
                                               "（CELLULAR_ROUTE_MODE=%s, "
                                               "CELLULAR_PUBLISH_DNS 未强制开启）\n",
                                               route_mode());
                                        printf("[dns] 蜂窝 DNS1=%s DNS2=%s "
                                               "（如需走蜂窝解析：dig @%s，"
                                               "或设 CELLULAR_PUBLISH_DNS=1）\n",
                                               dnss, dns2s, dnss);
                                    }
                                }

                                if (publish_required && !lte_store) {
                                    fprintf(stderr,
                                            "ATENȃ�IE: DNS LTE nu a fost publicat.\n");
                                }

                                /*
                                 * Explicit NTB16 + input buffer.
                                 */
                                libusb_control_transfer(
                                    h,
                                    0x21,
                                    0x84,
                                    0,
                                    IF_CTRL,
                                    NULL,
                                    0,
                                    3000
                                );

                                unsigned char insz[4] = {
                                    0x00,0x40,0x00,0x00
                                };

                                libusb_control_transfer(
                                    h,
                                    0x21,
                                    0x86,
                                    0,
                                    IF_CTRL,
                                    insz,
                                    sizeof(insz),
                                    3000
                                );

                                struct bridge_ctx bc;
                                memset(&bc, 0, sizeof(bc));

                                bc.h = h;
                                bc.utun_fd = utun_fd;

                                pthread_t tx_thread;
                                pthread_t rx_thread;

                                bridge_stop = 0;

                                if (install_bridge_signal_handlers() != 0) {
                                    fprintf(stderr,
                                            "Nu pot instala signal handlers\n");
                                    close(utun_fd);
                                    goto cleanup;
                                }

                                int txok = pthread_create(
                                    &tx_thread,
                                    NULL,
                                    utun_to_mbim,
                                    &bc
                                );

                                int rxok = pthread_create(
                                    &rx_thread,
                                    NULL,
                                    mbim_to_utun,
                                    &bc
                                );

                                if (txok == 0 &&
                                    rxok == 0) {

                                    printf("\n");
                                    printf("***********************************************\n");
                                    printf("* LTE UTUN BRIDGE ESTE ACTIV                  *\n");
                                    printf("* Interface: %-31s*\n", ifname);
                                    printf("***********************************************\n");
                                    cellular_milestone("utun + routes ready");

                                    printf("\nÃ�n TERMINALUL 2 rulează�:\n\n");
                                    printf("route -n get 1.1.1.1 | grep interface\n");
                                    printf("scutil --dns | head -60\n");
                                    printf("dig example.com A +short\n");
                                    printf("curl -4 -I https://example.com\n");
                                    printf("\nDacă� merg, poȃ�i testa ȃ�i Safari.\n");
                                    printf("Pentru oprire revino aici ȃ�i apasă� Ctrl-C.\n\n");

                                    /*
                                     * ===== 适配补丁 #13：standby 轮询循环 =====
                                     *
                                     * 非 standby 模式：与上游一致，1 秒空转。
                                     * standby 模式：250ms 读一次控制文件
                                     * （由 root Helper 的 NWPathMonitor 事件
                                     * 驱动写入），状态翻转时立即接管/让出。
                                     * 250ms << Wi-Fi 断开本身的检测耗时，
                                     * 不构成额外延迟。
                                     */
                                    int sb_active = 0;

                                    if (standby_enabled()) {
                                        sb_active = standby_read_control();
                                        if (sb_active)
                                            standby_takeover(ifname, srcs,
                                                             gws, dnss,
                                                             dns2s,
                                                             &lte_store);
                                    }

                                    while (!bridge_stop) {
                                        if (standby_enabled()) {
                                            int want = standby_read_control();
                                            if (want && !sb_active) {
                                                standby_takeover(ifname, srcs,
                                                                 gws, dnss,
                                                                 dns2s,
                                                                 &lte_store);
                                                sb_active = 1;
                                            } else if (!want && sb_active) {
                                                standby_release(ifname,
                                                                &lte_store);
                                                sb_active = 0;
                                            }
                                        }
                                        usleep(standby_enabled()
                                               ? 250000 : 1000000);
                                    }

                                    bridge_stop = 1;

                                    pthread_join(
                                        tx_thread,
                                        NULL
                                    );

                                    pthread_join(
                                        rx_thread,
                                        NULL
                                    );

                                    printf("\nBridge oprit.\n");
                                    printf("TX packets: %llu\n",
                                           bc.tx_packets);
                                    printf("RX packets: %llu\n",
                                           bc.rx_packets);

                                } else {
                                    fprintf(stderr,
                                            "pthread_create a eȃ�uat\n");

                                    bridge_stop = 1;

                                    if (txok == 0)
                                        pthread_join(
                                            tx_thread, NULL);

                                    if (rxok == 0)
                                        pthread_join(
                                            rx_thread, NULL);
                                }

                                /*
                                 * Eliberarea sesiunii ȃ�terge valorile
                                 * temporare SystemConfiguration.
                                 */
                                if (lte_store) {
                                    CFRelease(lte_store);
                                    lte_store = NULL;
                                    printf("DNS/SystemConfiguration LTE eliminat.\n");
                                }

                                /*
                                 * Elimină�m numai rutele /1 create de noi.
                                 * Default route original nu a fost modificat.
                                 */
                                /* patch #2: 按同一策略清理路由 */
                                if (build_route_del(cmd, sizeof(cmd), ifname)) {
                                    if (!route_dryrun()) {
                                        system(cmd);
                                        printf("Rutele LTE eliminate.\n");
                                    } else {
                                        printf("[route] DRY-RUN：跳过路由清理 $ %s\n", cmd);
                                    }
                                }

                                printf("Rutele LTE eliminate.\n");

                            } else {
                                printf("Nu am putut adă�uga ruta de test.\n");
                            }
                        } else {
                            printf("Nu am putut configura utun.\n");
                        }

                        close(utun_fd);

                        printf("UTUN închis.\n");
                    }
                }
            }
        }


        /*
         * ============================================================
         * DEACTIVATE SESSION 0
         * Testul nu lasă� bearer-ul OS activ după� terminare.
         * ============================================================
         */
        if (bearer_activated) {
            printf("\n============================================\n");
            printf(" DEACTIVATE SESSION 0\n");
            printf("============================================\n");

            unsigned char deact[108];
            memset(deact, 0, sizeof(deact));

            put32(deact + 0,  3);
            put32(deact + 4,  108);
            put32(deact + 8,  790);

            put32(deact + 12, 1);
            put32(deact + 16, 0);

            memcpy(deact + 20, basic_uuid, 16);

            put32(deact + 36, 12);      /* CONNECT */
            put32(deact + 40, 1);       /* SET */
            put32(deact + 44, 60);      /* fixed connect info */

            unsigned char *di = deact + 48;

            put32(di + 0,  0);          /* Session 0 */
            put32(di + 4,  0);          /* DEACTIVATE */

            put32(di + 32, 0);          /* Compression NONE */
            put32(di + 36, 0);          /* Auth NONE */
            put32(di + 40, 1);          /* IPv4 */
            memcpy(di + 44, internet_uuid, 16);

            r = libusb_control_transfer(
                h,
                0x21, 0x00, 0, IF_CTRL,
                deact, sizeof(deact), 5000
            );

            printf("DEACTIVATE SEND: %d\n", r);

            if (r >= 0) {
                r = wait_for(
                    h,
                    0x80000003,
                    790,
                    resp,
                    sizeof(resp)
                );

                if (r >= 84) {
                    printf("Command status  : %u\n", le32(resp + 40));

                    if (le32(resp + 40) == 0) {
                        unsigned char *info = resp + 48;

                        printf("Activation state: %u\n",
                               le32(info + 4));
                        printf("Network error   : %u\n",
                               le32(info + 32));

                        printf("*** SESSION 0 DEACTIVATED ***\n");
                    }
                }
            }
        }
    }

    /* CLOSE TID 599 */
    unsigned char closemsg[12] = {0};
    put32(closemsg + 0, 2);
    put32(closemsg + 4, 12);
    put32(closemsg + 8, 599);

    printf("\n===== MBIM_CLOSE =====\n");

    r = libusb_control_transfer(
        h, 0x21, 0x00, 0, IF_CTRL,
        closemsg, sizeof(closemsg), 3000
    );

    printf("CLOSE SEND: %d\n", r);

    if (r >= 0) {
        r = wait_for(h, 0x80000002, 599, resp, sizeof(resp));
        if (r >= 16)
            printf("*** MBIM CLOSE OK, status=%u ***\n",
                   le32(resp + 12));
    }

cleanup:
    libusb_set_interface_alt_setting(h, IF_DATA, 0);
    libusb_release_interface(h, IF_DATA);

rel12:
    libusb_release_interface(h, IF_CTRL);

done:
    libusb_close(h);
    libusb_exit(ctx);
    return 0;
}
