#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""doc_audit.py — LinTOS 文档只读体检.

只检查、只输出报告，⛔ 绝不修改/删除/创建任何文档。
每月定时任务与重要版本发布后跑一次:

    python3 tools/doc_audit.py            # 终端报告
    python3 tools/doc_audit.py -o report.txt   # 另存报告(报告文件除外,不动任何文档)

检查项:
  1. 失效的源码路径引用      —— 文档里 `components/...` / `main/...` 等路径是否真实存在
  2. 过期的版本号            —— 文档里写死的版本 vs lintos_version.h
  3. API 文档是否同步        —— 调 tools/lua_api_doc.py --check (只读)
  4. 新增模块缺少说明        —— 扫 components/*/ 下有 CMakeLists.txt 但模块地图未提及的
  5. 重复内容                —— 文档间相同标题(三级及以上)出现在多处
  6. 矛盾表述                —— 同一文件里版本串不一致等已知易错点
  7. 旧台账/事故日记残留     —— docs/ 下出现 "经验台账"/"LESSONS"/旧路径/日期流水账
  8. 敏感信息泄漏            —— docs/ 下出现服务器 IP / 密钥路径 / token
  9. AI 读取顺序             —— 开发总索引必须含四类文档且有固定顺序

退出码: 0=无严重问题(可含 WARN), 1=存在 ERROR 项。
"""
import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOCS = os.path.join(ROOT, "docs")

CORE_DOCS = [
    "开发总索引.md", "需求与约束.md", "操作手册.md", "已知问题.md",
    "模块地图.md", "API完整参考手册.md", "Lua应用.md", "UI模块.md",
    "硬件配置.md", "系统开发.md", "综合手册.md", "应用约束.md",
]
ADR_DOCS = ["adr/README.md", "adr/ADR-001-深睡外设隔离与音频自愈.md",
            "adr/ADR-002-运行时与分发选型.md"]
GEN_API = "手册/API完整参考手册.md"          # 生成工具的固定输出, 保留
VERSION_H = "components/system/os/include/lintos_version.h"

errors, warns, infos = [], [], []


def rd(rel):
    p = os.path.join(ROOT, rel)
    if not os.path.exists(p):
        return ""
    with open(p, encoding="utf-8", errors="replace") as f:
        return f.read()


# ---- 1. 失效源码路径 ----
PATH_RE = re.compile(r"`((?:components|main|apps|tools|server|dist|store|system_image)/[A-Za-z0-9_\-./]+?\.(?:c|h|cpp|lua|py|sh|php|json|csv|md|bin|lf|txt|yml))`")
PLACEHOLDER = ("xxx", "/x.lua", "hello.lua", "app.lua", "page_xxx", "<同名>", "*")
seen_paths = set()
for name in CORE_DOCS + [GEN_API]:
    for ln, line in enumerate(rd(os.path.join("docs", name)).split("\n"), 1):
        # 明确标注为「旧路径 / 已不存在 / 不要再用」的行是有效历史说明, 跳过
        if any(k in line for k in ("旧路径", "已不存在", "不要再", "不再使用")):
            continue
        for p in PATH_RE.findall(line):
            if p in seen_paths or any(x in p for x in PLACEHOLDER):
                continue
            seen_paths.add(p)
            if not os.path.exists(os.path.join(ROOT, p)):
                warns.append("[失效路径] docs/%s:%d → %s" % (name, ln, p))

# ---- 2. 过期版本 ----
vh = rd(VERSION_H)
m_pub = re.search(r'LINTOS_VERSION_PUBLIC\s+"([^"]+)"', vh)
m_str = re.search(r'LINTOS_VERSION_STR\s+"([^"]+)"', vh)
pub = m_pub.group(1) if m_pub else "?"
full = m_str.group(1) if m_str else "?"
for name in CORE_DOCS:
    for ln, line in enumerate(rd(os.path.join("docs", name)).split("\n"), 1):
        if re.search(r"2\.0\.0 LinTOS 固件", line) or "现 **2.0.0**" in line:
            errors.append("[过期版本] docs/%s:%d 仍写 2.0.0, 真值 %s" % (name, ln, full))
        if "LinTOS 1.0" in line and "适用" in line:
            warns.append("[过期版本] docs/%s:%d 出现 '适用 LinTOS 1.0'" % (name, ln))

# ---- 3. API 文档同步(只读 --check) ----
try:
    r = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "lua_api_doc.py"), "--check"],
                       cwd=ROOT, capture_output=True, text=True, timeout=60)
    if r.returncode == 0:
        infos.append("[API] 生成文档与源码一致: " + r.stdout.strip().split("\n")[0])
    else:
        errors.append("[API] 文档与源码不一致, 需重跑 tools/lua_api_doc.py: " + r.stdout.strip()[:200])
except Exception as e:
    warns.append("[API] 无法执行 --check: %s" % e)

# ---- 4. 新增模块缺少说明 ----
map_txt = rd("docs/模块地图.md")
for grp in ["drivers", "services", "system", "engines", "ui", "libs", "tools"]:
    base = os.path.join(ROOT, "components", grp)
    if not os.path.isdir(base):
        continue
    for d in os.listdir(base):
        if not os.path.isdir(os.path.join(base, d)):
            continue
        if not os.path.exists(os.path.join(base, d, "CMakeLists.txt")):
            continue
        if d not in map_txt and d not in ("test",):
            warns.append("[新增模块] components/%s/%s 有 CMakeLists.txt 但模块地图未提及" % (grp, d))

# ---- 5. 重复标题(跨文档) ----
head_owner = {}
for name in CORE_DOCS:
    for ln, line in enumerate(rd(os.path.join("docs", name)).split("\n"), 1):
        m = re.match(r"^#{2,4}\s+(.+?)\s*$", line)
        if not m:
            continue
        t = re.sub(r"\s+", "", m.group(1))
        if len(t) < 8:
            continue
        if t in head_owner and head_owner[t][0] != name:
            errors.append("[重复标题] '%s' 同时出现在 docs/%s 与 docs/%s" % (
                m.group(1)[:30], head_owner[t][1], name))
        else:
            head_owner[t] = (name, name)

# ---- 6. 矛盾: 版本号自述 ----
for name in CORE_DOCS:
    txt = rd(os.path.join("docs", name))
    vers = set(re.findall(r"LinTOS\s*(\d+\.\d+(?:\.\d+)?)", txt))
    vers.discard(pub)
    if len(vers) > 1:
        infos.append("[版本并存] docs/%s 出现多个版本号 %s (可能均属历史叙述,人工确认)" % (name, sorted(vers)))

# ---- 7/8. 旧台账残留 + 敏感信息(只扫公开 docs/, 含 adr/) ----
BANNED = [
    (re.compile(r"经验台账"), "旧台账名 '经验台账'"),
    (re.compile(r"LESSONS"), "旧台账名 'LESSONS'"),
    (re.compile(r"docs/手册/|API手册\.md"), "失效旧路径 'docs/手册/' 或 'API手册.md'"),
    (re.compile(r"\b\d{1,3}(?:\.\d{1,3}){3}:\d{2,5}\b"), "服务器 IP:端口"),
    (re.compile(r"bbk_linit_key|ghp_[A-Za-z0-9]+|一次性\s*PAT|root@"), "凭据/密钥路径"),
]
# 日期流水账: 形如 (2026-12-06) 的事故标注, 只允许 CHANGELOG 有日期
DATE_TAG = re.compile(r"[（(]\s*20\d{2}-\d{2}-\d{2}\s*[）)]")
# 正当豁免: 禁止说明行(⛔/不要/禁止/不存在/残留/grep)本身会提到这些词
GUARD_LINE = re.compile(r"⛔|不要|禁止|不存在|残留|全库无|grep|无\s*`|本工具")
GEN_DOC = "API完整参考手册.md"  # 生成文档, 内容源自源码注释, 不在文档层手改
for name in [os.path.join("docs", n) for n in CORE_DOCS] + [os.path.join("docs", n) for n in ADR_DOCS]:
    for ln, line in enumerate(rd(name).split("\n"), 1):
        if GUARD_LINE.search(line):
            continue
        for pat, label in BANNED:
            if pat.search(line):
                errors.append("[残留/%s] %s:%d" % (label, name, ln))
        if not name.endswith("CHANGELOG.md") and not name.endswith(GEN_DOC) and DATE_TAG.search(line):
            errors.append("[事故日期] %s:%d 公开文档不应写日期流水账" % (name, ln))

# ---- 9. AI 读取顺序 ----
idx = rd("docs/开发总索引.md")
for kw, label in [("需求与约束", "需求与约束"), ("操作手册", "操作手册"),
                  ("已知问题", "已知问题"), ("adr/", "adr/")]:
    if kw not in idx:
        errors.append("[读取顺序] 开发总索引缺少 '%s'" % label)
order = [idx.find(x) for x in ("需求与约束", "操作手册", "已知问题", "adr/")]
if -1 not in order and order == sorted(order):
    infos.append("[读取顺序] 需求与约束 → 操作手册 → 已知问题 → adr/, 符合 §1")
else:
    errors.append("[读取顺序] 四类文档在索引中出现顺序不符合 §1 固定顺序")

# ---- 输出 ----
print("=" * 64)
print("LinTOS 文档体检  |  源码版本 %s (%s)  |  核心文档 %d 份" % (pub, full, len(CORE_DOCS)))
print("=" * 64)
for tag, items in [("ERROR", errors), ("WARN", warns), ("INFO", infos)]:
    if items:
        print("\n[%s] %d 项" % (tag, len(items)))
        for it in items:
            print("  " + it)
if not errors and not warns:
    print("\n✅ 未发现问题")
print("\n说明: 本工具只读, 不删除/重写/合并任何文件。WARN 项需人工核实后再处理。")
sys.exit(1 if errors else 0)
