/*
 * snapsync 引导模块 —— 零 crt0 / 零 libc 版本（v9）
 *
 * 为什么推倒重写：
 *   vitasdk 默认的 crt0 + libc 会给模块悄悄挂上 SceNet / SceRtcUser /
 *   SceProcessmgr / SceThreadmgrCoredumpTime 这些导入库。如果宿主进程（SceShell）
 *   没有加载其中任何一个，加载器就直接返回 0x8002D003（NO_LIB）静默失败——
 *   表现就是「文件在、配置对、日志一行没有」。
 *
 *   所以这个版本：不链接任何启动代码和 C 库，自己手写字符串拼装，
 *   只依赖 SceIofilemgr / SceThreadmgr / SceSysmodule / SceKernelModulemgr。
 */

#include <psp2/types.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/cpu.h>
#include <psp2/sysmodule.h>

#define DATA_DIR  "ux0:data/snapsync"
#define UR0_LOG   "ur0:tai/snapsync-boot.log"
#define U0_LOG    DATA_DIR "/boot.log"
#define CORE_PATH DATA_DIR "/core.suprx"
#define NETPROBE  "ur0:tai/netprobe.suprx"
#define PROBE_LOG "ur0:tai/netprobe.log"

/* ---- 手写字符串工具（不用 libc） ---- */

static int s_len(const char *s) { int n = 0; while (s[n]) n++; return n; }

typedef struct { char *p; int n; int cap; } Buf;

static void b_ch(Buf *b, char c) { if (b->n < b->cap - 1) { b->p[b->n++] = c; b->p[b->n] = 0; } }
static void b_s(Buf *b, const char *s) { while (s && *s) b_ch(b, *s++); }

static void b_dec(Buf *b, unsigned int v)
{
    char tmp[12]; int i = 0;
    if (v == 0) { b_ch(b, '0'); return; }
    while (v && i < 11) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) b_ch(b, tmp[--i]);
}

static void b_hex8(Buf *b, unsigned int v)
{
    const char *H = "0123456789ABCDEF";
    b_ch(b, '0'); b_ch(b, 'x');
    for (int i = 28; i >= 0; i -= 4) b_ch(b, H[(v >> i) & 0xF]);
}

static void write_all(const char *path, const char *data, int len)
{
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd < 0) return;
    sceIoWrite(fd, data, (SceSize)len);
    sceIoClose(fd);
}

/* tag: 普通文本；num >= 0 时追加数字；hex_valid 时追加 0xXXXXXXXX 形式的返回码 */
static void blog(const char *tag, int num, unsigned int hex, int hex_valid)
{
    char line[256];
    Buf b = { line, 0, (int)sizeof(line) - 2 };
    line[0] = 0;
    b_s(&b, tag);
    if (num >= 0) b_dec(&b, (unsigned)num);
    if (hex_valid) b_hex8(&b, hex);
    b_ch(&b, '\n');

    write_all(UR0_LOG, line, b.n);
    write_all(U0_LOG, line, b.n);
}

static int boot_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;

    blog("--- bootstrap: 线程起来了 ---", -1, 0, 0);

    int waited = 0;
    while (waited < 240) {
        SceUID d = sceIoDopen("ux0:");
        if (d >= 0) { sceIoDclose(d); break; }
        sceKernelDelayThread(500 * 1000);
        waited++;
    }
    blog("ux0 就绪，等待次数 = ", waited, 0, 0);

    int r;
    /* 顺序很重要：NET -> SSL -> HTTP -> HTTPS（HTTPS 依赖 HTTP + SSL） */
    r = sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    blog("SceNet   返回 ", -1, (unsigned)r, 1);
    r = sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);
    blog("SceSsl   返回 ", -1, (unsigned)r, 1);
    r = sceSysmoduleLoadModule(SCE_SYSMODULE_HTTP);
    blog("SceHttp  返回 ", -1, (unsigned)r, 1);
    r = sceSysmoduleLoadModule(SCE_SYSMODULE_HTTPS);
    blog("SceHttps 返回 ", -1, (unsigned)r, 1);

    /* 先加载网络探针：验证 sysmodule 加载之后，带网络依赖的模块能不能起来 */
    SceUID np = sceKernelLoadStartModule(NETPROBE, 0, NULL, 0, NULL, NULL);
    blog("netprobe.suprx 返回 ", -1, (unsigned)np, 1);
    sceKernelDelayThread(3000 * 1000);
    {
        SceIoStat st;
        if (sceIoGetstat(PROBE_LOG, &st) >= 0) blog("netprobe.log 大小 ", (int)st.st_size, 0, 0);
        else blog("netprobe.log 不存在", -1, 0, 0);
    }

    /* 再加载业务模块，失败就重试 5 次（怕库还没就绪） */
    SceUID mod = -1;
    for (int i = 0; i < 5; i++) {
        mod = sceKernelLoadStartModule(CORE_PATH, 0, NULL, 0, NULL, NULL);
        blog("core.suprx 第 ", i + 1, (unsigned)mod, 1);
        if (mod >= 0) break;
        sceKernelDelayThread(3000 * 1000);
    }

    if (mod >= 0) {
        sceKernelDelayThread(5000 * 1000);
        SceIoStat st;
        if (sceIoGetstat(DATA_DIR "/snapsync.log", &st) >= 0)
            blog("core 已写日志，snapsync.log 大小 ", (int)st.st_size, 0, 0);
        else
            blog("core 没有写 snapsync.log", -1, 0, 0);
    }

    return sceKernelExitDeleteThread(0);
}

int module_start(SceSize argc, const void *args);
int module_stop(SceSize argc, const void *args);

int module_start(SceSize argc, const void *args)
{
    (void)argc; (void)args;

    sceIoMkdir(DATA_DIR, 0777);

    SceIoStat st;
    if (sceIoGetstat(UR0_LOG, &st) >= 0 && st.st_size > 16 * 1024) {
        SceUID fd = sceIoOpen(UR0_LOG, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) sceIoClose(fd);
    }

    blog("=== bootstrap v9: module_start 被调用了（零 libc 版） ===", -1, 0, 0);

    SceUID thid = sceKernelCreateThread("snapsync_boot", boot_thread,
                                        0x10000100, 0x4000, 0, SCE_KERNEL_CPU_MASK_USER_ALL, NULL);
    if (thid < 0) {
        blog("建线程失败 ", -1, (unsigned)thid, 1);
        return SCE_KERNEL_START_FAILED;
    }
    sceKernelStartThread(thid, 0, NULL);
    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void *args)
{
    (void)argc; (void)args;
    return SCE_KERNEL_STOP_SUCCESS;
}
