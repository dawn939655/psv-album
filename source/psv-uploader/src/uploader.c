/*
 * uploader.c —— PSV 截图相册上传器（独立 App，不进 SceShell）
 *
 * 为什么是 App 而不是插件：
 *   日志证明 SceShell 里 sceSysmoduleLoadModule(NET/HTTP/HTTPS) 全部失败
 *   （NET=0x8002D003, HTTP/HTTPS=0x80024804），在 SceShell 里做网络必然崩机。
 *   放到 App 进程里就一切正常（VitaShell/PKGj 都是这么干的）。
 *
 * 做什么：
 *   启动 → 扫 ux0:picture/SCREENSHOT → 把没传过的 png 传到飞书多维表格相册
 *        → 画个进度条 → 自动退出。
 *
 * 绝不：加载插件、hook 系统、改 ur0、影响开机。
 */

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/net/http.h>
#include <psp2/libssl.h>
#include <psp2/sysmodule.h>
#include <psp2/appmgr.h>
#include <psp2/display.h>

#include "defaultcfg.h"
#include "uifont.h"
#include <psp2/rtc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DATA_DIR    "ux0:data/snapsync"
#define CFG_PATH    DATA_DIR "/config.ini"
#define STATE_PATH  DATA_DIR "/state.txt"
#define LOG_PATH    DATA_DIR "/snapsync.log"
#define KNOWN_PATH  DATA_DIR "/known.txt"

#define MAX_SEEN     512
#define MAX_QUEUE    256
#define MAX_WATCH    4
#define MAX_PATH_LEN 256
#define SOCK_BUF     32768

/* ------------------------------------------------------------------ 配置 */

static struct {
    int  enabled;
    int  poll;
    int  upload_existing;
    int  max_kb;
    int  tls;                 /* 1 = https（走 SceHttp，需要机器上装 iTLS-Enso） */
    int  feishu;              /* 1 = 直接发飞书（本机 → open.feishu.cn） */
    int  bitable;             /* 1 = 写飞书多维表格（相册，不弹消息） */
    char app_id[64];
    char app_secret[96];
    char recv[128];           /* 接收者：邮箱 / open_id / chat_id */
    char recv_type[16];       /* email / open_id / chat_id */
    char bt_app[80];          /* 多维表格 app_token */
    char bt_table[80];        /* 多维表格 table_id */
    char host[64];
    int  port;
    char path[128];
    char token[80];
    char watch[MAX_WATCH][MAX_PATH_LEN];
    int  watch_n;
} cfg;

/* ------------------------------------------------------------------ 状态 */

typedef struct {
    char path[MAX_PATH_LEN];
    char fp[24];              /* 指纹：mtime+size */
} seen_t;

static seen_t g_seen[MAX_SEEN];
static int    g_seen_n = 0;

typedef struct {
    char path[MAX_PATH_LEN];
    int  tries;
} qitem_t;

static qitem_t g_queue[MAX_QUEUE];
static int     g_queue_n = 0;

static volatile int g_run = 1;
static int g_thread_id = -1;
static int g_baselined = 0;
static int g_state_existed = 0;
static int g_net_inited = 0;
static int g_net_failed = 0;

static char g_net_mem[0x100000] __attribute__((aligned(64)));

/* ------------------------------------------------------------------ 日志 */

static void logf_(const char *fmt, ...)
{
    char line[512];
    SceDateTime dt;
    int n = 0;

    sceRtcGetCurrentClockLocalTime(&dt);
    n = snprintf(line, sizeof(line), "[%02d:%02d:%02d] ",
                 dt.hour, dt.minute, dt.second);
    if (n < 0 || n >= (int)sizeof(line)) return;

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);

    SceUID fd = sceIoOpen(LOG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, line, (SceSize)strlen(line));
        sceIoWrite(fd, "\n", 1);
        sceIoClose(fd);
    }
}

/* ------------------------------------------------------------------ 小工具 */

static void trim(char *s)
{
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);

    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t' ||
                     s[n-1] == '\r' || s[n-1] == '\n')) {
        s[--n] = 0;
    }
}

