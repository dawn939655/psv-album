/*
 * snapsync 安装器（一次性小程序）v8
 *
 * 干的事：
 *   1. 写 ux0:data/snapsync/core.suprx   （业务模块）
 *   2. 写 ux0:data/snapsync/config.ini   （凭据）
 *   3. 写 ur0:tai/snapsync.suprx         （引导模块）
 *   4. 写 ur0:tai/probe.suprx            （探针：证明 *main 到底有没有被加载）
 *   5. 把 ur0:tai/config.txt 原样复制到 ux0:data/snapsync/config_dump.txt（电脑上能直接看）
 *   6. 在 config.txt 的 *main 段末尾补上两个插件行（已有的不重复加）
 *   7. 在本进程里试加载探针，记录返回码
 */

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/modulemgr.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "payload.h"

#define LOG_U0   "ux0:install.log"
#define LOG_DATA "ux0:data/snapsync/install.log"
#define CONFIG   "ur0:tai/config.txt"

static void ilog(const char *fmt, ...)
{
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    SceUID fd = sceIoOpen(LOG_DATA, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) { sceIoWrite(fd, line, (SceSize)strlen(line)); sceIoWrite(fd, "\n", 1); sceIoClose(fd); }
    fd = sceIoOpen(LOG_U0, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) { sceIoWrite(fd, line, (SceSize)strlen(line)); sceIoWrite(fd, "\n", 1); sceIoClose(fd); }
}

static int write_file(const char *path, const unsigned char *data, unsigned int len)
{
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd < 0) return (int)fd;
    int done = 0;
    while (done < (int)len) {
        int w = sceIoWrite(fd, data + done, len - (unsigned int)done);
        if (w <= 0) { sceIoClose(fd); return w; }
        done += w;
    }
    sceIoClose(fd);
    return 0;
}

static int read_all(const char *path, char *buf, int cap)
{
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return -1;
    int total = 0, n;
    while (total < cap - 1 && (n = sceIoRead(fd, buf + total, (unsigned int)(cap - 1 - total))) > 0) {
        total += n;
    }
    buf[total] = 0;
    sceIoClose(fd);
    return total;
}

static int file_size(const char *path)
{
    SceIoStat st;
    if (sceIoGetstat(path, &st) < 0) return -1;
    return (int)st.st_size;
}

/* ---- 配置维护 ---------------------------------------------------------- */

static char cfg_buf[16384];
static char cfg_out[16384];

/* 找到 *main 段的插入位置（段内最后一行的换行之后），找不到返回 -1 */
static int main_section_end(const char *buf, int n)
{
    const char *m = strstr(buf, "*main");
    if (!m) return -1;
    int end = (int)(m - buf);
    const char *p = m;
    while ((p - buf) < n && *p) {
        const char *nl = strchr(p, '\n');
        if (!nl) { end = n; break; }
        end = (int)(nl - buf) + 1;
        const char *next = nl + 1;
        if (*next == '*' || *next == '\0') break;
        p = next;
    }
    return end;
}

