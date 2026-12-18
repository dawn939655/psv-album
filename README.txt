PSV 相册 · SnapSync —— 安装说明（纯文本版）
==============================================

把 PS Vita 的截图自动传进飞书多维表格，再在 Mac 上用原生相册 App 浏览。
不用拔卡、不用开 Content Manager、不用等电脑。


一、装之前先自查（PSV 这头）
-----------------------------
这四条缺一条就传不上去，先对一遍。前两条是硬前提，不是"建议"：

1. 固件 3.60 或 3.65，并且已经用 Enso 固化（开机直接是破解状态）
   官方 Enso 只到 3.65。3.67 及以上要先用 modoru 降到 3.65；
   出厂固件本身就 >= 3.67 的机器降不下去，那就装不了 Enso，这套也就用不了。
   装了 enso_ex 的也算（它基于 3.65）。
   怎么确认：设置 → 系统信息里看固件版本；开机不跑 HENkaku 也能装 vpk 就是固化了。

2. 装了 iTLS-Enso 3.2.1 或更新（作者 SKGleba，GitHub 上搜 iTLS-Enso）
   为什么必须有：PSV 自带的 SSL 太老，飞书只接受 TLS 1.2，缺这个一定握手失败。
   怎么装：把它的 vpk 拷到卡根目录，VitaShell 里选中按 × 安装 → 打开这个 App →
           选 "Install the full iTLS package" → 等它跑完 → 重启一次机器。
           以前装过的跳过；只装过浏览器那半套的不算，要选 full package。
   怎么验：用机器自带浏览器打开 https://github.com 。能显示页面 = 生效；
           打不开或报证书错误 = 没装好，别往下走，往下一定失败。
   报错对照：装了它还是失败，看 ux0:data/snapsync/snapsync.log，
           出现 0x80431075 就是 TLS 没通，回去重装 iTLS。

3. 截图保存在 ux0:picture/SCREENSHOT（机器设置里截图位置选"内置存储"）
4. Wi-Fi 能上网（vpk 自己直连飞书，不经过电脑也不经过手机）

另外要装的一个 App（不是插件）：VitaShell。拷 vpk 进卡、改 config.ini 都靠它。

不用装什么（省得乱折腾）：NoNpDrm、reF00D、0syscall6、Download Enabler、
kubridge、各种加速 DNS —— 这套东西一个都用不上，装多了反而容易起冲突。

Mac 这头：macOS 12 以上 + 一个飞书账号（要建多维表格）。不需要装任何东西。


二、下载哪两个文件
-------------------
去 Releases 页面下（两个文件都是英文名，后面标了中文）：

  SnapSync-uploader.vpk   SnapSync 上传器  → PSV 端，负责把截图传上去
  PSVAlbum-Mac.zip        PSV 相册       → Mac 端，负责把图拉下来当相册看

仓库里 downloads/ 目录下是同样的两个文件，中文名，随便挑一个地方下。

打不开 GitHub 的话，用百度网盘（一个压缩包，解压就是上面这两个文件加这份说明）：
  链接：https://pan.baidu.com/s/1VF1spEXf0cZnywb7CKOs4g?pwd=tsyr
  提取码：tsyr
  有效期 365 天，到期我就续。

空白配置版 = 里面没有别人的账号信息，装完要自己填 4 个值（见第三步）。
带内置配置的版本会把 app_secret 编译进程序里，谁装谁能扒出来，所以不公开。


三、飞书那边先准备好（最烦的一步，两种做法挑一个）
---------------------------------------------------
做法 A：让豆包替你干
  把 docs/兜不住就让豆包帮你搭.txt 里那段 prompt 复制给豆包，再把这些文件丢给它，
  它会带你建表、建应用、开权限，最后把 4 个值交给你。

做法 B：自己点，大概 10 分钟
  1. 新建多维表格，三个字段：
       游戏  类型选「文本」
       时间  类型选「日期」，带时分秒（存毫秒时间戳）
       截图  类型选「附件」
  2. 打开 open.feishu.cn → 开发者后台 → 创建企业自建应用
  3. 权限管理里加 bitable:app（多维表格读写），创建版本并发布
  4. 回多维表格右上角「…」→ 添加文档应用 → 把应用加进去（不加就没有写权限，最容易漏）
  5. 抄下 4 个值：
       app_id      开发者后台里的 App ID
       app_secret  开发者后台里的 App Secret
       app_token   表格链接 /base/ 后面那串
       table_id    表格链接 ?table= 后面那串