static const char *file_base(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static int has_ext(const char *name, const char *ext)
{
    size_t ln = strlen(name), le = strlen(ext);
    if (ln <= le) return 0;
    const char *s = name + ln - le;
    for (size_t i = 0; i < le; i++) {
        char a = s[i], b = ext[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return 0;
    }
    return 1;
}

static int is_image(const char *name)
{
    return has_ext(name, ".jpg") || has_ext(name, ".jpeg") ||
           has_ext(name, ".png") || has_ext(name, ".bmp");
}

static const char *mime_of(const char *name)
{
    if (has_ext(name, ".png")) return "image/png";
    if (has_ext(name, ".bmp")) return "image/bmp";
    return "image/jpeg";
}

static void url_encode(const char *in, char *out, int outlen)
{
    static const char *hex = "0123456789ABCDEF";
    int o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o < outlen - 4; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = 0;
}

/* ------------------------------------------------------------------ 配置读取 */

static int parse_url(const char *url)
{
    const char *p = url;

    if (strncmp(p, "http://", 7) == 0) {
        p += 7;
        cfg.tls = 0;
    } else if (strncmp(p, "https://", 8) == 0) {
        p += 8;
        cfg.tls = 1;          /* 走 SceHttp + iTLS-Enso，*必须*先装那个补丁 */
    } else {
        logf_("config: url 必须以 http:// 或 https:// 开头");
        return -1;
    }

    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');

    cfg.port = cfg.tls ? 443 : 80;
    if (colon && (!slash || colon < slash)) {
        int hl = (int)(colon - p);
        if (hl <= 0 || hl >= (int)sizeof(cfg.host)) return -1;
        memcpy(cfg.host, p, hl);
        cfg.host[hl] = 0;
        cfg.port = atoi(colon + 1);
    } else {
        int hl = slash ? (int)(slash - p) : (int)strlen(p);
        if (hl <= 0 || hl >= (int)sizeof(cfg.host)) return -1;
        memcpy(cfg.host, p, hl);
        cfg.host[hl] = 0;
    }

    if (slash) {
        strncpy(cfg.path, slash, sizeof(cfg.path) - 1);
        cfg.path[sizeof(cfg.path) - 1] = 0;
    } else {
        strcpy(cfg.path, "/upload");
    strcpy(cfg.recv_type, "email");
    }
    return 0;
}

static void load_config(void)
{
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = 1;
    cfg.poll = 3;
    cfg.upload_existing = 0;
    cfg.max_kb = 4096;
    strcpy(cfg.path, "/upload");
    strcpy(cfg.recv_type, "email");
    strcpy(cfg.watch[0], "ux0:picture/SCREENSHOT");
    cfg.watch_n = 1;

    SceUID fd = sceIoOpen(CFG_PATH, SCE_O_RDONLY, 0);
    if (fd < 0) {
        logf_("config: 没找到 %s，用默认值（无 url，不会上传）", CFG_PATH);
        return;
    }

    char buf[1024];
    int  used = 0, r;
    char url[192] = {0};

    while ((r = sceIoRead(fd, buf + used, sizeof(buf) - used - 1)) > 0) {
        used += r;
        buf[used] = 0;

        char *line = buf;
        char *nl;
        while ((nl = strchr(line, '\n')) != NULL) {
            *nl = 0;
            trim(line);
            if (line[0] && line[0] != '#' && line[0] != ';' && line[0] != '[') {
                char *eq = strchr(line, '=');
                if (eq) {
                    *eq = 0;
                    char *k = line, *v = eq + 1;
                    trim(k); trim(v);
                    if      (!strcmp(k, "enabled"))         cfg.enabled = atoi(v);
                    else if (!strcmp(k, "poll_seconds"))    cfg.poll = atoi(v);
                    else if (!strcmp(k, "upload_existing")) cfg.upload_existing = atoi(v);
                    else if (!strcmp(k, "max_kb"))          cfg.max_kb = atoi(v);
                    else if (!strcmp(k, "token"))           { strncpy(cfg.token, v, sizeof(cfg.token)-1); }
                    else if (!strcmp(k, "url"))             { strncpy(url, v, sizeof(url)-1); }
                    else if (!strcmp(k, "mode"))            {
                        cfg.feishu  = !strcmp(v, "feishu");
                        cfg.bitable = !strcmp(v, "bitable");
                    }
                    else if (!strcmp(k, "bitable_app"))     { strncpy(cfg.bt_app, v, sizeof(cfg.bt_app)-1); }
                    else if (!strcmp(k, "bitable_table"))   { strncpy(cfg.bt_table, v, sizeof(cfg.bt_table)-1); }
                    else if (!strcmp(k, "app_id"))          { strncpy(cfg.app_id, v, sizeof(cfg.app_id)-1); }
                    else if (!strcmp(k, "app_secret"))      { strncpy(cfg.app_secret, v, sizeof(cfg.app_secret)-1); }
                    else if (!strcmp(k, "receive_id"))      { strncpy(cfg.recv, v, sizeof(cfg.recv)-1); }
                    else if (!strcmp(k, "receive_type"))    { strncpy(cfg.recv_type, v, sizeof(cfg.recv_type)-1); }
                    else if (!strcmp(k, "watch") && cfg.watch_n < MAX_WATCH) {
                        strncpy(cfg.watch[cfg.watch_n], v, MAX_PATH_LEN - 1);
                        cfg.watch_n++;
                    }
                }
            }
            line = nl + 1;
        }
        used = (int)strlen(line);
        memmove(buf, line, used + 1);
    }
    sceIoClose(fd);

    if (cfg.poll < 1)  cfg.poll = 1;
    if (cfg.poll > 60) cfg.poll = 60;

    /* config 里写了 watch= 就以它为准 */
    if (cfg.watch_n > 1) {
        /* 第一条是默认值，如果用户写了 watch 就整体替换 */
        int user_n = 0;
        char tmp[MAX_WATCH][MAX_PATH_LEN];
        SceUID fd2 = sceIoOpen(CFG_PATH, SCE_O_RDONLY, 0);
        if (fd2 >= 0) {
            char b2[1024];
            int u2 = 0, r2;
            while ((r2 = sceIoRead(fd2, b2 + u2, sizeof(b2) - u2 - 1)) > 0) {
                u2 += r2; b2[u2] = 0;
                char *l2 = b2, *n2;
                while ((n2 = strchr(l2, '\n')) != NULL) {
                    *n2 = 0; trim(l2);
                    if (!strncmp(l2, "watch", 5)) {
                        char *eq2 = strchr(l2, '=');
                        if (eq2 && user_n < MAX_WATCH) {
                            char *v2 = eq2 + 1; trim(v2);
                            if (*v2) { strncpy(tmp[user_n], v2, MAX_PATH_LEN - 1); tmp[user_n][MAX_PATH_LEN-1] = 0; user_n++; }
                        }
                    }
                    l2 = n2 + 1;
                }
                u2 = (int)strlen(l2);
                memmove(b2, l2, u2 + 1);
            }
            sceIoClose(fd2);
        }
        if (user_n > 0) {
            memset(cfg.watch, 0, sizeof(cfg.watch));
            for (int i = 0; i < user_n; i++) strcpy(cfg.watch[i], tmp[i]);
            cfg.watch_n = user_n;
        }
    }

    if (url[0]) parse_url(url);

    if (cfg.feishu) {
        logf_("config: enabled=%d poll=%ds 模式=飞书 app_id=%s 收件人=%s(%s) watch=%d 条",
              cfg.enabled, cfg.poll, cfg.app_id[0] ? "已填" : "空",
              cfg.recv, cfg.recv_type, cfg.watch_n);
    } else {
        logf_("config: enabled=%d poll=%ds url=%s://%s:%d%s token=%s watch=%d 条",
              cfg.enabled, cfg.poll, cfg.tls ? "https" : "http", cfg.host, cfg.port, cfg.path,
              cfg.token[0] ? "已设置" : "空", cfg.watch_n);
    }
}

/* ------------------------------------------------------------------ 指纹/状态 */

static void fp_of(SceIoStat *st, char *out, int outlen)
{
    snprintf(out, outlen, "%04d%02d%02d%02d%02d%02d-%u-%lld",
             st->st_mtime.year, st->st_mtime.month, st->st_mtime.day,
             st->st_mtime.hour, st->st_mtime.minute, st->st_mtime.second,
             st->st_attr, (long long)st->st_size);
}

static seen_t *seen_find(const char *path)
{
    for (int i = 0; i < g_seen_n; i++)
        if (!strcmp(g_seen[i].path, path)) return &g_seen[i];
    return NULL;
}

static void state_append(const char *path, const char *fp)
{
    SceUID fd = sceIoOpen(STATE_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd < 0) return;
    char line[MAX_PATH_LEN + 32];
    int n = snprintf(line, sizeof(line), "%s|%s\n", fp, path);
    if (n > 0) sceIoWrite(fd, line, (SceSize)n);
    sceIoClose(fd);
}

static void state_rewrite(void)
{
    SceUID fd = sceIoOpen(STATE_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return;
    for (int i = 0; i < g_seen_n; i++) {
        char line[MAX_PATH_LEN + 32];
        int n = snprintf(line, sizeof(line), "%s|%s\n", g_seen[i].fp, g_seen[i].path);
        if (n > 0) sceIoWrite(fd, line, (SceSize)n);
    }
    sceIoClose(fd);
}

static void state_mark(const char *path, const char *fp)
{
    seen_t *s = seen_find(path);
    if (s) {
        strncpy(s->fp, fp, sizeof(s->fp) - 1);
        s->fp[sizeof(s->fp) - 1] = 0;
    } else {
        if (g_seen_n >= MAX_SEEN) {
            /* 满了：丢掉一半旧的，重写文件 */
            int keep = MAX_SEEN / 2;
            memmove(g_seen, g_seen + (MAX_SEEN - keep), sizeof(seen_t) * keep);
            g_seen_n = keep;
            state_rewrite();
        }
        strncpy(g_seen[g_seen_n].path, path, MAX_PATH_LEN - 1);
        g_seen[g_seen_n].path[MAX_PATH_LEN - 1] = 0;
        strncpy(g_seen[g_seen_n].fp, fp, sizeof(g_seen[g_seen_n].fp) - 1);
        g_seen[g_seen_n].fp[sizeof(g_seen[g_seen_n].fp) - 1] = 0;
        g_seen_n++;
    }
    state_append(path, fp);
}

static void state_load(void)
{
    g_seen_n = 0;
    SceUID fd = sceIoOpen(STATE_PATH, SCE_O_RDONLY, 0);
    if (fd < 0) return;

    char buf[2048];
    int used = 0, r;
    while ((r = sceIoRead(fd, buf + used, sizeof(buf) - used - 1)) > 0) {
        used += r;
        buf[used] = 0;
        char *line = buf, *nl;
        while ((nl = strchr(line, '\n')) != NULL) {
            *nl = 0;
            char *bar = strchr(line, '|');
            if (bar && g_seen_n < MAX_SEEN) {
                *bar = 0;
                strncpy(g_seen[g_seen_n].fp, line, sizeof(g_seen[g_seen_n].fp) - 1);
                g_seen[g_seen_n].fp[sizeof(g_seen[g_seen_n].fp) - 1] = 0;
                strncpy(g_seen[g_seen_n].path, bar + 1, MAX_PATH_LEN - 1);
                g_seen[g_seen_n].path[MAX_PATH_LEN - 1] = 0;
                g_seen_n++;
            }
            line = nl + 1;
        }
        used = (int)strlen(line);
        memmove(buf, line, used + 1);
    }
    sceIoClose(fd);
    logf_("state: 载入 %d 条历史记录", g_seen_n);
}

/* ------------------------------------------------------------------ 队列 */

static void queue_push(const char *path)
{
    for (int i = 0; i < g_queue_n; i++)
        if (!strcmp(g_queue[i].path, path)) return;
    if (g_queue_n >= MAX_QUEUE) {
        memmove(g_queue, g_queue + 1, sizeof(qitem_t) * (MAX_QUEUE - 1));
        g_queue_n = MAX_QUEUE - 1;
    }
    strncpy(g_queue[g_queue_n].path, path, MAX_PATH_LEN - 1);
    g_queue[g_queue_n].path[MAX_PATH_LEN - 1] = 0;
    g_queue[g_queue_n].tries = 0;
    g_queue_n++;
}

static void queue_remove(int idx)
{
    if (idx < 0 || idx >= g_queue_n) return;
    memmove(g_queue + idx, g_queue + idx + 1, sizeof(qitem_t) * (g_queue_n - idx - 1));
    g_queue_n--;
}

/* ------------------------------------------------------------------ 网络 */

static int net_ready(void)
{
    int state = 0;
    /* SceNetCtl 在 SceShell 里不一定在，取不到状态就当“可用”，让 HTTP 自己报错 */
    if (sceNetCtlInetGetState(&state) < 0) return 1;
    return state == 3;   /* SCE_NETCTL_STATE_IPOBTAINED */
}

static int net_init(void)
{
    if (g_net_inited) return 0;
    if (g_net_failed) return -1;

    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);

    SceNetInitParam param;
    param.memory = g_net_mem;
    param.size   = sizeof(g_net_mem);
    param.flags  = 0;

    int r = sceNetInit(&param);
    if (r < 0) {
        /* 0x80410105 = 已经初始化过（SceShell 自己开的），可以直接用 */
        logf_("net: sceNetInit 返回 0x%08X，继续尝试", (unsigned)r);
    }
    r = sceNetCtlInit();
    if (r < 0) logf_("net: sceNetCtlInit 0x%08X（多半是已经开过了）", (unsigned)r);

    g_net_inited = 1;
    return 0;
}

static int send_all(int s, const char *buf, int len)
{
    int sent = 0;
    while (sent < len) {
        int r = sceNetSend(s, buf + sent, len - sent, 0);
        if (r <= 0) return -1;
        sent += r;
    }
    return 0;
}

/* ------------------------- https 路径（SceHttp） ------------------------- */

static int g_http_inited = 0;
static int g_http_failed = 0;

static int http_init(void)
{
    if (g_http_inited)  return 0;
    if (g_http_failed)  return -1;

    sceSysmoduleLoadModule(SCE_SYSMODULE_HTTP);
    sceSysmoduleLoadModule(SCE_SYSMODULE_HTTPS);
    sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);

    int r = sceSslInit(0x10000);
    if (r < 0) logf_("tls: sceSslInit 0x%08X（没装 iTLS-Enso 时这里通常就挂）", (unsigned)r);

    r = sceHttpInit(0x100000);
    if (r < 0) {
        logf_("tls: sceHttpInit 0x%08X", (unsigned)r);
        g_http_failed = 1;
        return -1;
    }
    g_http_inited = 1;
    return 0;
}

static int upload_one_tls(const char *file)
{
    SceIoStat st;
    if (sceIoGetstat(file, &st) < 0) return -1;
    if (st.st_size <= 0) return -1;
    if (cfg.max_kb > 0 && (long long)st.st_size > (long long)cfg.max_kb * 1024) {
        logf_("跳过 %s：%lld 字节超过 max_kb", file_base(file), (long long)st.st_size);
        return -2;
    }
    if (st.st_size > 8 * 1024 * 1024) {
        logf_("跳过 %s：超过 8MB，内存放不下", file_base(file));
        return -2;
    }
    if (http_init() < 0) return -1;

    char *body = (char *)malloc((size_t)st.st_size);
    if (!body) { logf_("tls: 内存不够，%lld 字节", (long long)st.st_size); return -1; }

    SceUID fd = sceIoOpen(file, SCE_O_RDONLY, 0);
    if (fd < 0) { free(body); return -1; }
    int rd = sceIoRead(fd, body, (unsigned int)st.st_size);
    sceIoClose(fd);
    if (rd <= 0) { free(body); return -1; }

    char qname[400];
    url_encode(file_base(file), qname, sizeof(qname));

    char base[192], pathq[512];
    if (cfg.port == 443) snprintf(base, sizeof(base), "https://%s", cfg.host);
    else                 snprintf(base, sizeof(base), "https://%s:%d", cfg.host, cfg.port);
    snprintf(pathq, sizeof(pathq), "%s?n=%s", cfg.path, qname);

    int tmpl = -1, conn = -1, req = -1, rc = -1;

    tmpl = sceHttpCreateTemplate("snapsync/1.1", SCE_HTTP_VERSION_1_1, 1);
    if (tmpl < 0) { logf_("tls: 建模板失败 0x%08X", (unsigned)tmpl); goto out; }
    sceHttpSetConnectTimeOut(tmpl,  8 * 1000 * 1000);
    sceHttpSetSendTimeOut   (tmpl, 20 * 1000 * 1000);
    sceHttpSetRecvTimeOut   (tmpl, 20 * 1000 * 1000);

    conn = sceHttpCreateConnectionWithURL(tmpl, base, 0);
    if (conn < 0) { logf_("tls: 建连接失败 0x%08X", (unsigned)conn); goto out; }

    req = sceHttpCreateRequest(conn, SCE_HTTP_METHOD_POST, pathq, (unsigned long long)rd);
    if (req < 0) { logf_("tls: 建请求失败 0x%08X", (unsigned)req); goto out; }

    sceHttpAddRequestHeader(req, "X-Token", cfg.token, SCE_HTTP_HEADER_ADD);
    sceHttpAddRequestHeader(req, "Content-Type", mime_of(file), SCE_HTTP_HEADER_ADD);

    if (sceHttpSendRequest(req, body, (unsigned int)rd) < 0) {
        logf_("tls: 发送失败（多为 iTLS-Enso 没装、或当时没网）");
        goto out;
    }

    int status = 0;
    if (sceHttpGetStatusCode(req, &status) < 0) status = -1;

    if (status == 200) {
        logf_("上传成功 %s", file_base(file));
        rc = 0;
    } else {
        logf_("上传失败 %s -> HTTP %d", file_base(file), status);
    }

out:
    if (req  >= 0) sceHttpDeleteRequest(req);
    if (conn >= 0) sceHttpDeleteConnection(conn);
    if (tmpl >= 0) sceHttpDeleteTemplate(tmpl);
    free(body);
    return rc;
}

/* 返回 0 成功，负值失败（http:// 走裸 socket，https:// 走 SceHttp） */
static int upload_one_raw(const char *file)
{
    SceIoStat st;
    if (sceIoGetstat(file, &st) < 0) return -1;
    if (st.st_size <= 0) return -1;
    if (cfg.max_kb > 0 && (long long)st.st_size > (long long)cfg.max_kb * 1024) {
        logf_("跳过 %s：%lld 字节超过 max_kb", file_base(file), (long long)st.st_size);
        return -2;    /* 不再重试 */
    }

    int fd = sceIoOpen(file, SCE_O_RDONLY, 0);
    if (fd < 0) return -1;

    char qname[400];
    url_encode(file_base(file), qname, sizeof(qname));

    char hdr[768];
    int hlen = snprintf(hdr, sizeof(hdr),
        "POST %s?n=%s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "User-Agent: snapsync/1.0\r\n"
        "X-Token: %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %lld\r\n"
        "Connection: close\r\n"
        "\r\n",
        cfg.path, qname, cfg.host, cfg.token, mime_of(file), (long long)st.st_size);
    if (hlen <= 0) { sceIoClose(fd); return -1; }

    int s = sceNetSocket("snapsync", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
    if (s < 0) { sceIoClose(fd); return -1; }

    SceNetSockaddrIn addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = SCE_NET_AF_INET;
    addr.sin_port   = sceNetHtons((unsigned short)cfg.port);
    if (sceNetInetPton(SCE_NET_AF_INET, cfg.host, &addr.sin_addr) != 1) {
        sceNetSocketClose(s); sceIoClose(fd);
        return -1;
    }

    if (sceNetConnect(s, (SceNetSockaddr *)&addr, sizeof(addr)) < 0) {
        sceNetSocketClose(s); sceIoClose(fd);
        return -1;
    }

    int bad = 0;
    if (send_all(s, hdr, hlen) < 0) bad = 1;

    static char buf[SOCK_BUF];
    while (!bad) {
        int r = sceIoRead(fd, buf, sizeof(buf));
        if (r < 0) { bad = 1; break; }
        if (r == 0) break;
        if (send_all(s, buf, r) < 0) { bad = 1; break; }
    }
    sceIoClose(fd);

    char resp[128];
    int got = 0;
    if (!bad) {
        got = sceNetRecv(s, resp, sizeof(resp) - 1, 0);
        if (got > 0) resp[got] = 0;
    }
    sceNetSocketClose(s);

    if (bad) return -1;
    if (got <= 0) return -1;
    if (strncmp(resp, "HTTP/1.", 7) == 0 && strstr(resp, " 200")) {
        logf_("上传成功 %s", file_base(file));
        return 0;
    }
    logf_("上传失败 %s -> %s", file_base(file), resp);
    return -1;
}

/* --------------------- 飞书直连（PSV → open.feishu.cn） --------------------- */
/* 三步：取 token → 传图拿 image_key → 发一条图片消息给指定收件人 */

#define FS_HOST "open.feishu.cn"

static int g_tmpl = -1;
static int g_conn = -1;

static void http_drop(void)
{
    if (g_conn >= 0) { sceHttpDeleteConnection(g_conn); g_conn = -1; }
    if (g_tmpl >= 0) { sceHttpDeleteTemplate(g_tmpl); g_tmpl = -1; }
}

/* 复用一条模板/连接：PSV 上频繁新建连接做 TLS 握手会返回 0x80431075(SSL) */
static int http_conn_ready(void)
{
    if (g_tmpl < 0) {
        g_tmpl = sceHttpCreateTemplate("snapsync/1.4", SCE_HTTP_VERSION_1_1, 1);
        if (g_tmpl < 0) { logf_("fs: 建模板失败 0x%08X", (unsigned)g_tmpl); g_tmpl = -1; return -1; }
        /* 必须设超时：复用连接时若对端已断开，不设超时会一直卡住不返回 */
        sceHttpSetConnectTimeOut(g_tmpl,  8 * 1000 * 1000);
        sceHttpSetSendTimeOut   (g_tmpl, 20 * 1000 * 1000);
        sceHttpSetRecvTimeOut   (g_tmpl, 20 * 1000 * 1000);
    }
    if (g_conn < 0) {
        g_conn = sceHttpCreateConnectionWithURL(g_tmpl, "https://" FS_HOST, 0);
        if (g_conn < 0) {
            logf_("fs: 建连接失败 0x%08X", (unsigned)g_conn);
            g_conn = -1;
            http_drop();
            return -1;
        }
    }
    return 0;
}

static int http_do(const char *method, const char *path, const char *ctype,
                   const char *auth, const char *body, int blen,
                   char *resp, int rsz)
{
    if (http_init() < 0) return -1;
    if (http_conn_ready() < 0) return -1;

    int req = -1, rc = -1;
    resp[0] = 0;

    req = sceHttpCreateRequest(g_conn,
            strcmp(method, "GET") == 0 ? SCE_HTTP_METHOD_GET : SCE_HTTP_METHOD_POST,
            path, blen > 0 ? (unsigned long long)blen : 0);
    if (req < 0) {
        logf_("fs: 建请求失败 0x%08X", (unsigned)req);
        http_drop();
        return -1;
    }

    if (ctype) sceHttpAddRequestHeader(req, "Content-Type", ctype, SCE_HTTP_HEADER_ADD);
    sceHttpAddRequestHeader(req, "Accept", "application/json", SCE_HTTP_HEADER_ADD);
    sceHttpAddRequestHeader(req, "User-Agent", "SnapSync/1.4 (PlayStation Vita)", SCE_HTTP_HEADER_ADD);
    if (auth)  sceHttpAddRequestHeader(req, "Authorization", auth, SCE_HTTP_HEADER_ADD);

    int sr = sceHttpSendRequest(req, blen > 0 ? (void *)body : NULL,
                               (unsigned int)(blen > 0 ? blen : 0));
    if (sr < 0) {
        logf_("fs: 发送失败 0x%08X（路径 %.90s）", (unsigned)sr, path);
        sceHttpDeleteRequest(req);
        http_drop();
        return -2;                    /* -2＝链路层失败，调用方可以重试 */
    }

    int total = 0;
    while (total < rsz - 1) {
        int n = sceHttpReadData(req, resp + total, rsz - 1 - total);
        if (n <= 0) break;
        total += n;
    }
    resp[total] = 0;
    rc = total > 0 ? 0 : -1;
    if (rc < 0) {
        logf_("fs: 响应为空（路径 %.90s）", path);
        http_drop();                  /* 连接可能已被对端关掉，下次重建 */
    }

    sceHttpDeleteRequest(req);
    return rc;
}


/* ---------------- 网络自检：把每一步的返回码都写进日志 ---------------- */
static void net_diag(void)
{
    SceNetCtlInfo info;

    int st = -1;
    int rs = sceNetCtlInetGetState(&st);
    logf_("diag: wifi状态=%d（0断开 1连接中 3已连接）rc=0x%08X", st, (unsigned)rs);

    memset(&info, 0, sizeof(info));
    int r = sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_IP_ADDRESS, &info);
    logf_("diag: IP=%s rc=0x%08X", r >= 0 ? info.ip_address : "取不到", (unsigned)r);

    memset(&info, 0, sizeof(info));
    r = sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_SSID, &info);
    logf_("diag: SSID=%s rc=0x%08X", r >= 0 ? info.ssid : "取不到", (unsigned)r);

    memset(&info, 0, sizeof(info));
    r = sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_PRIMARY_DNS, &info);
    logf_("diag: DNS服务器=%s rc=0x%08X", r >= 0 ? info.primary_dns : "取不到", (unsigned)r);

    memset(&info, 0, sizeof(info));
    r = sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_DEFAULT_ROUTE, &info);
    logf_("diag: 网关=%s rc=0x%08X", r >= 0 ? info.default_route : "取不到", (unsigned)r);

    SceNetResolverParam rp;
    memset(&rp, 0, sizeof(rp));
    int rid = sceNetResolverCreate("snapsync_res", &rp, 0);
    if (rid < 0) {
        logf_("diag: 建DNS解析器失败 0x%08X", (unsigned)rid);
        return;
    }

    SceNetInAddr addr;
    memset(&addr, 0, sizeof(addr));
    int dr = sceNetResolverStartNtoa(rid, FS_HOST, &addr, 5 * 1000 * 1000, 3, 0);
    if (dr < 0) {
        logf_("diag: 解析 %s 失败 0x%08X", FS_HOST, (unsigned)dr);
        sceNetResolverDestroy(rid);
        return;
    }
    unsigned int a = addr.s_addr;
    logf_("diag: 解析 %s -> %u.%u.%u.%u", FS_HOST,
          a & 0xFF, (a >> 8) & 0xFF, (a >> 16) & 0xFF, (a >> 24) & 0xFF);

    int sk = sceNetSocket("diag", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
    if (sk < 0) {
        logf_("diag: 建socket失败 0x%08X", (unsigned)sk);
    } else {
        SceNetSockaddrIn sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = SCE_NET_AF_INET;
        sa.sin_port   = sceNetHtons(443);
        sa.sin_addr   = addr;
        int cr = sceNetConnect(sk, (SceNetSockaddr *)&sa, sizeof(sa));
        logf_("diag: TCP连 443 %s rc=0x%08X", cr < 0 ? "失败" : "成功", (unsigned)cr);
        sceNetSocketClose(sk);
    }
    sceNetResolverDestroy(rid);
}


