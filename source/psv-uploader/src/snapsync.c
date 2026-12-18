/*
 * snapsync.suprx —— PSV 截图自动推送插件（taiHEN / 挂在 SceShell）
 *
 * 干什么：
 *   每 N 秒扫一次 ux0:picture/SCREENSHOT（以及额外目录），发现新截图就用
 *   HTTP POST 把图片二进制推给你电脑/中转上的接收端，手机那边立刻能看到。
 *
 * 特点：
 *   - 游戏里拍完就传，不用退出游戏
 *   - 不 hook 系统函数，只读目录，稳定、崩不了游戏
 *   - 断网/待机拍的照片，醒来后自动补传（最多重试 5 次）
 *   - 状态写盘，重启不会重复上传
 *
 * 配置：ux0:data/snapsync/config.ini
 * 日志：ux0:data/snapsync/snapsync.log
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
#include <psp2/rtc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DATA_DIR    "ux0:data/snapsync"
#define CFG_PATH    DATA_DIR "/config.ini"
#define STATE_PATH  DATA_DIR "/state.txt"
#define LOG_PATH    DATA_DIR "/snapsync.log"

#define MAX_SEEN     512
#define MAX_QUEUE    64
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

    int r = sceSslInit(0x4000);
    if (r < 0) logf_("tls: sceSslInit 0x%08X（没装 iTLS-Enso 时这里通常就挂）", (unsigned)r);

    r = sceHttpInit(0x40000);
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

static int http_do(const char *method, const char *path, const char *ctype,
                   const char *auth, const char *body, int blen,
                   char *resp, int rsz)
{
    if (http_init() < 0) return -1;

    int tmpl = -1, conn = -1, req = -1, rc = -1;
    resp[0] = 0;

    tmpl = sceHttpCreateTemplate("snapsync/1.2", SCE_HTTP_VERSION_1_1, 1);
    if (tmpl < 0) { logf_("fs: 建模板失败 0x%08X", (unsigned)tmpl); return -1; }

    conn = sceHttpCreateConnectionWithURL(tmpl, "https://" FS_HOST, 0);
    if (conn < 0) { sceHttpDeleteTemplate(tmpl); logf_("fs: 建连接失败"); return -1; }

    req = sceHttpCreateRequest(conn,
            strcmp(method, "GET") == 0 ? SCE_HTTP_METHOD_GET : SCE_HTTP_METHOD_POST,
            path, blen > 0 ? (unsigned long long)blen : 0);
    if (req < 0) goto out;

    if (ctype) sceHttpAddRequestHeader(req, "Content-Type", ctype, SCE_HTTP_HEADER_ADD);
    if (auth)  sceHttpAddRequestHeader(req, "Authorization", auth, SCE_HTTP_HEADER_ADD);

    if (sceHttpSendRequest(req, blen > 0 ? (void *)body : NULL,
                           (unsigned int)(blen > 0 ? blen : 0)) < 0) {
        logf_("fs: 发送失败（iTLS-Enso 没装 / 没网 / 域名不通）");
        goto out;
    }

    int total = 0;
    while (total < rsz - 1) {
        int n = sceHttpReadData(req, resp + total, rsz - 1 - total);
        if (n <= 0) break;
        total += n;
    }
    resp[total] = 0;
    rc = total > 0 ? 0 : -1;

out:
    if (req  >= 0) sceHttpDeleteRequest(req);
    if (conn >= 0) sceHttpDeleteConnection(conn);
    if (tmpl >= 0) sceHttpDeleteTemplate(tmpl);
    return rc;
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
        logf_("fs: 取 token 失败：%s", msg[0] ? msg : resp);
        return -1;
    }
    snprintf(bearer, sizeof(bearer), "Bearer %s", tok);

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

/* ------------------------------------------------------------------ 扫描 */

