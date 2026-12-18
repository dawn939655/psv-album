#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把飞书多维表格「PSV 截图相册」里的图片下载到本机，供 Mac 相册 App 使用。"""
import json, os, sys, urllib.request, urllib.parse, time

HERE = os.path.dirname(os.path.abspath(__file__))
CFGP = os.path.join(HERE, "config.json")

try:
    CFG = json.load(open(CFGP, encoding="utf-8"))
except FileNotFoundError:
    raise SystemExit("找不到 config.json，路径应该是: " + CFGP)
except Exception as e:
    raise SystemExit("config.json 格式不对（多半是引号或逗号漏了）: %s" % e)

_NEED = ("app_id", "app_secret", "app_token", "table_id")
_miss = [k for k in _NEED if not str(CFG.get(k) or "").strip()]
if _miss:
    raise SystemExit("config.json 里这 %d 项还没填: %s（文件: %s）"
                     % (len(_miss), ", ".join(_miss), CFGP))

BASE = "https://open.feishu.cn"
ROOT = os.path.expanduser(CFG["local_dir"])
FILES = os.path.join(ROOT, "files")
META = os.path.join(ROOT, "metadata.json")


def req(url, data=None, headers=None, method=None):
    h = {"Content-Type": "application/json; charset=utf-8"}
    if headers:
        h.update(headers)
    r = urllib.request.Request(url, data=data, headers=h, method=method)
    with urllib.request.urlopen(r, timeout=30) as resp:
        return resp.read(), resp.headers


def explain(d, what):
    """把飞书的错误码翻译成一句人话，别让新手看 JSON。"""
    code = d.get("code")
    hint = {
        10003: "app_id 或 app_secret 是空的/抄错了",
        10014: "app_secret 抄错了（多了空格或漏了字符）",
        1254003: "app_token 不对（多维表格链接里 base/ 后面那串）",
        1254004: "table_id 不对（链接里 table= 后面那串）",
        1254005: "这张表不存在，可能被删了",
        91403: "应用还没有这张表的权限：打开多维表格 → 右上角「…」→ 添加文档应用",
        1254302: "应用还没有这张表的权限：打开多维表格 → 右上角「…」→ 添加文档应用",
    }.get(code)
    if hint:
        return "%s失败：%s（错误码 %s）" % (what, hint, code)
    return "%s失败：错误码 %s %s" % (what, code, d.get("msg", ""))


def token():
    body = json.dumps({"app_id": CFG["app_id"], "app_secret": CFG["app_secret"]}).encode()
    raw, _ = req(BASE + "/open-apis/auth/v3/tenant_access_token/internal", body)
    d = json.loads(raw)
    if d.get("code") != 0:
        raise SystemExit(explain(d, "登录飞书"))
    return d["tenant_access_token"]


def all_records(tk):
    url = "%s/open-apis/bitable/v1/apps/%s/tables/%s/records/search?page_size=500" % (
        BASE, CFG["app_token"], CFG["table_id"])
    hdr = {"Authorization": "Bearer " + tk}
    out, page = [], None
    while True:
        body = {"page_size": 500}
        if page:
            body["page_token"] = page
        raw, _ = req(url, json.dumps(body).encode(), hdr)
        d = json.loads(raw)
        if d.get("code") != 0:
            raise SystemExit(explain(d, "读表"))
        data = d["data"]
        out.extend(data.get("items", []))
        page = data.get("page_token")
        if not data.get("has_more"):
            break
    return out


def main():
    os.makedirs(FILES, exist_ok=True)
    tk = token()
    items = all_records(tk)
    print("表里 %d 条记录" % len(items), flush=True)
    if not items:
        raise SystemExit("表是空的：先在 PSV 上打开 SnapSync 传一张，或者检查 config.json 的 table_id 是不是指向了这张表")

    out, n_new, n_bad = [], 0, 0
    for it in items:
        f = it.get("fields", {})
        game = f.get("游戏")
        if isinstance(game, list):
            game = "".join(x.get("text", "") for x in game if isinstance(x, dict))
        ts = f.get("时间")
        if not isinstance(ts, (int, float)):
            continue
        shots = f.get("截图") or []
        tok = None
        for s in shots:
            if isinstance(s, dict) and s.get("file_token"):
                tok = s["file_token"]
                break
        if not tok:
            continue

        # 先看本机有没有
        name = None
        for ext in (".png", ".jpg", ".jpeg"):
            p = os.path.join(FILES, tok + ext)
            if os.path.exists(p):
                name = tok + ext
                break
        if name is None:
            url = "%s/open-apis/drive/v1/medias/%s/download" % (BASE, urllib.parse.quote(tok))
            try:
                raw, hdrs = req(url, None, {"Authorization": "Bearer " + tk})
            except Exception as e:
                n_bad += 1
                print("下载失败 %s: %s" % (tok, e), flush=True)
                continue
            ct = (hdrs.get("Content-Type") or "").lower()
            ext = ".png" if "png" in ct else ".jpg"
            name = tok + ext
            with open(os.path.join(FILES, name), "wb") as fp:
                fp.write(raw)
            n_new += 1
            print("下载 %d/%d %s" % (n_new, len(items), name), flush=True)

        out.append({"game": game or "PSV", "ts": int(ts), "file": name, "token": tok})

    out.sort(key=lambda x: -x["ts"])
    json.dump({"updated": time.strftime("%Y-%m-%d %H:%M:%S"), "items": out},
              open(META, "w", encoding="utf-8"), ensure_ascii=False, indent=1)
    if n_bad and not out:
        raise SystemExit("一张都没下下来（%d 张全失败），多半是应用没有这张表的「下载」权限" % n_bad)
    print("同步完成：%d 张（新下载 %d 张%s）"
          % (len(out), n_new, "，%d 张失败" % n_bad if n_bad else ""), flush=True)


if __name__ == "__main__":
    main()