static int json_str(const char *json, const char *key, char *out, int outsz);
static void game_name_for(const char *file, char *out, int n);
static long long st_mtime_ms(SceIoStat *st);

/* ---------------- token 只取一次（原来每张都取，白白慢 1.5 秒） ---------------- */
static char g_tok[512];

static int ensure_token(void)
{
    if (g_tok[0]) return 0;

    char body[512], resp[1024];
    snprintf(body, sizeof(body), "{\"app_id\":\"%s\",\"app_secret\":\"%s\"}",
             cfg.app_id, cfg.app_secret);
    if (cfg.app_id[0] == 0 || cfg.app_secret[0] == 0) return -1;
    if (http_do("POST", "/open-apis/auth/v3/tenant_access_token/internal",
                "application/json; charset=utf-8", NULL,
                body, (int)strlen(body), resp, sizeof(resp)) < 0) return -1;

    char tok[512] = {0};
    if (json_str(resp, "tenant_access_token", tok, sizeof(tok)) < 0) {
        char msg[128] = {0};
        json_str(resp, "msg", msg, sizeof(msg));
        logf_("取 token 失败：%s", msg[0] ? msg : resp);
        return -1;
    }
    strncpy(g_tok, tok, sizeof(g_tok) - 1);
    logf_("token 已取到（长度 %d）", (int)strlen(g_tok));
    return 0;
}

