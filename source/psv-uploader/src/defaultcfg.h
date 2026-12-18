#ifndef DEFAULT_CFG_H
#define DEFAULT_CFG_H
/* 内置默认配置：ux0:data/snapsync/config.ini 不存在时自动写出 */
#define DEFAULT_CFG_TEXT "# snapsync 配置（飞书相册版）\n" \
"# 位置：ux0:data/snapsync/config.ini\n" \
"\n" \
"enabled=1\n" \
"\n" \
"# 几秒扫一次截图目录\n" \
"poll_seconds=3\n" \
"\n" \
"# 装机前的旧截图要不要补传：0=只传新的（推荐），1=全补\n" \
"upload_existing=0\n" \
"\n" \
"# 单张上限（KB）\n" \
"max_kb=4096\n" \
"\n" \
"# 监视目录，可以写多条\n" \
"watch=ux0:picture/SCREENSHOT\n" \
"# watch=ux0:data/Screenie\n" \
"\n" \
"# 模式：bitable = 写进「PSV 截图相册」多维表格（不弹消息，图片墙）\n" \
"#       feishu  = 旧版，一张张发聊天消息\n" \
"mode=bitable\n" \
"\n" \
"# ---------------- 飞书应用凭据（已配好，不用改） ----------------\n" \
"app_id=\n" \
"app_secret=\n" \
"\n" \
"# ---------------- 相册（多维表格）地址 ----------------\n" \
"bitable_app=\n" \
"bitable_table=\n" \
"\n" \
"# ---------------- 旧版聊天模式才会用到（留着备用） ----------------\n" \
"receive_id=\n" \
"receive_type=chat_id\n" \
"\n"
#endif
