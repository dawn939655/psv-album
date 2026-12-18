PSV 相册 · SnapSync —— 安装说明（纯文本版）
==============================================

把 PS Vita 的截图传到飞书多维表格，再在 Mac 上用原生相册 App 浏览。
PSV 直连飞书：不用拔卡、不用开 Content Manager、不用电脑中转。

压缩包里是这 6 个文件，先认一下：
  iTLS-Enso-v3.2.1.vpk   别人做的补丁（作者 SKGleba），PSV 必装，见第一步
  SnapSync-上传器.vpk      PSV 端，负责把截图传上去
  PSV相册-Mac版.zip        Mac 端，负责把图拉下来当相册看
  安装说明.txt             这份
  安装自测清单.txt         装完照着过一遍，5 分钟
  兜不住就让豆包帮你搭.txt  不想自己点飞书后台就把它丢给豆包


第 0 步：确认你的机子能不能用（30 秒，先过这条）
-------------------------------------------------
两条都是硬前提，不是建议：

1. 固件 3.60 或 3.65，并且已经 Enso 固化（开机就是破解状态）
   官方 Enso 只到 3.65。3.67 及以上要先用 modoru 降到 3.65；
   出厂固件本身就 >= 3.67 的机器降不下去，那这套就用不了，别浪费时间。
   装的是 enso_ex 也算。
   怎么确认：设置 → 系统信息 看固件版本；开机不跑 HENkaku 也能装 vpk，就是固化了。

2. 装好了 VitaShell（拷文件、装 vpk、改配置都靠它）
   这是基础工具，不算这套东西的一部分，没有就先装。

这两条不满足，后面每一步都会「看着正常但一直失败」，而且报错不会告诉你原因。


第一步：给 PSV 装 iTLS-Enso（必须整套装上，跳不过）
---------------------------------------------------
为什么非装不可：PSV 自带的 SSL 太老，飞书只认 TLS 1.2。
缺这个，上传 100% 失败，屏幕上只写「本次失败 1」，不告诉你原因——这是最坑的一处。

这个补丁是 SKGleba 做的，我原样放在包里，作者主页：
  https://github.com/SKGleba/iTLS-Enso
想装更新版就自己去 releases 下，覆盖安装不会坏。

怎么装（四步，别跳）：
1. 把 iTLS-Enso-v3.2.1.vpk 拷到卡的最外层（ux0: 根目录）
2. PSV 上进 VitaShell，光标移到这个 vpk 上，按 × → Install，等它装完
3. 回桌面，气泡栏里会多一个 iTLS-Enso 图标，点开
4. 选第一项 "Install the full iTLS package"，等进度跑完，然后重启一次机器

菜单里三个选项，只记第一个：
  第 1 项  Install the full iTLS package   ← 选这个，整套都装
  第 2、3 项 是拆开装的（只装浏览器模块 / 只装证书），别只装这两项，传不上去
以前装过 iTLS 但不确定装没装整套 → 重新选第一项再装一遍，支持覆盖。

装完一定要验（别跳，30 秒）：
  用机器自带浏览器打开 https://example.com
  能显示 "Example Domain" 那一页 = TLS 通了，iTLS 生效
  打不开、或报证书/安全错误 = 没装成，回去重装，别继续往下走
  注：有人拿 github.com 试，这条不稳——github 在国内时通时不通，PSV 自带
  浏览器又是十年前的，页面重、容易白屏。github 打不开不代表 iTLS 没装好，
  别拿它当唯一判据。iTLS 装好之后，上传器连飞书是用同一套 TLS，不受影响。

报错对照：
  上传一直失败，日志 ux0:data/snapsync/snapsync.log 里出现 0x80431075
  → 就是 TLS 没通，回来重装 iTLS，这是最典型的那种失败
  出现 0x8002D003 / 0x80024804 → 关机重开一次再试


第二步：飞书那边准备好（最烦的一步，两种做法挑一个）
-----------------------------------------------------
做法 A：让豆包替你干（推荐，省事）
  把「兜不住就让豆包帮你搭.txt」里那段 prompt 整段复制给豆包，再把这些文件丢给它，
  它会带你建表、建应用、开权限，最后把 4 个值交给你。

做法 B：自己点，大概 10 分钟
  1. 新建多维表格，三个字段：
       游戏  类型选「文本」
       时间  类型选「日期」，带时分秒（存毫秒时间戳）
       截图  类型选「附件」
  2. 打开 open.feishu.cn → 开发者后台 → 创建企业自建应用
  3. 权限管理里加 bitable:app（多维表格读写），创建版本并发布
  4. 回多维表格右上角「…」→ 添加文档应用 → 把应用加进去
     （不加就没有写权限，这一步最容易漏）
  5. 抄下这几个值：
       app_id        开发者后台里的 App ID
       app_secret    开发者后台里的 App Secret
       app_token     表格链接 /base/ 后面那串
       table_id      表格链接 ?table= 后面那串

PSV 端的配置文件里，后两个叫 bitable_app / bitable_table；
Mac 端叫 app_token / table_id。指的是同两样东西，别弄混。


第三步：PSV 装 SnapSync 上传器
------------------------------
1. PSV 用 USB 连电脑，VitaShell 里按 Select 开启 USB，把 SnapSync-上传器.vpk 拷到卡最外层
2. 拔线，卡插回机器，进 VitaShell，光标移到 vpk 上按 ×，选 Install
3. 装完回桌面，气泡栏最后会多一个 SnapSync 图标，先别急着点
4. 第一次运行会自己写出 ux0:data/snapsync/config.ini，但里面是空的，得先填

