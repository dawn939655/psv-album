/*
 * netprobe —— 零 crt0 模块，只做一件事：验证「在 SceShell 里加载网络库之后，
 * 一个 import 了 SceNet / SceHttp / SceSsl 的模块能不能真的跑起来」。
 *
 * 结果写到 ur0:tai/netprobe.log，每步一行，返回码用 0x%08X 形式。
 */

#include <psp2/types.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/cpu.h>
#include <psp2/net/net.h>
#include <psp2/net/http.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/modulemgr.h>

#define SCE_KERNEL_START_SUCCESS 0
#define SCE_KERNEL_START_FAILED  2

#define LOGPATH "ur0:tai/netprobe.log"

static char net_mem[64 * 1024] __attribute__((aligned(64)));

static int s_len(const char *s) { int n = 0; while (s[n]) n++; return n; }

static void w(const char *tag, int num, unsigned int hex, int hex_valid)
{
    char line[192];
    int o = 0, n = 0;
    while (tag[n] && o < 120) line[o++] = tag[n++];
    if (num >= 0) {
        char tmp[12]; int i = 0, v = num;
        if (v == 0) tmp[i++] = '0';
        while (v > 0 && i < 11) { tmp[i++] = (char)('0' + v % 10); v /= 10; }
        while (i > 0) line[o++] = tmp[--i];
        for (int k = 0; k < 3; k++) line[o++] = ' ';
    }
    if (hex_valid) {
        const char *H = "0123456789ABCDEF";
        line[o++] = '0'; line[o++] = 'x';
        for (int i = 28; i >= 0; i -= 4) line[o++] = H[(hex >> i) & 0xF];
        for (int k = 0; k < 3; k++) line[o++] = ' ';
    }
    line[o++] = '\n';

    SceUID fd = sceIoOpen(LOGPATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) { sceIoWrite(fd, line, (SceSize)o); sceIoClose(fd); }
}

static int probe_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;

    w("netprobe: 线程起来了", -1, 0, 0);

    SceNetInitParam p;
    p.memory = net_mem;
    p.size   = (int)sizeof(net_mem);
    p.flags  = 0;

    int r = sceNetInit(&p);
    w("sceNetInit      -> ", -1, (unsigned)r, 1);

    r = sceHttpInit(256 * 1024);
    w("sceHttpInit     -> ", -1, (unsigned)r, 1);

    int tmpl = sceHttpCreateTemplate("snapsync-probe/1.0", SCE_HTTP_VERSION_1_1, 1);
    w("createTemplate  -> ", tmpl, (unsigned)tmpl, 1);

    int conn = -1;
    if (tmpl >= 0) {
        conn = sceHttpCreateConnectionWithURL(tmpl, "http://open.feishu.cn/", 0);
        w("createConn      -> ", conn, (unsigned)conn, 1);
    }

    if (conn >= 0) {
        int req = sceHttpCreateRequestWithURL(conn, SCE_HTTP_METHOD_GET, "http://open.feishu.cn/", 0);
        w("createRequest   -> ", req, (unsigned)req, 1);
        if (req >= 0) {
            int sr = sceHttpSendRequest(req, NULL, 0);
            w("sendRequest     -> ", -1, (unsigned)sr, 1);
            int status = 0;
            if (sceHttpGetStatusCode(req, &status) >= 0) w("httpStatus      -> ", status, 0, 0);
            sceHttpDeleteRequest(req);
        }
        sceHttpDeleteConnection(conn);
    }
    if (tmpl >= 0) sceHttpDeleteTemplate(tmpl);

    w("netprobe: 结束", -1, 0, 0);
    return sceKernelExitDeleteThread(0);
}

int module_start(SceSize argc, const void *args);
int module_stop(SceSize argc, const void *args);

int module_start(SceSize argc, const void *args)
{
    (void)argc; (void)args;
    w("netprobe: module_start", -1, 0, 0);

    SceUID th = sceKernelCreateThread("netprobe", probe_thread, 0x10000100, 0x4000, 0,
                                      SCE_KERNEL_CPU_MASK_USER_ALL, NULL);
    if (th < 0) { w("netprobe: 建线程失败 ", -1, (unsigned)th, 1); return SCE_KERNEL_START_FAILED; }
    sceKernelStartThread(th, 0, NULL);
    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void *args) { (void)argc; (void)args; return 0; }