/* ---------------- 读表里已有记录，做成 (游戏 + 时间) 索引，用于跳过 ---------------- */
#define MAX_EXIST 4000
static char      g_ex_game[MAX_EXIST][96];
static long long g_ex_ts[MAX_EXIST];
static int       g_ex_n = 0;
static int       g_ex_total_hint = 0;
static int       g_ui_err_code = 0;   /* 1 token 2 网络 3 接口 4 解析 */
static int       g_ui_err_api  = 0;

/* 本地台账：把“已经进过表里的（时间+游戏）”写到 ux0:data/snapsync/known.txt。
   表读不出来的时候（这台 PSV 目前就是），靠它来跳过，绝不会重传已传过的。 */
#define MAX_KN 2000
static long long g_kn_ts[MAX_KN];
static char      g_kn_game[MAX_KN][96];
static int       g_kn_n = 0;

static void known_load(void)
{
    g_kn_n = 0;
    SceUID fd = sceIoOpen(KNOWN_PATH, SCE_O_RDONLY, 0);
    if (fd < 0) return;
    static char buf[64 * 1024];
    int n = sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    if (n <= 0) return;
    buf[n] = 0;

    char *p = buf;
    while (p && *p && g_kn_n < MAX_KN) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        char *bar = strchr(p, '|');
        if (bar) {
            *bar = 0;
            long long ts = atoll(p);
            if (ts > 0) {
                g_kn_ts[g_kn_n] = ts;
                strncpy(g_kn_game[g_kn_n], bar + 1, sizeof(g_kn_game[0]) - 1);
                g_kn_game[g_kn_n][sizeof(g_kn_game[0]) - 1] = 0;
                g_kn_n++;
            }
        }
        p = nl ? nl + 1 : NULL;
    }
    logf_("台账 known.txt：载入 %d 条", g_kn_n);
}

