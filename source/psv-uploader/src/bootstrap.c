/*
 * snapsync 引导模块（bootstrap）
 *
 * 为什么需要它：
 *   SceShell 进程默认没有加载 SceHttp / SceSsl 这些网络库，直接把自己
 *   import 了它们的主模块塞进 *main，加载器会因为找不到导入库而静默失败
 *   （表现就是：config.txt 写了、文件也在、日志一行都没有）。
 *
 *   所以这里放一个「几乎不依赖任何库」的小模块：它只做三件事
 *     1. 写一条 boot.log（证明自己真的被加载了）
 *     2. 依次拉起 Net / Http / Https / Ssl 系统模块
 *     3. 再去加载真正的业务模块 ux0:data/snapsync/core.suprx
 *
 *   boot.log 在 ux0:data/snapsync/boot.log
 */

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/sysmodule.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define DATA_DIR   "ux0:data/snapsync"
#define BOOT_LOG   DATA_DIR "/boot.log"
#define UR0_LOG    "ur0:tai/snapsync-boot.log"
#define CORE_PATH  DATA_DIR "/core.suprx"

static void blog(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    /* ur0 开机一定在，先写它；ux0 可能还没挂载，写不上就算了 */
    SceUID fd = sceIoOpen(UR0_LOG, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, line, (SceSize)strlen(line));
        sceIoWrite(fd, "\n", 1);
        sceIoClose(fd);
    }
    fd = sceIoOpen(BOOT_LOG, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, line, (SceSize)strlen(line));
        sceIoWrite(fd, "\n", 1);
        sceIoClose(fd);
    }
}

static int boot_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;

    blog("--- bootstrap: 线程起来了 ---");

    /* 开机时 *main 插件可能在 ux0 挂载前就跑了，等它就绪 */
    int waited = 0;
    while (waited < 240) {
        SceUID d = sceIoDopen("ux0:");
        if (d >= 0) { sceIoDclose(d); break; }
        sceKernelDelayThread(500 * 1000);
        waited++;
    }
    blog("ux0 就绪，等待 %d 次（0 = 一开始就绪）", waited);

    blog("开始拉系统模块");

    int r;
    r = sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    blog("SceNet    -> 0x%08X", (unsigned)r);
    r = sceSysmoduleLoadModule(SCE_SYSMODULE_HTTP);
    blog("SceHttp   -> 0x%08X", (unsigned)r);
    r = sceSysmoduleLoadModule(SCE_SYSMODULE_HTTPS);
    blog("SceHttps  -> 0x%08X", (unsigned)r);
    r = sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);
    blog("SceSsl    -> 0x%08X", (unsigned)r);

    SceUID mod = sceKernelLoadStartModule(CORE_PATH, 0, NULL, 0, NULL, NULL);
    if (mod >= 0) {
        blog("core.suprx 加载成功，模块 ID 0x%08X", (unsigned)mod);
    } else {
        blog("core.suprx 加载失败 0x%08X", (unsigned)mod);
    }

    return sceKernelExitDeleteThread(0);
}

int module_start(SceSize argc, const void *args)
{
    (void)argc; (void)args;

    sceIoMkdir(DATA_DIR, 0777);

    /* 日志别无限长：超过 16KB 就从空的重来 */
    SceIoStat st;
    if (sceIoGetstat(UR0_LOG, &st) >= 0 && st.st_size > 16 * 1024) {
        SceUID fd = sceIoOpen(UR0_LOG, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) sceIoClose(fd);
    }

    blog("=== bootstrap: module_start 被调用（说明插件确实加载了） ===");

    SceUID thid = sceKernelCreateThread("snapsync_boot", boot_thread,
                                        0x10000100, 0x4000, 0, 0x10000000, NULL);
    if (thid < 0) {
        blog("建线程失败 0x%08X", (unsigned)thid);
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

/* 占位，满足 crt0 链接检查 */
int main(void) { return 0; }