四、PSV 端装 vpk
-----------------
1. PSV 用 USB 连电脑，VitaShell 里按 Select 开启 USB，把 vpk 拷到卡的最外层
2. 拔线，卡插回机器，进 VitaShell，光标移到 vpk 上，按 ×，选 Install
3. 装完回桌面，气泡栏最后会多一个 SnapSync 图标，点开
4. 第一次运行会自己写出 ux0:data/snapsync/config.ini，然后扫一遍截图目录、试传最新 3 张

空白配置版还要多做一步：
  用 VitaShell 打开 ux0:data/snapsync/config.ini，把这四行填上自己的值
      app_id=...
      app_secret=...
      bitable_app=...
      bitable_table=...
  存盘，重开一次 App。

屏幕上的四个数字：
  相册已有    表里现在有多少张
  本次成功    这一轮传上去几张
  本次失败    这一轮失败几张
  第 x/y 张   正在处理第几张

传通之后就不用管了，以后每次截图它自己在后台传。


五、Mac 端装 App
-----------------
1. 解压 PSV相册-Mac版.zip，把 PSV相册.app 拖进「应用程序」
2. 没做公证，第一次会被拦：右键点 App → 打开 → 仍要打开
   （或者终端跑一句：xattr -dr com.apple.quarantine /Applications/PSV相册.app）
3. 把 config/mac-config.json.template 复制成 config.json，填上同样 4 个值，放到
   PSV相册.app/Contents/Resources/config.json
4. 打开 App，点右上「更新图库」，图会下到 ~/Pictures/PSV截图/files

用起来：
  双击看大图，左右方向键或点两侧箭头翻页，ESC 关闭
  大图底部四个按钮：复制图片 / 存储为… / 分享… / 在访达中显示
  右上「全部游戏」可以按游戏名筛选

注意：这个 App 是 Apple 芯片版（arm64）。老款 Intel Mac 打不开，得自己用 source/psv-album/build.sh 编译一份。

微信没有出现在系统分享面板里，想发微信就用「复制图片」，切到微信窗口按 Command+V。

PSV 和 Mac 不需要同时在线，也不用同一个网络。图在飞书表里，Mac 什么时候点更新都行。


六、装完先自测（5 分钟，别跳）
------------------------------
docs/安装自测清单.txt 里是 8 条按顺序的自测，一条只看一个结果。重点先看这三条：

1. PSV 桌面有没有多出 SnapSync 图标（没图标 = vpk 没装上）
2. 点开它，「相册已有」有数字、或者「本次成功」往上跳
   （「本次成功」一直 0、「本次失败」一路涨却没错误码，就是 config.ini 四行没填全）
3. Mac 点「更新图库」，状态行出「同步完成：N 张」，数字和 PSV 上的「相册已有」对得上

这三条过了就等于装好了，后面都是使用。对不上就翻清单里对应的「不对怎么办」。


七、常见问题
-------------
一直失败          先查 iTLS-Enso 装没装，其次看 Wi-Fi、看应用有没有被加进表格
会不会重复传      不会，本地台账 ux0:data/snapsync/known.txt 记着传过哪些
想清空重来        卸掉 SnapSync，删 ux0:data/snapsync/ 和表里的记录
Mac 上拉不到图    config.json 里 4 个值有没有多余的空格
PSV 报 SSL 错误   就是缺 iTLS-Enso
成功 0 失败一路涨  config.ini 四行没填全（这种它不报错，只在日志里记），或应用没被加进这张表
Mac 状态行说什么  只会显示最后一行，想看全量就跑 docs/安装自测清单.txt 末尾那句命令


八、目录
---------
downloads/    两个安装包
config/       两份配置模板（PSV 的 ini、Mac 的 json）
docs/         安装说明、安装自测清单、让豆包帮你搭的 prompt（都是 txt）
source/       PSV 上传器（C / VITASDK）、Mac 相册（Swift / AppKit）源码
screenshots/  小红书那套图，想转发直接拿

从源码构建：PSV 端用 VITASDK 跑 cmake + make；Mac 端 build.sh 里一行 swiftc。


说明
------
给自己用的一套东西，整理出来顺手分享。
装、改、二次分发都随意，留个出处就行。
