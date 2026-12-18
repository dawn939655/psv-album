#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把飞书多维表格「PSV 截图相册」里的图片下载到本机，供 Mac 相册 App 使用。"""
import json, os, sys, urllib.request, urllib.parse, time

HERE = os.path.dirname(os.path.abspath(__file__))
CFG = json.load(open(os.path.join(HERE, "config.json"), encoding="utf-8"))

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


def token():
    body = json.dumps({"app_id": CFG["app_id"], "app_secret": CFG["app_secret"]}).encode()
    raw, _ = req(BASE + "/open-apis/auth/v3/tenant_access_token/internal", body)
    d = json.loads(raw)
    if d.get("code") != 0:
        raise SystemExit("取 token 失败: %s" % d)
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
            raise SystemExit("读表失败: %s" % d)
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

    out, n_new = [], 0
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
    print("同步完成：%d 张（新下载 %d 张）" % (len(out), n_new), flush=True)


if __name__ == "__main__":
    main()