填配置：用 VitaShell 打开 ux0:data/snapsync/config.ini，这四行都要有值
      app_id=...
      app_secret=...
      bitable_app=...
      bitable_table=...
存盘，然后打开 SnapSync。

屏幕上四个数字：
  相册已有    表里现在有多少张
  本次成功    这一轮传上去几张
  本次失败    这一轮失败几张
  第 x/y 张   正在处理第几张

成功会弹绿条「上传成功」。传通之后就不用管了，以后每次截图它在后台自己传。
反面例子：成功一直是 0、失败一路涨、也没有 E 错误码——这基本就是 config.ini
四行没填全（这种情况它不报错，只在日志里记一句）。


第四步：Mac 装相册 App
----------------------
1. 解压 PSV相册-Mac版.zip，把「PSV相册.app」拖进「应用程序」
2. 没做公证，第一次会被拦：右键点 App → 打开 → 仍要打开
   （或者终端跑一句：xattr -dr com.apple.quarantine /Applications/PSV相册.app）
3. 把 config/mac-config.json.template 复制成 config.json，填上同样那 4 个值，放到
   PSV相册.app/Contents/Resources/config.json
4. 打开 App，点右上「更新图库」，图会下到 ~/Pictures/PSV截图/files

用起来：
  双击看大图，左右方向键或点两侧箭头翻页，ESC 关闭
  大图底部四个按钮：复制图片 / 存储为… / 分享… / 在访达中显示
  右上「全部游戏」可以按游戏名筛选

注意：这个 App 是 Apple 芯片版（arm64）。老款 Intel Mac 打不开，得自己用
source/psv-album/build.sh 编译一份。

微信不在系统分享面板里（微信没做这个扩展），发微信就先点「复制图片」，
切到微信窗口按 Command+V 粘贴。

PSV 和 Mac 不需要同时在线，也不用同一个网络。图在飞书表里，Mac 什么时候点更新都行。


第五步：装完先自测（5 分钟，别跳）
----------------------------------
docs/安装自测清单.txt 是 9 条按顺序的自测，一条只看一个结果。
最先看这三条：

1. PSV 桌面有没有多出 SnapSync 图标（没图标 = vpk 没装上）
2. 点开它，「相册已有」有数字、或者「本次成功」往上跳
   （成功一直 0、失败一路涨却没错误码 = config.ini 四行没填全）
3. Mac 点「更新图库」，状态行出「同步完成：N 张」，数字和 PSV 上「相册已有」对得上

这三条过了就等于装好了。对不上就翻清单里对应的「不对怎么办」。


常见问题
---------
一直失败           先回第一步：iTLS 装的是不是 full package，浏览器能开 github 吗；
                   其次看 Wi-Fi、看应用有没有被加进表格
报 0x80431075      TLS 没通，重装 iTLS-Enso，选 Install the full iTLS package
成功 0 失败一路涨  config.ini 四行没填全（这种它不报错，只在日志里记），
                   或者应用没被加进这张表
会不会重复传       不会，本地台账 ux0:data/snapsync/known.txt 记着传过哪些
想清空重来         卸掉 SnapSync，删 ux0:data/snapsync/ 和表里的记录
Mac 拉不到图       config.json 里 4 个值有没有多余的空格
Mac 状态行说什么   只会显示最后一行；想看全量就跑：
                   /usr/bin/python3 "/Applications/PSV相册.app/Contents/Resources/sync.py"
3.67 以上能装吗    官方 Enso 只到 3.65，降不下去就用不了这套


在哪儿下载 / 会不会失效
------------------------
GitHub（推荐，能拿到最新版）：
  https://github.com/dawn939655/psv-album
  首页 Releases 里能直接下三个安装文件，或者下整包 PSVAlbum-Bundle.zip

打不开 GitHub 就用百度网盘（同一个包，6 个文件，iTLS 的 vpk 也在里面）：
  链接：https://pan.baidu.com/s/1z9bMBOPSGgndXAcAcl3uKg?pwd=wnqk
  提取码：wnqk
  有效期 365 天。文件名叫 PSV相册-安装包-v1.2.zip，
  网盘里 v1.1 和更早的旧包别下，那几份的 iTLS 验证句写的还是 github.com。

iTLS-Enso 的官方地址（想自己核对版本用）：
  https://github.com/SKGleba/iTLS-Enso/releases


目录
-----
downloads/    三个安装文件（含 iTLS-Enso.vpk）
config/       两份配置模板（PSV 的 ini、Mac 的 json）
docs/         安装说明、安装自测清单、让豆包帮你搭的 prompt（都是 txt）
source/       PSV 上传器（C / VITASDK）、Mac 相册（Swift / AppKit）源码
screenshots/  小红书那套图，想转发直接拿

从源码构建：PSV 端用 VITASDK 跑 cmake + make；Mac 端 build.sh 里一行 swiftc。


关于包里那个 iTLS-Enso.vpk
---------------------------
它不是我写的，作者是 SKGleba（https://github.com/SKGleba/iTLS-Enso）。
原样放在包里，是为了省你一步找文件的功夫，没有做任何修改。
这个项目仓库里没有写开源许可证，所以：
  · 自己装、转给朋友装机器，没问题
  · 想商用、想再打包分发，先去作者那儿问清楚


说明
-----
给自己用的一套东西，整理出来顺手分享。
装、改、二次分发都随意，留个出处就行。
