/*
 * em74xx_sms.c - EM7430 短信读写工具（用户态，复用 AT 口）
 *
 * 复用 em7455_status.c 已验证的 AT 口（IF3 / EP OUT 0x03 / EP IN 0x84）
 * 与 open_modem() 不变式。本工具是【只读 + 发送 + 删除】，不会改动
 * 模组的 USB 组合 / 固件 / 网络配置。
 *
 * 子命令：
 *   em74xx_sms list              # 列出全部短信，输出 JSON 数组
 *   em74xx_sms read <index>      # 读单条，输出 JSON
 *   em74xx_sms send <号码> <文本>  # 发送（PDU 模式 UCS-2）
 *   em74xx_sms delete <index>    # 删除单条（AT+CMGD）
 *   em74xx_sms delete-all       # 删除全部（AT+CMGD=1,4，一次清空 SIM）
 *   em74xx_sms unread           # 只列未读（供 Helper 轮询新消息）
 *
 * 输出约定（与 em74xx_status 一致，Helper 逐行解析）：
 *   list/unread 输出 JSON 数组，字段：
 *       { "index":1, "status":"REC READ", "sender":"1065596...",
 *         "ts":"26/12/09,09:25:24+32", "text":"<解码后的正文>" }
 *   read 输出单条 JSON 对象（同上）；出错输出 {"error":"..."} 且退出码非 0。
 *   send/delete 输出 { "ok":true } 或 { "ok":false,"error":"..." }。
 *
 * 文本一律要在本工具内完成 PDU 编解码：
 *   - 读：模组即使设文本模式，对中文仍回 UCS-2 hex。这里始终按 UCS-2
 *     BE 把 hex 解成 UTF-8。若 hex 无法解码（纯 ASCII 短信），则按
 *     Latin-1/ASCII 直解。
 *   - 发：走 PDU 模式（AT+CMGF=0），构造 SMSC=00、TPDU(PDU type 0x01
 *     SMS-SUBMIT、MR=0, DA=国际号, DCS=0x08 UCS-2, UDL+UCS-2 BE payload)。
 *
 * 重要：与引擎（mbim_lte 用 IF12/13）不冲突——这是独立的 AT 口 IF3。
 *   但 em74xx_status / em74xx_operator 也用 IF3，故不能并发运行。
 *   Helper 里会把短信查询排在信号查询之外串行执行。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <ctype.h>
#include <time.h>
#include <libusb.h>

#include "atport_lock.h"

#define VID     0x1199
#define IFACE   3
#define EP_OUT  0x03
#define EP_IN   0x84

/* ---------------- 设备打开（与 em7455_status.c 同源） ---------------- */
static libusb_device_handle *open_modem(libusb_context *ctx)
{
    static const uint16_t known_pids[] = {
        0x9071, 0x9077, 0x9079, 0x901c, 0x901d, 0x9041, 0x9042,
    };
    const char *envpid;
    size_t k;
    libusb_device_handle *h;

    if ((envpid = getenv("CELLULAR_PID")) && *envpid) {
        long v = strtol(envpid, NULL, 0);
        if (v > 0 && v <= 0xffff) {
            h = libusb_open_device_with_vid_pid(ctx, VID, (uint16_t)v);
            if (h) return h;
        }
    }

    for (k = 0; k < sizeof(known_pids) / sizeof(known_pids[0]); k++) {
        h = libusb_open_device_with_vid_pid(ctx, VID, known_pids[k]);
        if (h) return h;
    }

    {
        libusb_device **list;
        ssize_t n, i;
        n = libusb_get_device_list(ctx, &list);
        for (i = 0; i < n; i++) {
            struct libusb_device_descriptor dd;
            if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
            if (dd.idVendor != VID) continue;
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

/* ---------------- AT 收发（带 drain，防残留报文） ---------------- */
static void drain(libusb_device_handle *h)
{
    unsigned char buf[2048];
    int got = 0;
    for (int round = 0; round < 32; round++) {
        int r = libusb_bulk_transfer(h, EP_IN, buf, sizeof(buf), &got, 60);
        if (r != 0) break;
        if (got <= 0) break;
    }
}

static int send_command_raw(libusb_device_handle *h, const char *cmd,
                            char *out, size_t outsz, int timeout,
                            int max_rounds)
{
    char wire[512];
    int sent = 0, r;

    if (out && outsz) out[0] = 0;

    snprintf(wire, sizeof(wire), "%s\r", cmd);
    drain(h);

    r = libusb_bulk_transfer(h, EP_OUT, (unsigned char *)wire,
                             (int)strlen(wire), &sent, 2500);
    if (r != 0) return r;

    if (!out || outsz == 0) return 0;

    size_t used = 0;
    for (int i = 0; i < max_rounds && used + 1 < outsz; i++) {
        unsigned char buf[2048];
        int got = 0;
        r = libusb_bulk_transfer(h, EP_IN, buf, sizeof(buf), &got, timeout);
        if (r == LIBUSB_ERROR_TIMEOUT) continue;
        if (r != 0) return r;
        if (got <= 0) continue;
        size_t cp = (size_t)got;
        if (cp > outsz - used - 1) cp = outsz - used - 1;
        memcpy(out + used, buf, cp);
        used += cp;
        out[used] = 0;
        if (strstr(out, "\r\nOK\r\n") || strstr(out, "\r\nERROR\r\n"))
            break;
    }
    return 0;
}

/* 普通 AT 命令：读到 OK/ERROR 为止，容忍多行 */
static int at_cmd(libusb_device_handle *h, const char *cmd,
                  char *out, size_t outsz)
{
    return send_command_raw(h, cmd, out, outsz, 300, 60);
}

/* ---------------- PDU / 文本编解码 ---------------- */

/* 把 printf 风格的 UTF-8 文本编码成 UCS-2(BE) 十六进制字符串。
 * 返回 hex 长度（字符数），hex 输出需 >= 4*len+1。 */
static int text_to_ucs2_hex(const char *utf8, char *hex, size_t hexsz)
{
    /* 简化：本机短信以中文为主，直接用系统范围的 UCS-2 编码。
     * 这里自己实现 UTF-8 -> 码点 -> UCS-2(含代理对)。 */
    const unsigned char *p = (const unsigned char *)utf8;
    size_t n = 0;

    while (*p) {
        uint32_t cp = 0;
        int len = 0;

        if ((*p & 0x80) == 0) { cp = *p; len = 1; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; len = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; len = 3; }
        else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; len = 4; }
        else { p++; continue; }

        if (p + len > (const unsigned char *)utf8 + strlen(utf8)) break;
        for (int i = 1; i < len; i++)
            cp = (cp << 6) | (p[i] & 0x3F);
        p += len;

        /* 转 UTF-16 码元（处理 BMP 外代理对） */
        if (cp < 0x10000) {
            if (n + 4 >= hexsz) break;
            n += snprintf(hex + n, hexsz - n, "%04X", (unsigned)cp);
        } else {
            cp -= 0x10000;
            uint16_t hi = 0xD800 | (cp >> 10);
            uint16_t lo = 0xDC00 | (cp & 0x3FF);
            if (n + 8 >= hexsz) break;
            n += snprintf(hex + n, hexsz - n, "%04X%04X", hi, lo);
        }
    }
    hex[n] = 0;
    return (int)n;
}

/* 把 UCS-2(BE) 十六进制字符串解码成 UTF-8 文本。
 * 输入 hex 可含空格/回车，全部忽略。 */
static void ucs2_hex_to_text(const char *hex, char *text, size_t textsz)
{
    unsigned char be[512];
    size_t nb = 0;
    const char *q = hex;
    int hi = -1;

    while (*q && nb < sizeof(be) - 1) {
        char c = *q++;
        int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else continue;

        if (hi < 0) { hi = v; }
        else { be[nb++] = (unsigned char)((hi << 4) | v); hi = -1; }
    }

    /* 尝试 UTF-16BE 解码（覆盖中文/emoji） */
    /* 用临时宽字符转换：直接按码元重组做 UTF-8 写出 */
    size_t out = 0;
    for (size_t i = 0; i + 1 < nb && out + 4 < textsz; i += 2) {
        uint16_t u = (uint16_t)((be[i] << 8) | be[i + 1]);
        uint32_t cp = u;
        /* 代理对 */
        if (u >= 0xD800 && u <= 0xDBFF && i + 3 < nb) {
            uint16_t lo = (uint16_t)((be[i + 2] << 8) | be[i + 3]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
        }
        /* 写到 UTF-8 */
        if (cp < 0x80) text[out++] = (char)cp;
        else if (cp < 0x800) {
            text[out++] = (char)(0xC0 | (cp >> 6));
            text[out++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            text[out++] = (char)(0xE0 | (cp >> 12));
            text[out++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            text[out++] = (char)(0x80 | (cp & 0x3F));
        } else {
            text[out++] = (char)(0xF0 | (cp >> 18));
            text[out++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            text[out++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            text[out++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    text[out] = 0;
}

/* 判断字符串是否为纯 hex（用于区分 UCS-2 编码正文与 ASCII 明文） */
static int looks_like_ucs2_hex(const char *s)
{
    int hexcount = 0, total = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '\r' || *p == '\n' || *p == ' ' || *p == '\t') continue;
        total++;
        if (isxdigit((unsigned char)*p)) hexcount++;
    }
    if (total == 0) return 0;
    return hexcount == total;
}

/* JSON 转义一个 UTF-8 字符串 */
static void json_escape(const char *s, char *out, size_t outsz)
{
    size_t n = 0;
    for (const char *p = s; *p && n + 6 < outsz; p++) {
        unsigned char c = (unsigned char)*p;
        switch (c) {
            case '"':  out[n++]='\\'; out[n++]='"'; break;
            case '\\': out[n++]='\\'; out[n++]='\\'; break;
            case '\n': out[n++]='\\'; out[n++]='n'; break;
            case '\r': out[n++]='\\'; out[n++]='r'; break;
            case '\t': out[n++]='\\'; out[n++]='t'; break;
            default:
                if (c < 0x20) {
                    n += snprintf(out + n, outsz - n, "\\u%04x", c);
                } else {
                    out[n++] = (char)c;
                }
        }
    }
    out[n] = 0;
}

/* ---------------- 短信解析 ---------------- */

typedef struct {
    int index;
    char status[24];
    char sender[64];
    char ts[48];
    char text[2048];
} Sms;

/* 解析 +CMGL: / +CMGR: 头。
 * 实测格式（alpha 字段可能为空且省去引号，即 "sender",,"ts"）：
 *   +CMGL: 0,"REC READ","106893810138",,"26/07/09,08:07:24+32"
 * 稳健做法：收集该行所有引号字段，取 [0]=status [1]=sender [末]=ts。 */
static int parse_cmgr_header(const char *line, Sms *sms)
{
    const char *p = strchr(line, ':');
    if (!p) return 0;
    p++;

    sms->index = atoi(p);

    const char *qf[8];
    const char *qe[8];
    int n = 0;
    const char *q = p;

    while (n < 8) {
        const char *open = strchr(q, '"');
        if (!open) break;
        const char *close = strchr(open + 1, '"');
        if (!close) break;
        qf[n] = open + 1;
        qe[n] = close;
        n++;
        q = close + 1;
    }

    if (n < 3) return 0;

    const char *s = qf[0]; size_t slen = (size_t)(qe[0] - s);
    if (slen >= sizeof(sms->status)) slen = sizeof(sms->status) - 1;
    memcpy(sms->status, s, slen); sms->status[slen] = 0;

    s = qf[1]; size_t nlen = (size_t)(qe[1] - s);
    if (nlen >= sizeof(sms->sender)) nlen = sizeof(sms->sender) - 1;
    memcpy(sms->sender, s, nlen); sms->sender[nlen] = 0;

    s = qf[n - 1]; size_t tlen = (size_t)(qe[n - 1] - s);
    if (tlen >= sizeof(sms->ts)) tlen = sizeof(sms->ts) - 1;
    memcpy(sms->ts, s, tlen); sms->ts[tlen] = 0;

    return 1;
}

/* 判断一行是不是内容（非 +CMGL/+CMGR/OK/ERROR/空白） */
static int is_content_line(const char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    if (!*s) return 0;
    if (strncmp(s, "+CMGL:", 6) == 0) return 0;
    if (strncmp(s, "+CMGR:", 6) == 0) return 0;
    if (strncmp(s, "OK", 2) == 0 || strncmp(s, "ERROR", 5) == 0) return 0;
    return 1;
}

/* 把一条短信解码/输出为 JSON */
static void emit_sms_json(Sms *sms)
{
    char sender_j[256], text_j[4096];
    json_escape(sms->sender, sender_j, sizeof(sender_j));
    json_escape(sms->text, text_j, sizeof(text_j));
    printf("{\"index\":%d,\"status\":\"%s\",\"sender\":\"%s\",\"ts\":\"%s\",\"text\":\"%s\"}",
           sms->index, sms->status, sender_j, sms->ts, text_j);
}

/* 从 +CMGL 列表响应解析出全部短信，输出 JSON 数组（按 index 降序，最新在前） */
static int list_sms(libusb_device_handle *h, const char *filter)
{
    char resp[65536];
    char cmd[64];

    /* 文本模式，但中文会回 UCS-2 hex */
    at_cmd(h, "AT+CMGF=1", resp, sizeof(resp));

    snprintf(cmd, sizeof(cmd), "AT+CMGL=\"%s\"", filter);
    if (at_cmd(h, cmd, resp, sizeof(resp)) != 0) {
        printf("[{\"error\":\"AT+CMGL failed or timeout\"}]\n");
        return 1;
    }

    /* 先收集，再降序输出。SIM 容量最多几十条，用固定上限即可。 */
    static Sms buf[512];
    int count = 0;
    Sms cur;
    int have = 0;

    memset(&cur, 0, sizeof(cur));

    char *save = NULL;
    char *line = strtok_r(resp, "\r\n", &save);
    while (line) {
        if (strncmp(line, "+CMGL:", 6) == 0) {
            /* 收尾上一条 */
            if (have && cur.text[0] && count < 512) {
                buf[count++] = cur;
            }
            memset(&cur, 0, sizeof(cur));
            have = 0;
            if (parse_cmgr_header(line, &cur)) {
                have = 1;
            }
        } else if (have && is_content_line(line)) {
            if (looks_like_ucs2_hex(line) && strlen(line) >= 4) {
                ucs2_hex_to_text(line, cur.text, sizeof(cur.text));
            } else {
                size_t have_len = strlen(cur.text);
                if (have_len + strlen(line) + 1 < sizeof(cur.text)) {
                    strncat(cur.text, line, sizeof(cur.text) - have_len - 1);
                }
            }
        }
        line = strtok_r(NULL, "\r\n", &save);
    }
    if (have && cur.text[0] && count < 512) {
        buf[count++] = cur;
    }

    /* index 降序 = 最新在前 */
    for (int i = 0; i < count - 1; i++) {
        for (int j = i + 1; j < count; j++) {
            if (buf[j].index > buf[i].index) {
                Sms tmp = buf[i];
                buf[i] = buf[j];
                buf[j] = tmp;
            }
        }
    }

    printf("[");
    for (int i = 0; i < count; i++) {
        if (i) printf(",");
        emit_sms_json(&buf[i]);
    }
    printf("]\n");
    return 0;
}

/* 读单条 */
static int read_sms(libusb_device_handle *h, int index)
{
    char resp[8192];
    char cmd[32];

    at_cmd(h, "AT+CMGF=1", resp, sizeof(resp));
    snprintf(cmd, sizeof(cmd), "AT+CMGR=%d", index);

    if (at_cmd(h, cmd, resp, sizeof(resp)) != 0) {
        printf("{\"error\":\"AT+CMGR failed or timeout\"}\n");
        return 1;
    }

    Sms cur;
    memset(&cur, 0, sizeof(cur));
    int have = 0;
    char *save = NULL;
    char *line = strtok_r(resp, "\r\n", &save);

    while (line) {
        if (strncmp(line, "+CMGR:", 6) == 0) {
            memset(&cur, 0, sizeof(cur));
            have = parse_cmgr_header(line, &cur);
            /* +CMGR 响应头不带 index，用请求的 index 覆盖 */
            if (have) cur.index = index;
        } else if (have && is_content_line(line)) {
            if (looks_like_ucs2_hex(line) && strlen(line) >= 4) {
                ucs2_hex_to_text(line, cur.text, sizeof(cur.text));
            } else {
                size_t l = strlen(cur.text);
                if (l + strlen(line) + 1 < sizeof(cur.text))
                    strncat(cur.text, line, sizeof(cur.text) - l - 1);
            }
        }
        line = strtok_r(NULL, "\r\n", &save);
    }

    if (have && cur.text[0]) {
        emit_sms_json(&cur);
        printf("\n");
        return 0;
    }

    printf("{\"error\":\"no message body\"}\n");
    return 1;
}

/* 构建一条 submit 短消息的 PDU（不含 SMSC 长度字节前的任何东西）。
 * 返回 0 成功，并把：
 *   - pdu 写成完整 PDU 十六进制字符串（含 SMSC Len=00 打头）
 *   - *tpdu_octets 写成 AT+CMGS 需要的长度（TPDU 的 octet 数）
 *
 * 编码规则（3GPP TS 23.040 / 27.005）：
 *   SMSC Len = 00（用 SIM 默认 SMSC）
 *   TPDU: PDU type 0x01(SMS-SUBMIT, 无 TP-VP), MR 00,
 *         DA = 长度(数字个数, HEX) + ToA + BCD 半字节
 *         PID 00, DCS 08(UCS-2), UDL, UCS-2(BE) payload
 */
static int build_submit_pdu(const char *number, const char *text,
                            char *pdu, size_t pdusz, int *tpdu_octets)
{
    char ucs2[4096];
    int hexlen = text_to_ucs2_hex(text, ucs2, sizeof(ucs2));
    int udl = hexlen / 2;   /* UCS-2 字节数 = UDL */

    if (udl <= 0 || udl > 140) {
        printf("{\"ok\":false,\"error\":\"message too long or empty (UCS-2 %d bytes)\"}\n", udl);
        return 1;
    }

    /* 提取数字 + 判定国际号 */
    const char *digits = number;
    int intl = 0;
    if (*digits == '+') { intl = 1; digits++; }

    size_t ndigits = strlen(digits);
    if (ndigits == 0 || ndigits > 20) {
        printf("{\"ok\":false,\"error\":\"invalid destination number\"}\n");
        return 1;
    }
    for (size_t i = 0; i < ndigits; i++) {
        if (!isdigit((unsigned char)digits[i])) {
            printf("{\"ok\":false,\"error\":\"destination contains non-digit\"}\n");
            return 1;
        }
    }

    /* DA = length + ToA + BCD */
    char da_hex[128];
    size_t dp = 0;
    int toa = intl ? 0x91 : 0x81;               /* 国际 / 未知(国内) */
    dp += snprintf(da_hex + dp, sizeof(da_hex) - dp, "%02X", (unsigned)ndigits);
    dp += snprintf(da_hex + dp, sizeof(da_hex) - dp, "%02X", (unsigned)toa);
    for (size_t i = 0; i < ndigits; i += 2) {
        int lo = digits[i] - '0';
        int hi = (i + 1 < ndigits) ? (digits[i + 1] - '0') : 0xF;
        dp += snprintf(da_hex + dp, sizeof(da_hex) - dp, "%X%X", hi, lo);
    }

    size_t p = 0;
    p += snprintf(pdu + p, pdusz - p, "00");            /* SMSC Len */
    /*
     * PDU type = 0x01（SMS-SUBMIT，TP-VPF=00 无有效期字段，无 UDH，无 SRR）。
     * 注意：绝不能写成 0x11——0x11 的 bit3-4=10 表示"存在相对格式
     * 有效期 TP-VP"，但本 PDU 不含 TP-VP 字段，模组会判格式非法并
     * 拒绝发送（+CMS ERROR: 350）。
     */
    p += snprintf(pdu + p, pdusz - p, "01");            /* PDU type SMS-SUBMIT */
    p += snprintf(pdu + p, pdusz - p, "00");            /* MR */
    p += snprintf(pdu + p, pdusz - p, "%s", da_hex);    /* DA */
    p += snprintf(pdu + p, pdusz - p, "00");            /* PID */
    p += snprintf(pdu + p, pdusz - p, "08");            /* DCS UCS-2 */
    p += snprintf(pdu + p, pdusz - p, "%02X", udl);     /* UDL */
    p += snprintf(pdu + p, pdusz - p, "%s", ucs2);      /* UD */

    /* TPDU octet 数（不含 SMSC Len；DA = 长度字节 1 + ToA 1 + ceil(nd/2)） */
    *tpdu_octets =
        1 +                                                        /* PDU type */
        1 +                                                        /* MR */
        (1 + 1 + (int)((ndigits + 1) / 2)) +                       /* DA */
        1 +                                                        /* PID */
        1 +                                                        /* DCS */
        1 +                                                        /* UDL */
        udl;                                                       /* UD */

    return 0;
}

/* AT+CMGS 专用：发送命令并等待 '>' 提示符（不是 OK）。
 * 与 at_cmd 不同——at_cmd 会等到 OK/ERROR 才返回，而 CMGS 的
 * 第一阶段只回 '>'，必须立刻提交 PDU，否则模组超时报 +CMS ERROR: 350。 */
static int send_cmgs_and_expect_prompt(libusb_device_handle *h,
                                       const char *cmd, char *out, size_t outsz)
{
    char wire[512];
    int sent = 0, r;

    if (out && outsz) out[0] = 0;

    snprintf(wire, sizeof(wire), "%s\r", cmd);
    drain(h);

    r = libusb_bulk_transfer(h, EP_OUT, (unsigned char *)wire,
                             (int)strlen(wire), &sent, 2500);
    if (r != 0) return r;

    if (!out || outsz == 0) return 0;

    size_t used = 0;
    for (int i = 0; i < 40 && used + 1 < outsz; i++) {
        unsigned char buf[1024];
        int got = 0;
        r = libusb_bulk_transfer(h, EP_IN, buf, sizeof(buf), &got, 300);
        if (r == LIBUSB_ERROR_TIMEOUT) continue;
        if (r != 0) return r;
        if (got <= 0) continue;
        size_t cp = (size_t)got;
        if (cp > outsz - used - 1) cp = outsz - used - 1;
        memcpy(out + used, buf, cp);
        used += cp;
        out[used] = 0;
        /* 出现 '>' 即表示可以提交 PDU */
        if (strchr(out, '>')) return 0;
        /* 若提前报错则直接返回 */
        if (strstr(out, "ERROR") || strstr(out, "+CMS ERROR")) return 0;
    }
    return 0;
}

/* 发送：PDU 模式 + UCS-2 */
static int send_sms(libusb_device_handle *h, const char *number, const char *text)
{
    char resp[4096];
    char pdu[2048];
    int tpdu_octets = 0;

    if (build_submit_pdu(number, text, pdu, sizeof(pdu), &tpdu_octets) != 0) {
        return 1;
    }

    at_cmd(h, "AT+CMGF=0", resp, sizeof(resp));  /* PDU 模式 */

    char cmd[2048];
    snprintf(cmd, sizeof(cmd), "AT+CMGS=%d", tpdu_octets);

    /* 第一阶段：拿到 '>' 提示符 */
    resp[0] = 0;
    if (send_cmgs_and_expect_prompt(h, cmd, resp, sizeof(resp)) != 0) {
        printf("{\"ok\":false,\"error\":\"AT+CMGS prompt failed\"}\n");
        return 1;
    }
    if (strchr(resp, '>') == NULL) {
        printf("{\"ok\":false,\"error\":\"no '>' prompt\",\"resp\":\"%.120s\"}\n", resp);
        return 1;
    }

    /* 第二阶段：提交 PDU + Ctrl-Z（\x1a） */
    char final[4096];
    size_t fl = 0;
    fl += snprintf(final + fl, sizeof(final) - fl, "%s", pdu);
    final[fl++] = 0x1a;   /* Ctrl-Z，触发提交 */
    final[fl] = 0;

    int sent = 0;
    int r = libusb_bulk_transfer(h, EP_OUT, (unsigned char *)final,
                                 (int)fl, &sent, 5000);
    if (r != 0) {
        printf("{\"ok\":false,\"error\":\"PDU send failed (%d)\"}\n", r);
        return 1;
    }

    /* 等 +CMGS: 或 ERROR / +CMS ERROR */
    char result[4096];
    memset(result, 0, sizeof(result));
    size_t used = 0;
    int ok = 0;
    for (int i = 0; i < 120 && used + 1 < sizeof(result); i++) {
        unsigned char buf[1024];
        int got = 0;
        r = libusb_bulk_transfer(h, EP_IN, buf, sizeof(buf), &got, 500);
        if (r == LIBUSB_ERROR_TIMEOUT) continue;
        if (r != 0) break;
        if (got > 0) {
            size_t cp = (size_t)got;
            if (cp > sizeof(result) - used - 1) cp = sizeof(result) - used - 1;
            memcpy(result + used, buf, cp);
            used += cp;
            result[used] = 0;
            if (strstr(result, "+CMGS:")) { ok = 1; break; }
            if (strstr(result, "ERROR") || strstr(result, "+CMS ERROR")) break;
        }
    }

    if (ok) {
        printf("{\"ok\":true}\n");
        return 0;
    }
    printf("{\"ok\":false,\"error\":\"no +CMGS confirmation\",\"resp\":\"%.200s\"}\n", result);
    return 1;
}

/* 删除单条 */
static int delete_sms(libusb_device_handle *h, int index)
{
    char resp[2048];
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "AT+CMGD=%d", index);
    if (at_cmd(h, cmd, resp, sizeof(resp)) != 0) {
        printf("{\"ok\":false,\"error\":\"AT+CMGD failed\"}\n");
        return 1;
    }
    if (strstr(resp, "OK")) {
        printf("{\"ok\":true}\n");
        return 0;
    }
    printf("{\"ok\":false,\"error\":\"no OK\",\"resp\":\"%.120s\"}\n", resp);
    return 1;
}

/* 删除全部（AT+CMGD=1,4：从 index 1 起按"全部"模式删光）。
 * 相比逐条 delete，能规避删除过程中 index 重排导致漏删/误删的问题，
 * 用于"存本地后清卡"（一次清空全部插槽，释放 50/50 满存储）。 */
static int delete_all_sms(libusb_device_handle *h)
{
    char resp[2048];
    if (at_cmd(h, "AT+CMGD=1,4", resp, sizeof(resp)) != 0) {
        printf("{\"ok\":false,\"error\":\"AT+CMGD=1,4 failed\"}\n");
        return 1;
    }
    if (strstr(resp, "OK")) {
        printf("{\"ok\":true}\n");
        return 0;
    }
    printf("{\"ok\":false,\"error\":\"no OK\",\"resp\":\"%.120s\"}\n", resp);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr,
            "用法:\n"
            "  em74xx_sms list              列出全部短信(JSON)\n"
            "  em74xx_sms unread            只列未读(JSON)\n"
            "  em74xx_sms read <index>      读单条(JSON)\n"
            "  em74xx_sms send <号码> <文本>  发送短信\n"
            "  em74xx_sms delete <index>    删除单条\n"
            "  em74xx_sms delete-all       删除全部短信\n");
        return 2;
    }

    const char *sub = argv[1];

    /* 离线自测：不碰 USB，只校验 PDU 构造确定性 */
    if (strcmp(sub, "selftest") == 0) {
        char pdu[2048];
        int tpdu = 0;

        /* 用例 1：国际号，偶数位（"测试" = UCS-2 4D 6B 8B D5） */
        build_submit_pdu("+106893810138", "测试", pdu, sizeof(pdu), &tpdu);
        printf("T1 tpdu=%d pdu=%s\n", tpdu, pdu);

        /* 用例 2：国内号，奇数位 */
        build_submit_pdu("10010", "A", pdu, sizeof(pdu), &tpdu);
        printf("T2 tpdu=%d pdu=%s\n", tpdu, pdu);
        return 0;
    }

    libusb_context *ctx = NULL;
    libusb_device_handle *h = NULL;

    if (libusb_init(&ctx) != 0) {
        printf("{\"error\":\"libusb_init failed\"}\n");
        return 2;
    }

    h = open_modem(ctx);
    if (!h) {
        printf("{\"error\":\"modem not found\"}\n");
        libusb_exit(ctx);
        return 3;
    }

    /* AT 口 IF3 被 Helper 的 em74xx_status（每 2s）与本 App 的轮询/操作共用。
     * 先用全局 flock 串行化整个 AT 会话，避免并发 claim 得到 -3 访问冲突。 */
    int lockfd = atport_lock_acquire(15);
    if (lockfd < 0) {
        printf("{\"error\":\"cannot acquire AT port lock\"}\n");
        libusb_close(h);
        libusb_exit(ctx);
        return 4;
    }

    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    int r = -1;
    for (int attempt = 0; attempt < 20; attempt++) {
        r = libusb_claim_interface(h, IFACE);
        if (r == 0) break;
        if (attempt < 19) {
            int jitter = 150000 + (rand() % 150000);  /* 150~300ms */
            usleep(jitter);
        }
    }
    if (r != 0) {
        printf("{\"error\":\"claim IF3 failed (%d)\"}\n", r);
        atport_lock_release(lockfd);
        libusb_close(h);
        libusb_exit(ctx);
        return 4;
    }

    int ret = 0;

    if (strcmp(sub, "list") == 0) {
        ret = list_sms(h, "ALL");
    } else if (strcmp(sub, "unread") == 0) {
        ret = list_sms(h, "REC UNREAD");
    } else if (strcmp(sub, "read") == 0 && argc >= 3) {
        ret = read_sms(h, atoi(argv[2]));
    } else if (strcmp(sub, "send") == 0 && argc >= 4) {
        ret = send_sms(h, argv[2], argv[3]);
    } else if (strcmp(sub, "delete") == 0 && argc >= 3) {
        ret = delete_sms(h, atoi(argv[2]));
    } else if (strcmp(sub, "delete-all") == 0) {
        ret = delete_all_sms(h);
    } else {
        fprintf(stderr, "未知/缺参数的子命令: %s\n", sub);
        ret = 2;
    }

    libusb_release_interface(h, IFACE);
    libusb_close(h);
    libusb_exit(ctx);
    atport_lock_release(lockfd);
    return ret;
}