static void known_add(long long ts, const char *game)
{
    if (g_kn_n >= MAX_KN) return;
    g_kn_ts[g_kn_n] = ts;
    strncpy(g_kn_game[g_kn_n], game, sizeof(g_kn_game[0]) - 1);
    g_kn_game[g_kn_n][sizeof(g_kn_game[0]) - 1] = 0;
    g_kn_n++;

    char line[128];
    snprintf(line, sizeof(line), "%lld|%s\n", ts, game);
    SceUID fd = sceIoOpen(KNOWN_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) { sceIoWrite(fd, line, (SceSize)strlen(line)); sceIoClose(fd); }
}

static void known_rewrite(void)
{
    SceUID fd = sceIoOpen(KNOWN_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return;
    for (int i = 0; i < g_kn_n; i++) {
        char line[128];
        snprintf(line, sizeof(line), "%lld|%s\n", g_kn_ts[i], g_kn_game[i]);
        sceIoWrite(fd, line, (SceSize)strlen(line));
    }
    sceIoClose(fd);
}

static int album_have(void) { return g_ex_n > 0 ? g_ex_n : g_kn_n; }

static int exist_has(const char *game, long long ts)
{
    for (int i = 0; i < g_ex_n; i++)
        if (g_ex_ts[i] == ts && !strcmp(g_ex_game[i], game)) return 1;
    for (int i = 0; i < g_kn_n; i++)
        if (g_kn_ts[i] == ts && !strcmp(g_kn_game[i], game)) return 1;
    return 0;
}

static void parse_keys(const char *js)
{
    /* 一条记录一段：从 "fields":{ 到下一条记录的 "fields":{ 之前 */
    const char *p = strstr(js, "\"fields\":{");
    while (p && g_ex_n < MAX_EXIST) {
        const char *next = strstr(p + 10, "\"fields\":{");
        size_t len = next ? (size_t)(next - p) : strlen(p);

        const char *t = strstr(p, "\"\xE6\x97\xB6\xE9\x97\xB4\":");   /* "时间": */
        if (t && (size_t)(t - p) < len) {
            const char *num = t + 9;
            while (*num == ' ') num++;
            long long ts = atoll(num);

            const char *gmark = strstr(p, "\"\xE6\xB8\xB8\xE6\x88\x8F\":\"");  /* "游戏":" */
            if (gmark && (size_t)(gmark - p) < len) {
                const char *v = gmark + 10;   /* "游戏":" 共 10 字节 */
                int k = 0;
                while (v[k] && v[k] != '"' && k < 95) { g_ex_game[g_ex_n][k] = v[k]; k++; }
                g_ex_game[g_ex_n][k] = 0;
                g_ex_ts[g_ex_n] = ts;
                g_ex_n++;
            }
        }
        p = next;
    }
}

/* 一种读法：search=1 走 POST /records/search，search=0 走 GET /records */
static int read_table_plan(int search_mode, int page_size, const char *auth)
{
    static char resp[1048576];
    char page[192] = {0};

    g_ex_n = 0;
    g_ex_total_hint = 0;

    for (int guard = 0; guard < 400; guard++) {
        int rc = -1;

        for (int attempt = 0; attempt < 2 && rc != 0; attempt++) {
            if (attempt) sceKernelDelayThread(1200 * 1000);   /* 链路层失败，等一秒再试一次 */

            if (search_mode) {
                char spath[512], body[320];
                snprintf(spath, sizeof(spath),
                         "/open-apis/bitable/v1/apps/%s/tables/%s/records/search",
                         cfg.bt_app, cfg.bt_table);
                if (page[0])
                    snprintf(body, sizeof(body),
                             "{\"page_size\":%d,\"page_token\":\"%s\"}", page_size, page);
                else
                    snprintf(body, sizeof(body), "{\"page_size\":%d}", page_size);
                rc = http_do("POST", spath, "application/json", auth,
                             body, (int)strlen(body), resp, sizeof(resp));
            } else {
                char path[800];
                if (page[0])
                    snprintf(path, sizeof(path),
                             "/open-apis/bitable/v1/apps/%s/tables/%s/records?page_size=%d&page_token=%s",
                             cfg.bt_app, cfg.bt_table, page_size, page);
                else
                    snprintf(path, sizeof(path),
                             "/open-apis/bitable/v1/apps/%s/tables/%s/records?page_size=%d",
                             cfg.bt_app, cfg.bt_table, page_size);
                rc = http_do("GET", path, NULL, auth, NULL, 0, resp, sizeof(resp));
            }
        }

        if (rc != 0) {
            logf_("读表（%s,page=%d）：请求失败 rc=%d", search_mode ? "search" : "GET", page_size, rc);
            return -1;
        }
        if (!strstr(resp, "\"code\":0")) {
            const char *cp = strstr(resp, "\"code\":");
            logf_("读表（%s,page=%d）：接口异常 %s", search_mode ? "search" : "GET", page_size,
                  cp ? cp : "(无 code)");
            g_ui_err_api = cp ? atoi(cp + 7) : -1;
            return -1;
        }

        {
            const char *tp = strstr(resp, "\"total\":");
            if (tp) g_ex_total_hint = atoi(tp + 8);
        }

        int before = g_ex_n;
        parse_keys(resp);
        logf_("读表（%s,page=%d）第 %d 页：本页 %d 条，累计 %d",
              search_mode ? "search" : "GET", page_size, guard + 1, g_ex_n - before, g_ex_n);

        if (strstr(resp, "\"has_more\":true") == NULL) return 0;

        char np[192] = {0};
        if (json_str(resp, "page_token", np, sizeof(np)) < 0) return 0;
        strncpy(page, np, sizeof(page) - 1);
    }
    return -1;
}

/* 返回 0＝成功，-1＝失败（中止本轮，绝不重传）
   日志显示这台 PSV 上 records 接口的 TLS 握手会被掐断（0x80431075=SSL），
   所以按“由大到小、由新到旧”的阶梯挨个试，只要有一种成功就继续用。 */
static int fetch_existing(void)
{
    g_ui_err_code = 0;
    g_ui_err_api  = 0;

    if (ensure_token() < 0) {
        logf_("读表：取 token 失败");
        g_ui_err_code = 1;
        return -1;
    }

    char auth[600];
    snprintf(auth, sizeof(auth), "Bearer %s", g_tok);

    /* 只用一种方式：search + 100 条/页。读不到就直接用本地台账，
       不再一个一个方案地试（那样在读表阶段会卡好几分钟，屏幕上什么都不动）。 */
    logf_("读表：试 search，page_size=100");
    if (read_table_plan(1, 100, auth) == 0 && !(g_ex_n == 0 && g_ex_total_hint > 0)) {
        logf_("表里已有 %d 条（接口 total=%d）", g_ex_n, g_ex_total_hint);
        if (g_ex_n > 0) {
            g_kn_n = 0;
            for (int i = 0; i < g_ex_n && g_kn_n < MAX_KN; i++)
                known_add(g_ex_ts[i], g_ex_game[i]);
            known_rewrite();
        }
        return 0;
    }
    logf_("读表没成，改用本地台账（%d 条）", g_kn_n);

    g_ui_err_code = 0;
    return -1;
}

/* 把表里已有的从待传队列里剔掉 */
static void drop_existing(void)
{
    /* 表没读通时靠本地台账（g_kn）去重，两者都没有才不做事 */
    if (g_ex_n <= 0 && g_kn_n <= 0) return;

    int w = 0, skipped = 0;
    for (int i = 0; i < g_queue_n; i++) {
        SceIoStat st;
        char game[96];
        if (sceIoGetstat(g_queue[i].path, &st) < 0) continue;
        game_name_for(g_queue[i].path, game, sizeof(game));
        if (exist_has(game, st_mtime_ms(&st))) {
            char fp[24];
            fp_of(&st, fp, sizeof(fp));
            state_mark(g_queue[i].path, fp);
            skipped++;
            continue;
        }
        if (w != i) g_queue[w] = g_queue[i];
        w++;
    }
    g_queue_n = w;
    logf_("去重：跳过 %d 张（表里已有），实际待传 %d 张", skipped, w);
}

/* 从 JSON 里抠 "key":"字符串值" —— 够这个场景用 */
static int json_str(const char *json, const char *key, char *out, int outsz)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    int i = 0;
    while (*p && *p != '"' && i < outsz - 1) out[i++] = *p++;
    out[i] = 0;
    return i > 0 ? 0 : -1;
}