static int patch_config(const char **plugins, int count)
{
    int n = read_all(CONFIG, cfg_buf, sizeof(cfg_buf));
    if (n < 0) {
        ilog("!! 读 %s 失败 (%d)，跳过配置修改", CONFIG, n);
        return -1;
    }
    ilog("config.txt 读到 %d 字节（原文另存为 config_dump.txt）", n);
    write_file("ux0:data/snapsync/config_dump.txt", (const unsigned char *)cfg_buf, (unsigned int)n);

    memcpy(cfg_out, cfg_buf, (size_t)n);
    int len = n;
    cfg_out[len] = 0;
    int changed = 0;

    for (int i = 0; i < count; i++) {
        char linebuf[128];
        snprintf(linebuf, sizeof(linebuf), "%s\n", plugins[i]);
        if (strstr(cfg_out, plugins[i])) {
            ilog("配置里已有：%s", plugins[i]);
            continue;
        }
        int at = main_section_end(cfg_out, len);
        if (at < 0) {
            ilog("!! 配置里没有 *main 段，改为在末尾追加");
            at = len;
            if (len > 0 && cfg_out[len - 1] != '\n') { cfg_out[len++] = '\n'; }
            memcpy(cfg_out + len, "*main\n", 6);
            len += 6;
            at = len;
        }
        size_t ll = strlen(linebuf);
        memmove(cfg_out + at + ll, cfg_out + at, (size_t)(len - at + 1));
        memcpy(cfg_out + at, linebuf, ll);
        len += (int)ll;
        changed = 1;
        ilog("已插入 *main 段末尾：%s", plugins[i]);
    }

    if (changed) {
        if (file_size("ur0:tai/config.txt.snapsync-bak") < 0) {
            write_file("ur0:tai/config.txt.snapsync-bak", (const unsigned char *)cfg_buf, (unsigned int)n);
            ilog("已备份原 config.txt");
        }
        int wr = write_file(CONFIG, (const unsigned char *)cfg_out, (unsigned int)len);
        ilog("写回 config.txt：%d 字节，返回 %d", len, wr);
    } else {
        ilog("config.txt 无需修改");
    }

    {
        static char chk[16384];
        int n2 = read_all(CONFIG, chk, sizeof(chk));
        ilog("回读 config.txt：%d 字节", n2);
        write_file("ux0:data/snapsync/config_dump.txt", (const unsigned char *)chk, (unsigned int)n2);
    }
    return 0;
}

int main(void)
{
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/snapsync", 0777);

    {
        SceUID fd = sceIoOpen(LOG_DATA, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) sceIoClose(fd);
        fd = sceIoOpen(LOG_U0, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) sceIoClose(fd);
    }

    ilog("=== snapsync 安装器 v8 开始 ===");

    int r;

    r = write_file("ux0:data/snapsync/core.suprx", PAY_CORE, PAY_CORE_len);
    ilog("写 core.suprx -> %d，之后大小 %d（应为 %u）", r, file_size("ux0:data/snapsync/core.suprx"), PAY_CORE_len);

    r = write_file("ux0:data/snapsync/config.ini", PAY_CFG, PAY_CFG_len);
    ilog("写 config.ini -> %d，之后大小 %d（应为 %u）", r, file_size("ux0:data/snapsync/config.ini"), PAY_CFG_len);

    r = write_file("ur0:tai/snapsync.suprx", PAY_BOOT, PAY_BOOT_len);
    ilog("写 ur0:tai/snapsync.suprx -> %d，之后大小 %d（应为 %u）", r, file_size("ur0:tai/snapsync.suprx"), PAY_BOOT_len);

    r = write_file("ur0:tai/probe.suprx", PAY_PROBE, PAY_PROBE_len);
    ilog("写 ur0:tai/probe.suprx -> %d，之后大小 %d（应为 %u）", r, file_size("ur0:tai/probe.suprx"), PAY_PROBE_len);

    r = write_file("ur0:tai/netprobe.suprx", PAY_NET, PAY_NET_len);
    ilog("写 ur0:tai/netprobe.suprx -> %d，之后大小 %d（应为 %u）", r, file_size("ur0:tai/netprobe.suprx"), PAY_NET_len);

    {
        const char *lines[2] = { "ur0:tai/snapsync.suprx", "ur0:tai/probe.suprx" };
        patch_config(lines, 2);
    }

    ilog("--- 自测：在安装器进程里加载探针 ---");
    {
        SceUID m = sceKernelLoadStartModule("ur0:tai/probe.suprx", 0, NULL, 0, NULL, NULL);
        ilog("加载 probe.suprx 返回 0x%08X", (unsigned)m);
    }
    ilog("ur0:tai/probe.log 大小 %d", file_size("ur0:tai/probe.log"));

    ilog("=== 安装器结束：重启后看 ur0:tai/probe.log 与 ur0:tai/snapsync-boot.log ===");

    sceKernelDelayThread(500 * 1000);
    sceKernelExitProcess(0);
    return 0;
}
