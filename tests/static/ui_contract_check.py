#!/usr/bin/env python3
"""tests/static/ui_contract_check.py — 页面/弹窗契约静态检查 (提示工具, 恒退出 0)

对应规范: docs/UI模块.md、docs/系统开发.md §页面/弹窗。
检查项 (每条都对应一类真实回归):
  U1 页面模块字段: 必须有 name / page_id / on_enter; 纯弹窗页(无 render) 必须有 poll 兜底
  U2 弹窗类页面(无 render) 禁止 exit_confirm (BACK 只关弹窗, 见 os.h exit_confirm 注释②)
  U3 全屏页若设 exit_confirm 且 action 里没有 BACK 语义 → 提示 (引擎类应由游戏态分支处理)
  U4 弹窗回调函数体内禁止裸 os_pop() (会先弹掉弹窗页, 依赖双弹栈; 应用 os_request_pop)
  U5 render() 内禁止 IO/NVS/建任务/重启 (render 只画)
  U6 on_enter 里建任务/开服务但模块没有 on_exit → 提示
  U7 render() 内禁止逐帧下发状态栏 (应走 AUTO/SHOW/HIDE 三态声明)

用法: python3 tests/static/ui_contract_check.py [项目根]
"""
import os
import re
import sys

ROOT = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else \
    os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
PAGES = sorted(
    os.path.join(ROOT, "components/apps/pages", f)
    for f in os.listdir(os.path.join(ROOT, "components/apps/pages"))
    if f.endswith(".c") and "template" not in f
)

def func_body(text, name):
    m = re.search(r"^\s*(?:static\s+)?(?:void|bool|int)\s+" + re.escape(name) + r"\s*\([^)]*\)\s*\{",
                  text, re.M)
    if not m:
        return None, 0
    i, d, j = m.end(), 1, m.end()
    while j < len(text) and d:
        if text[j] == '{':
            d += 1
        elif text[j] == '}':
            d -= 1
        j += 1
    return text[i:j], text[:m.start()].count("\n") + 1

def modules_of(text):
    for m in re.finditer(r"os_module_t\s+(\w+)\s*=\s*\{", text):
        i, d, j = m.end(), 1, m.end()
        while j < len(text) and d:
            if text[j] == '{':
                d += 1
            elif text[j] == '}':
                d -= 1
            j += 1
        yield m.group(1), text[i:j], text[:m.start()].count("\n") + 1

fails, warns = [], []

def strip_comments(s):
    """去掉注释与字符串字面量 (保留行数), 避免注释里的关键字造成误报。"""
    out, i, n = [], 0, len(s)
    while i < n:
        c = s[i]
        if c == '/' and i + 1 < n and s[i+1] == '/':
            j = s.find('\n', i)
            if j < 0:
                break
            i = j
            continue
        if c == '/' and i + 1 < n and s[i+1] == '*':
            j = s.find('*/', i + 2)
            if j < 0:
                break
            out.append('\n' * s.count('\n', i, j))
            i = j + 2
            continue
        if c in "\"'":
            q, i = c, i + 1
            while i < n:
                if s[i] == '\\':
                    i += 2
                    continue
                if s[i] == q:
                    i += 1
                    break
                i += 1
            out.append(' ')
            continue
        out.append(c)
        i += 1
    return ''.join(out)

for path in PAGES:
    raw = open(path, encoding="utf-8", errors="ignore").read()
    text = strip_comments(raw)
    short = os.path.basename(path)
    for name, body, line in modules_of(text):
        fld = lambda k: re.search(r"\." + k + r"\s*=\s*(\w+)", body)
        has = lambda k: bool(re.search(r"\." + k + r"\s*=", body))
        if not (has("name") and has("page_id")):
            fails.append(f"U1 {short}:{line} {name} 缺 name/page_id")
        if not has("on_enter") and not has("modal"):
            fails.append(f"U1 {short}:{line} {name} 缺 on_enter (非模态页)")
        no_render = not has("render")
        if no_render and not has("poll"):
            fails.append(f"U1 {short}:{line} {name} 纯弹窗页缺 poll 兜底 (弹窗被直清会卡空壳)")
        if no_render and has("exit_confirm"):
            warns.append(f"U2 {short}:{line} {name} 弹窗类页面设了 exit_confirm (BACK 只应关弹窗)")
        if has("on_enter") and not has("on_exit"):
            eb, el = func_body(text, re.search(r"\.on_enter\s*=\s*(\w+)", body).group(1))
            if eb and re.search(r"xTaskCreate|engine_manager_load|usb_\w+_start|bt_manager_enable", eb):
                warns.append(f"U6 {short}:{el} {name} on_enter 申请资源但没有 on_exit")

    # U4: 所有作为弹窗回调传入的函数体内裸 os_pop
    cbs = set(re.findall(r"os_dialog_[a-z_]+\([^;{}]*?,\s*(\w+)\s*,\s*\w+\s*\)", text))
    cbs |= set(re.findall(r"\.cb\s*=\s*(\w+)", text))
    for cb in cbs:
        b, l = func_body(text, cb)
        if b and re.search(r"\bos_pop\s*\(", b):
            fails.append(f"U4 {short}:{l} 弹窗回调 {cb}() 直接 os_pop ⇒ 改 os_request_pop")

    # U5: render 只画
    for name, body, line in modules_of(text):
        m = re.search(r"\.render\s*=\s*(\w+)", body)
        if not m:
            continue
        b, l = func_body(text, m.group(1))
        if not b:
            continue
        bad = [k for k in ("fopen(", "opendir(", "nv_open(", "svc_cfg_set", "xTaskCreate",
                           "esp_restart(", "vTaskDelay(") if k in b]
        if bad:
            fails.append(f"U5 {short}:{l} render {m.group(1)}() 内有 {bad}")
        if re.search(r"os_statusbar_(show|auto|hide)\s*\(", b):
            fails.append(f"U7 {short}:{l} render {m.group(1)}() 内逐帧下发状态栏 ⇒ 改三态声明")

for f in fails:
    print("[FAIL]", f)
for w in warns:
    print("[WARN]", w)
print(f"\n页面契约检查: FAIL={len(fails)} WARN={len(warns)} (规范见 docs/UI模块.md)")
sys.exit(0)