static int upload_one_feishu(const char *file)
{
    SceIoStat st;
    if (sceIoGetstat(file, &st) < 0) return -1;
    if (st.st_size <= 0) return -1;
    if (cfg.max_kb > 0 && (long long)st.st_size > (long long)cfg.max_kb * 1024) {
        logf_("跳过 %s：超过 max_kb", file_base(file));
        return -2;
    }
    if (!cfg.app_id[0] || !cfg.app_secret[0] || !cfg.recv[0]) {
        logf_("fs: config 里 app_id / app_secret / receive_id 没填全");
        return -2;
    }

    char body[512], resp[2048], tok[512], bearer[600];

    /* 1. token（整轮只取一次） */
    if (ensure_token() < 0) return -1;
    snprintf(bearer, sizeof(bearer), "Bearer %s", g_tok);

    /* 2. 上传图片（multipart） */
    SceUID fd = sceIoOpen(file, SCE_O_RDONLY, 0);
    if (fd < 0) return -1;

    /* 按扩展名给对的 MIME，飞书按 Content-Type 校验图片格式 */
    int is_png = 0;
    {
        int n = (int)strlen(file);
        is_png = (n > 4 && (file[n-4] == '.' ) &&
                  (file[n-3] == 'p' || file[n-3] == 'P') &&
                  (file[n-2] == 'n' || file[n-2] == 'N') &&
                  (file[n-1] == 'g' || file[n-1] == 'G'));
    }
    char pre[512];
    snprintf(pre, sizeof(pre),
        "--snapsync7d1f\r\n"
        "Content-Disposition: form-data; name=\"image_type\"\r\n\r\n"
        "message\r\n"
        "--snapsync7d1f\r\n"
        "Content-Disposition: form-data; name=\"image\"; filename=\"%s\"\r\n"
        "Content-Type: %s\r\n\r\n",
        is_png ? "s.png" : "s.jpg",
        is_png ? "image/png" : "image/jpeg");
    const char *suf = "\r\n--snapsync7d1f--\r\n";

    int plen = (int)strlen(pre), slen = (int)strlen(suf);
    int cap  = plen + (int)st.st_size + slen;
    char *mp = (char *)malloc(cap);
    if (!mp) { sceIoClose(fd); logf_("fs: 内存不够（%d 字节）", cap); return -1; }

    memcpy(mp, pre, plen);
    int rd = sceIoRead(fd, mp + plen, (unsigned int)st.st_size);
    sceIoClose(fd);
    if (rd <= 0) { free(mp); return -1; }
    memcpy(mp + plen + rd, suf, slen);

    int ok = http_do("POST", "/open-apis/im/v1/images",
                     "multipart/form-data; boundary=snapsync7d1f", bearer,
                     mp, plen + rd + slen, resp, sizeof(resp));
    free(mp);
    if (ok < 0) return -1;

    char image_key[256] = {0};
    if (json_str(resp, "image_key", image_key, sizeof(image_key)) < 0) {
        char msg[128] = {0};
        json_str(resp, "msg", msg, sizeof(msg));
        logf_("fs: 传图失败：%s", msg[0] ? msg : resp);
        return -1;
    }

    /* 3. 发消息 */
    char mbody[768], mpath[128];
    snprintf(mbody, sizeof(mbody),
        "{\"receive_id\":\"%s\",\"msg_type\":\"image\","
        "\"content\":\"{\\\"image_key\\\":\\\"%s\\\"}\"}",
        cfg.recv, image_key);
    snprintf(mpath, sizeof(mpath), "/open-apis/im/v1/messages?receive_id_type=%s",
             cfg.recv_type);

    if (http_do("POST", mpath, "application/json; charset=utf-8", bearer,
                mbody, (int)strlen(mbody), resp, sizeof(resp)) < 0) {
        return -1;
    }

    if (strstr(resp, "\"code\":0")) {
        logf_("上传成功（飞书） %s", file_base(file));
        return 0;
    }

    {
        char msg[128] = {0};
        json_str(resp, "msg", msg, sizeof(msg));
        logf_("fs: 发消息失败：%s", msg[0] ? msg : resp);
    }
    return -1;
}

/* --------------------- 飞书多维表格相册（不弹消息，图片流） --------------------- */
/* 两步：传图拿 file_token → 写一条记录（游戏 / 时间 / 截图） */

/* 取父目录路径 */
static void path_parent(const char *path, char *out, int n)
{
    const char *p = strrchr(path, '/');
    if (!p || p == path) { out[0] = 0; return; }
    int len = (int)(p - path);
    if (len >= n) len = n - 1;
    memcpy(out, path, (size_t)len);
    out[len] = 0;
}

static int str_all_digits(const char *s)
{
    if (!s || !s[0]) return 0;
    for (; *s; s++) if (*s < '0' || *s > '9') return 0;
    return 1;
}

static int str_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == 0 && *b == 0;
}

/* 游戏名：优先用截图所在子目录名（按游戏分组的相册会把游戏名当目录），
   否则问系统当前运行的应用，最后兜底 "PSV" */
static void game_name_for(const char *file, char *out, int n)
{
    out[0] = 0;

    char parent[MAX_PATH_LEN];
    path_parent(file, parent, sizeof(parent));
    const char *base = strrchr(parent, '/');
    base = base ? base + 1 : parent;

    /* 目录名太短（bg / cb 这种两字母，多半不是游戏名）就不当游戏名用 */
    if (strlen(base) >= 3 && !str_all_digits(base) &&
        !str_ieq(base, "SCREENSHOT") && !str_ieq(base, "PICTURE")) {
        snprintf(out, n, "%s", base);
        return;
    }

    char title[128] = {0};
    if (sceAppMgrAppParamGetString(0, 9, title, sizeof(title)) >= 0 && title[0]) {
        if (!strstr(title, "LiveArea") && !strstr(title, "System") &&
            !str_ieq(title, "NPXS10015") && !str_ieq(title, "NPXS10016")) {
            snprintf(out, n, "%s", title);
            return;
        }
    }

    snprintf(out, n, "PSV");
}

/* SceIoStat 里的时间 → 毫秒时间戳（按 UTC 算） */
static long long st_mtime_ms(SceIoStat *st)
{
    int y = st->st_mtime.year, mo = st->st_mtime.month, d = st->st_mtime.day;
    int h = st->st_mtime.hour, mi = st->st_mtime.minute, s = st->st_mtime.second;
    if (y < 1970) return 0;

    /* 从 1970-01-01 数到 y 年 1 月 1 日的天数 */
    long long days = 0;
    for (int yy = 1970; yy < y; yy++) {
        days += ((yy % 4 == 0 && yy % 100 != 0) || yy % 400 == 0) ? 366 : 365;
    }
    static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int leap = ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0);
    for (int m2 = 1; m2 < mo && m2 <= 12; m2++) {
        days += mdays[m2-1] + ((m2 == 2 && leap) ? 1 : 0);
    }
    days += (d - 1);

    return ((days * 24 + h) * 60 + mi) * 60000LL + (long long)s * 1000LL;
}

/* JSON 字符串转义（游戏名里可能有引号/反斜杠） */
static void json_esc(const char *in, char *out, int n)
{
    int i = 0;
    for (; *in && i < n - 2; in++) {
        if (*in == '"' || *in == '\\') { out[i++] = '\\'; }
        out[i++] = *in;
    }
    out[i] = 0;
}

