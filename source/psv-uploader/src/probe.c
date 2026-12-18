/* 探针模块：只依赖最基础的库，用来判断 taiHEN 到底有没有加载 *main 里的插件 */
#include <psp2/io/fcntl.h>
#include <psp2/types.h>
#include <string.h>

static void w(const char *path, const char *msg)
{
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, msg, (SceSize)strlen(msg));
        sceIoClose(fd);
    }
}

int module_start(SceSize argc, const void *args)
{
    (void)argc; (void)args;
    w("ur0:tai/probe.log", "probe: module_start 跑起来了（说明 *main 里的插件确实被加载）\n");
    w("ux0:data/snapsync/probe.log", "probe: module_start 跑起来了（ux0 这条能写说明卡也挂好了）\n");
    return 0;
}

int module_stop(SceSize argc, const void *args)
{
    (void)argc; (void)args;
    return 0;
}

int main(void) { return 0; }