static void handle_file(const char *path, SceIoStat *st)
{
    char fp[24];
    fp_of(st, fp, sizeof(fp));

    seen_t *s = seen_find(path);
    if (s && !strcmp(s->fp, fp)) return;          /* 老文件，跳过 */

    if (!g_baselined && !cfg.upload_existing) {
        state_mark(path, fp);                      /* 首次只记账，不传 */
        return;
    }

    state_mark(path, fp);
    queue_push(path);
}

static void scan_dir(const char *dir, int depth)
{
    SceUID d = sceIoDopen(dir);
    if (d < 0) return;

    SceIoDirent ent;
    while (g_run) {
        memset(&ent, 0, sizeof(ent));
        int r = sceIoDread(d, &ent);
        if (r <= 0) break;
        if (!strcmp(ent.d_name, ".") || !strcmp(ent.d_name, "..")) continue;

        char full[MAX_PATH_LEN];
        int n = snprintf(full, sizeof(full), "%s/%s", dir, ent.d_name);
        if (n <= 0 || n >= (int)sizeof(full)) continue;

        if (SCE_S_ISDIR(ent.d_stat.st_mode)) {
            if (depth < 2) scan_dir(full, depth + 1);
        } else if (is_image(ent.d_name)) {
            handle_file(full, &ent.d_stat);
        }
    }
    sceIoDclose(d);
}

static void drain_queue(void)
{
    for (int i = 0; i < g_queue_n && g_run; ) {
        int r = upload_one(g_queue[i].path);
        if (r == 0 || r == -2) {
            queue_remove(i);
        } else {
            g_queue[i].tries++;
            if (g_queue[i].tries >= 5) {
                logf_("放弃 %s（重试 5 次）", file_base(g_queue[i].path));
                queue_remove(i);
            } else {
                i++;
            }
        }
    }
}

/* ------------------------------------------------------------------ 主线程 */

static int worker(SceSize args, void *argp)
{
    (void)args; (void)argp;

    sceIoMkdir(DATA_DIR, 0777);
    load_config();
    state_load();

    logf_("启动：轮询 %ds，目标 http://%s:%d%s", cfg.poll, cfg.host, cfg.port, cfg.path);

    if (!cfg.enabled) {
        logf_("config 里 enabled=0，插件待命");
    }

    while (g_run) {
        sceKernelDelayThread(cfg.poll * 1000 * 1000);
        if (!g_run || !cfg.enabled) continue;
        if (!cfg.host[0]) continue;

        if (!net_ready()) continue;
        if (net_init() < 0) continue;

        for (int i = 0; i < cfg.watch_n; i++) {
            scan_dir(cfg.watch[i], 0);
        }
        g_baselined = 1;

        drain_queue();
    }

    logf_("插件停止");
    sceKernelExitDeleteThread(0);
    return 0;
}

/* ------------------------------------------------------------------ 入口 */

int module_start(SceSize argc, const void *args)
{
    (void)argc; (void)args;

    /* 数据目录不存在就建一个，省得 user 手动建；已存在会返回错误，忽略即可 */
    sceIoMkdir(DATA_DIR, 0777);
    logf_("core: module_start 进入");

    g_thread_id = sceKernelCreateThread("snapsync", worker,
                                        0x10000100, 0x8000, 0,
                                        SCE_KERNEL_CPU_MASK_USER_ALL, NULL);
    if (g_thread_id < 0) {
        logf_("core: 建线程失败 0x%08X", (unsigned)g_thread_id);
        return SCE_KERNEL_START_FAILED;
    }

    int r = sceKernelStartThread(g_thread_id, 0, NULL);
    if (r < 0) {
        logf_("core: 启动线程失败 0x%08X", (unsigned)r);
        return SCE_KERNEL_START_FAILED;
    }

    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void *args)
{
    (void)argc; (void)args;

    g_run = 0;
    if (g_thread_id >= 0) {
        sceKernelDelayThread(200 * 1000);
    }
    return SCE_KERNEL_STOP_SUCCESS;
}

/* taiHEN 加载后直接调 module_start，这个 main 不会被运行；
   加它只是为了满足 vitaSDK crt0 的链接检查 */
int main(void)
{
    return 0;
}