static int upload_one_bitable(const char *file)
{
    SceIoStat st;
    if (sceIoGetstat(file, &st) < 0) return -1;
    if (st.st_size <= 0) return -1;
    if (cfg.max_kb > 0 && (long long)st.st_size > (long long)cfg.max_kb * 1024) {
        logf_("跳过 %s：超过 max_kb", file_base(file));
        return -2;
    }
    if (!cfg.app_id[0] || !cfg.app_secret[0] || !cfg.bt_app[0] || !cfg.bt_table[0]) {
        logf_("相册: config 里 app_id / app_secret / bitable_app / bitable_table 没填全");
        return -2;
    }

    char body[512], resp[2048], tok[512], bearer[600];

    /* 1. 取 tenant_access_token */
    snprintf(body, sizeof(body), "{\"app_id\":\"%s\",\"app_secret\":\"%s\"}",
             cfg.app_id, cfg.app_secret);
    if (http_do("POST", "/open-apis/auth/v3/tenant_access_token/internal",
                "application/json; charset=utf-8", NULL,
                body, (int)strlen(body), resp, sizeof(resp)) < 0) {
        return -1;
    }
    if (json_str(resp, "tenant_access_token", tok, sizeof(tok)) < 0) {
        char msg[128] = {0};
        json_str(resp, "msg", msg, sizeof(msg));
        logf_("相册: 取 token 失败：%s", msg[0] ? msg : resp);
        return -1;
    }
    snprintf(bearer, sizeof(bearer), "Bearer %s", tok);

    /* 2. 上传图片素材 */
    SceUID fd = sceIoOpen(file, SCE_O_RDONLY, 0);
    if (fd < 0) return -1;

    int is_png = 0;
    {
        int n = (int)strlen(file);
        is_png = (n > 4 && file[n-4] == '.' &&
                  (file[n-3] == 'p' || file[n-3] == 'P') &&
                  (file[n-2] == 'n' || file[n-2] == 'N') &&
                  (file[n-1] == 'g' || file[n-1] == 'G'));
    }

    char pre[768];
    snprintf(pre, sizeof(pre),
        "--snapsync9a2c\r\n"
        "Content-Disposition: form-data; name=\"file_name\"\r\n\r\n"
        "snap.%s\r\n"
        "--snapsync9a2c\r\n"
        "Content-Disposition: form-data; name=\"parent_type\"\r\n\r\n"
        "bitable_image\r\n"
        "--snapsync9a2c\r\n"
        "Content-Disposition: form-data; name=\"parent_node\"\r\n\r\n"
        "%s\r\n"
        "--snapsync9a2c\r\n"
        "Content-Disposition: form-data; name=\"size\"\r\n\r\n"
        "%lld\r\n"
        "--snapsync9a2c\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n"
        "Content-Type: %s\r\n\r\n",
        is_png ? "png" : "jpg",
        cfg.bt_app,
        (long long)st.st_size,
        is_png ? "s.png" : "s.jpg",
        is_png ? "image/png" : "image/jpeg");
    const char *suf = "\r\n--snapsync9a2c--\r\n";

    int plen = (int)strlen(pre), slen = (int)strlen(suf);
    int cap  = plen + (int)st.st_size + slen;
    char *mp = (char *)malloc(cap);
    if (!mp) { sceIoClose(fd); logf_("相册: 内存不够（%d 字节）", cap); return -1; }

    memcpy(mp, pre, plen);
    int rd = sceIoRead(fd, mp + plen, (unsigned int)st.st_size);
    sceIoClose(fd);
    if (rd <= 0) { free(mp); return -1; }
    memcpy(mp + plen + rd, suf, slen);

    int ok = http_do("POST", "/open-apis/drive/v1/medias/upload_all",
                     "multipart/form-data; boundary=snapsync9a2c", bearer,
                     mp, plen + rd + slen, resp, sizeof(resp));
    free(mp);
    if (ok < 0) return -1;

    char file_token[256] = {0};
    if (json_str(resp, "file_token", file_token, sizeof(file_token)) < 0) {
        char msg[128] = {0};
        json_str(resp, "msg", msg, sizeof(msg));
        logf_("相册: 传图失败：%s", msg[0] ? msg : resp);
        return -1;
    }

    /* 3. 写一条记录 */
    char game[96], game_esc[192], rbody[1024], rpath[192];
    game_name_for(file, game, sizeof(game));
    json_esc(game, game_esc, sizeof(game_esc));

    snprintf(rbody, sizeof(rbody),
        "{\"fields\":{\"游戏\":\"%s\",\"时间\":%lld,\"截图\":[{\"file_token\":\"%s\"}]}}",
        game_esc, st_mtime_ms(&st), file_token);
    snprintf(rpath, sizeof(rpath), "/open-apis/bitable/v1/apps/%s/tables/%s/records",
             cfg.bt_app, cfg.bt_table);

    if (http_do("POST", rpath, "application/json; charset=utf-8", bearer,
                rbody, (int)strlen(rbody), resp, sizeof(resp)) < 0) {
        return -1;
    }

    if (strstr(resp, "\"code\":0")) {
        logf_("上传成功（相册 · %s） %s", game, file_base(file));
        known_add(st_mtime_ms(&st), game);
        return 0;
    }

    {
        char msg[128] = {0};
        json_str(resp, "msg", msg, sizeof(msg));
        logf_("相册: 写记录失败：%s", msg[0] ? msg : resp);
    }
    return -1;
}

static int upload_one(const char *file)
{
    if (cfg.bitable) return upload_one_bitable(file);
    if (cfg.feishu)  return upload_one_feishu(file);
    return cfg.tls ? upload_one_tls(file) : upload_one_raw(file);
}
/* ------------------------------------------------------------------ 画面 */
/* 没有 vita2d / freetype，所以自带一套点阵字库（uifont.h）+ 手绘方块。 */

#define SCR_W 960
#define SCR_H 544

#define C_BG      0xFF0E141B
#define C_CARD    0xFF16202B
#define C_TRACK   0xFF1E2B38
#define C_WHITE   0xFFE8F0F7
#define C_LABEL   0xFF7E92A6
#define C_FOOT    0xFF46586A
#define C_BLUE    0xFF3A8DDE
#define C_GREEN   0xFF35B26A
#define C_ORANGE  0xFFE8A33D
#define C_RED     0xFFD2453F

/* 双缓冲：画在后台缓冲，整帧画完再切前台，避免边画边扫描导致的撕裂/闪 */
static unsigned int g_fbpool[2][SCR_W * SCR_H] __attribute__((aligned(4096)));
static int          g_fbidx = 0;
static unsigned int *g_fb = g_fbpool[0];

/* 界面状态 */
static int g_ui_stage;    /* 0 启动 1 读相册 2 扫描 3 上传 4 结束 */
static int g_ui_table;    /* 相册里已有多少条 */
static int g_ui_total;    /* 本轮要传多少张 */
static int g_ui_done;
static int g_ui_ok, g_ui_fail;
static int g_ui_err;      /* 1 = 读表失败，已中止 */
static const char   *g_toast_msg;
static unsigned int  g_toast_col;

static void fb_fill(unsigned int c)
{
    for (int i = 0; i < SCR_W * SCR_H; i++) g_fb[i] = c;
}

static void fb_rect(int x, int y, int w, int h, unsigned int c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCR_W) w = SCR_W - x;
    if (y + h > SCR_H) h = SCR_H - y;
    if (w <= 0 || h <= 0) return;
    for (int j = y; j < y + h; j++) {
        unsigned int *row = g_fb + j * SCR_W;
        for (int i = x; i < x + w; i++) row[i] = c;
    }
}

static void fb_flush(void)
{
    SceDisplayFrameBuf fb;
    memset(&fb, 0, sizeof(fb));
    fb.size        = sizeof(fb);
    fb.base        = g_fb;
    fb.pitch       = SCR_W;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width       = SCR_W;
    fb.height      = SCR_H;
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
    g_fbidx ^= 1;
    g_fb = g_fbpool[g_fbidx];
}

/* ---------------------------- 文字 ---------------------------- */

static const ui_glyph_t *glyph_find(unsigned int cp)
{
    for (int i = 0; i < UI_GLYPH_N; i++)
        if (gGlyphs[i].cp == cp) return &gGlyphs[i];
    return NULL;
}

static unsigned int utf8_next(const char **ps)
{
    const unsigned char *p = (const unsigned char *)*ps;
    unsigned int cp;
    if (p[0] < 0x80)                           { cp = p[0];        *ps += 1; }
    else if ((p[0] & 0xE0) == 0xC0 && p[1])    { cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F); *ps += 2; }
    else if ((p[0] & 0xF0) == 0xE0 && p[1] && p[2])
                                               { cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); *ps += 3; }
    else                                       { cp = '?'; *ps += 1; }
    return cp;
}

static int draw_text(int x, int y, const char *s, int scale, unsigned int color)
{
    int cx = x;
    while (*s) {
        unsigned int cp = utf8_next(&s);
        const ui_glyph_t *g = glyph_find(cp);
        if (!g) g = glyph_find('?');
        if (!g) continue;
        for (int r = 0; r < 16; r++) {
            unsigned short bits = g->rows[r];
            if (!bits) continue;
            for (int c = 0; c < g->w; c++) {
                if (!(bits & (1 << (15 - c)))) continue;
                fb_rect(cx + c * scale, y + r * scale, scale, scale, color);
            }
        }
        cx += (int)g->w * scale;
        if (cx > SCR_W) break;
    }
    return cx;
}

static int text_w(const char *s, int scale)
{
    int w = 0;
    while (*s) {
        unsigned int cp = utf8_next(&s);
        const ui_glyph_t *g = glyph_find(cp);
        w += (g ? (int)g->w : 8) * scale;
    }
    return w;
}

/* 卡片上的大数字用 20x32 的专用字模，缩 2 倍＝40x64，比 16px 字模放大 4 倍干净得多 */
static void draw_num(int x, int y, int v, int scale, unsigned int color)
{
    char b[16];
    snprintf(b, sizeof(b), "%d", v);
    int cx = x;
    for (const char *p = b; *p; p++) {
        if (*p < '0' || *p > '9') { cx += 10 * scale; continue; }
        const ui_big_t *d = &gBigDig[*p - '0'];
        for (int r = 0; r < UI_BIG_H; r++) {
            unsigned int bits = d->rows[r];
            if (!bits) continue;
            for (int c = 0; c < UI_BIG_W; c++)
                if (bits & (1u << (31 - c)))
                    fb_rect(cx + c * scale, y + r * scale, scale, scale, color);
        }
        cx += UI_BIG_W * scale;
    }
}

/* ---------------------------- 布局 ---------------------------- */

static unsigned int ui_accent(void)
{
    if (g_ui_stage == 4) {
        if (g_ui_err) return C_RED;
        if (g_ui_fail == 0) return C_GREEN;
        if (g_ui_ok   >  0) return C_ORANGE;
        return C_RED;
    }
    return g_ui_fail ? C_ORANGE : C_BLUE;
}

