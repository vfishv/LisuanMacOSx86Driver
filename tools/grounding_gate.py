#!/usr/bin/env python3
"""上机前“依据闸门”。

用法： python3 tools/grounding_gate.py <version>   （例如 0.9.120）
通过条件（全部满足）：
  1. ls-kext/install-<version>.sh 头部有 “依据:” 段；
  2. 依据段至少引用一种来源：源码 file:line / 反汇编 0x地址 / 抓包 offset / 模型文件；
  3. ls-kext/REF-MAP.md 里有该版本的条目；
  4. 若版本头注明“探索”，必须同时列出每个变体及其“未知点”，且不得与派生修正混在同一版本。
失败时退出码 1，禁止构建/安装。
"""
import os, re, sys

ver = sys.argv[1] if len(sys.argv) > 1 else ''
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
inst = os.path.join(root, 'ls-kext', f'install-{ver}.sh')
refmap = os.path.join(root, 'ls-kext', 'REF-MAP.md')

def fail(msg):
    print(f'GATE FAIL: {msg}')
    sys.exit(1)

if not ver: fail('缺少版本号')
if not os.path.exists(inst): fail(f'找不到 {inst}')
s = open(inst, encoding='utf-8', errors='ignore').read()
head = s[:4000]

m = re.search(r'依据[:：](.*?)(?:\n#\s*需要 root|\n# ══|\Z)', head, re.S)
if not m: fail('安装脚本头部没有 “依据:” 段')
ev = m.group(1)
kinds = {
    '源码': r'源码|lisuan_vm\.c|lisuan_device\.c|gf_job\.c|gf\.ko|disp_|crtc|ring',
    '反汇编': r'0x[0-9A-Fa-f]{4,}',
    '抓包': r'抓包|ring_V1|b2-gce|offset 0x|0x[0-9A-Fa-f]{2,} ',
    '模型': r'job_model|模型|spv_fixups|drv_isa|matrix',
}
hit = [k for k, p in kinds.items() if re.search(p, ev)]
if not hit: fail('“依据:” 段没有引用任何来源（源码/反汇编/抓包/模型）')

if ver not in open(refmap, encoding='utf-8', errors='ignore').read():
    fail(f'REF-MAP.md 没有 {ver} 的条目')

# 探索版规则
if re.search(r'探索|exploratory', head):
    if not re.search(r'未知|unknown|变体', head):
        fail('标为“探索”的版本必须列出未知点/变体')
    if re.search(r'修正|fix|bug', head):
        fail('探索版不得混入“修正”类改动；请拆成两版')

print(f'GATE PASS: {ver} 依据={",".join(hit)}；REF-MAP 有条目')
