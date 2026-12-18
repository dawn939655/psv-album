/* 探针 B：不链接 crt0/libc，只用 SceIofilemgr 写文件，验证库依赖假说 */
#include <psp2/io/fcntl.h>

int module_start(unsigned int argc, const void *args);
int module_stop(unsigned int argc, const void *args);

int module_start(unsigned int argc, const void *args)
{
    (void)argc; (void)args;
    const char *m = "probe2: 零依赖模块在 SceShell 里跑起来了\n";
    int fd = sceIoOpen("ur0:tai/probe2.log", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) {
        int n = 0; while (m[n]) n++;
        sceIoWrite(fd, m, (unsigned)n);
        sceIoClose(fd);
    }
    return 0;
}

int module_stop(unsigned int argc, const void *args) { (void)argc; (void)args; return 0; }