static const char *ui_status(void)
{
    if (g_ui_stage == 0) return "初始化";
    if (g_ui_stage == 1) return "读取相册";
    if (g_ui_stage == 2) return "扫描截图";
    if (g_ui_stage == 3) return g_ui_fail ? "上传中，有失败" : "正在上传";
    if (g_ui_err) return "相册读取失败";
    return g_ui_total == 0 ? "相册已是最新" : (g_ui_fail ? "完成，有失败待重试" : "全部完成");
}

static void draw_ui(void)
{
    unsigned int ac = ui_accent();

    fb_fill(C_BG);
    fb_rect(0, 0, SCR_W, 6, ac);

    draw_text(40, 26, "PSV 截图相册", 2, C_WHITE);
    draw_text(842, 34, "v3", 1, C_FOOT);

    /* 三张卡片 */
    struct { const char *label; int val; unsigned int col; } cards[3] = {
        { "相册已有", g_ui_table, C_WHITE },
        { "本次成功", g_ui_ok,    C_GREEN },
        { "本次失败", g_ui_fail,  g_ui_fail ? C_RED : C_FOOT },
    };
    for (int i = 0; i < 3; i++) {
        int x = 40 + i * 300;
        fb_rect(x, 100, 280, 130, C_CARD);
        fb_rect(x, 100, 280, 3, ac);
        draw_text(x + 24, 122, cards[i].label, 1, C_LABEL);
        draw_num(x + 24, 152, cards[i].val, 4, cards[i].col);
    }

    /* 进度 */
    char buf[64];
    if (g_ui_stage >= 3) snprintf(buf, sizeof(buf), "第 %d / %d 张", g_ui_done, g_ui_total);
    else                 snprintf(buf, sizeof(buf), "共 %d 张待传", g_ui_total);
    draw_text(40, 252, buf, 2, C_WHITE);

    if (g_ui_total > 0) {
        snprintf(buf, sizeof(buf), "%d%%", (int)((long long)g_ui_done * 100 / g_ui_total));
        draw_text(SCR_W - 40 - text_w(buf, 2), 252, buf, 2, ac);
    }

    fb_rect(40, 300, 880, 44, C_TRACK);
    if (g_ui_total > 0 && g_ui_done > 0) {
        int w = (int)((long long)880 * g_ui_done / g_ui_total);
        if (w > 880) w = 880;
        fb_rect(40, 300, w, 44, ac);
    }
    /* 每 10% 一条刻度 */
    for (int i = 1; i < 10; i++) fb_rect(40 + 88 * i, 300, 2, 44, C_BG);

    draw_text(40, 372, ui_status(), 2, ac);

    if (g_ui_err) {
        char eb[40];
        if (g_ui_err_code == 3 && g_ui_err_api)
            snprintf(eb, sizeof(eb), "E3  api %d", g_ui_err_api);
        else
            snprintf(eb, sizeof(eb), "E%d", g_ui_err_code);
        draw_text(40, 432, eb, 1, C_RED);
    }

    draw_text(40, 500, "SnapSync v3  ux0:picture/SCREENSHOT", 1, 0xFF55697C);

    if (g_toast_msg) {
        int tw2 = text_w(g_toast_msg, 2) + 120;
        int tx  = (SCR_W - tw2) / 2;
        fb_rect(tx, 398, tw2, 84, g_toast_col);
        draw_text(tx + 60, 422, g_toast_msg, 2, 0xFF0E141B);
    }

    fb_flush();
}

/* 上传结果提示条：设置状态后整帧重画，双缓冲下不闪 */
static void show_toast(const char *msg, unsigned int color, int ms)
{
    g_toast_msg = msg;
    g_toast_col = color;
    draw_ui();
    sceKernelDelayThread(ms * 1000);
    g_toast_msg = NULL;
    draw_ui();
}

/* ------------------------------------------------------------------ 配置 */

static const char kDefaultCfg[] = DEFAULT_CFG_TEXT;

static void ensure_config(void)
{
    SceIoStat st;
    if (sceIoGetstat(CFG_PATH, &st) >= 0 && st.st_size > 16) return;

    SceUID fd = sceIoOpen(CFG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return;
    sceIoWrite(fd, kDefaultCfg, (SceSize)strlen(kDefaultCfg));
    sceIoClose(fd);
}

/* ------------------------------------------------------------------ 扫描 */

static void collect_file(const char *path, SceIoStat *st)
{
    char fp[24];
    fp_of(st, fp, sizeof(fp));

    (void)fp;   /* 去重改成查表，state 只做日志用 */

    /* 已标记过但上次失败：state 里没有就不重复入队 */
    queue_push(path);
}

static void collect_dir(const char *dir, int depth)
{
    SceUID d = sceIoDopen(dir);
    if (d < 0) return;

    SceIoDirent ent;
    while (1) {
        memset(&ent, 0, sizeof(ent));
        int r = sceIoDread(d, &ent);
        if (r <= 0) break;
        if (!strcmp(ent.d_name, ".") || !strcmp(ent.d_name, "..")) continue;

        char full[MAX_PATH_LEN];
        int n = snprintf(full, sizeof(full), "%s/%s", dir, ent.d_name);
        if (n <= 0 || n >= (int)sizeof(full)) continue;

        if (SCE_S_ISDIR(ent.d_stat.st_mode)) {
            if (depth < 2) collect_dir(full, depth + 1);
        } else if (is_image(ent.d_name)) {
            collect_file(full, &ent.d_stat);
        }
    }
    sceIoDclose(d);
}

/* ------------------------------------------------------------------ 入口 */

int main(int argc, char *argv[])
{
    (void)argc; (void)argv;

    sceIoMkdir(DATA_DIR, 0777);
    ensure_config();
    load_config();
    {
        SceIoStat st;
        g_state_existed = (sceIoGetstat(STATE_PATH, &st) >= 0 && st.st_size > 0);
    }
    state_load();

    g_ui_stage = 0;
    draw_ui();

    logf_("=== uploader 启动 ===");
    logf_("目标：相册 bitable=%d app=%s table=%s", cfg.bitable, cfg.bt_app, cfg.bt_table);

    net_init();
    net_diag();
    if (http_init() < 0) {
        logf_("上传器：http 初始化失败，退出");
        g_ui_stage = 4; g_ui_total = 0; g_ui_fail = 1;
        draw_ui();
        sceKernelDelayThread(4 * 1000 * 1000);
        return 0;
    }

    g_ui_stage = 1;
    draw_ui();
    known_load();
    /* 本地台账已经知道哪些传过了，就不再联网读表——读表是这台机器唯一的坑，
       能绕开就绕开，启动只要一秒。台账为空时才去读表（第一次用的情况）。 */
    if (g_kn_n == 0 && fetch_existing() < 0) {
        /* 读不到相册就绝不往下传，否则会把整卡重传一遍做出重复记录 */
        g_ui_stage = 4; g_ui_total = 0; g_ui_err = 1;
        draw_ui();
        logf_("读不到相册，本轮中止（避免重复上传）");
        sceKernelDelayThread(6 * 1000 * 1000);
        return 0;
    }
    g_ui_table = album_have();
    draw_ui();

    g_ui_stage = 2;
    draw_ui();
    for (int i = 0; i < cfg.watch_n; i++) {
        collect_dir(cfg.watch[i], 0);
    }
    drop_existing();

    int total = g_queue_n;
    int ok = 0, fail = 0;
    logf_("扫描完成：%d 张待传", total);
    g_ui_total = total; g_ui_done = 0;
    g_ui_stage = 3;
    draw_ui();

    /* v3：不再做“只传最新 3 张”的基线，全部靠表里去重 */

    for (int i = 0; i < total; i++) {
        char path[MAX_PATH_LEN];
        strncpy(path, g_queue[i].path, sizeof(path) - 1);
        path[sizeof(path) - 1] = 0;

        int r = upload_one(path);
        if (r == 0 || r == -2) {
            ok++;
            SceIoStat st;
            if (sceIoGetstat(path, &st) >= 0) {
                char fp[24];
                fp_of(&st, fp, sizeof(fp));
                state_mark(path, fp);          /* 只有成功才记账，失败下次重试 */
            }
        } else {
            fail++;
        }
        g_ui_done = i + 1; g_ui_ok = ok; g_ui_fail = fail;
        draw_ui();
        if (r == 0 || r == -2) show_toast("上传成功", C_GREEN, 500);
        else                   show_toast("失败", C_RED, 700);
    }

    logf_("结束：成功 %d，失败 %d", ok, fail);

    g_ui_stage = 4; g_ui_done = total; g_ui_ok = ok; g_ui_fail = fail;
    draw_ui();

    sceKernelDelayThread(5 * 1000 * 1000);
    return 0;
}
