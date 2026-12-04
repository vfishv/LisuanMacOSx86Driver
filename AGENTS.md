# AGENTS.md — Lisuan G100 macOS 驱动项目的工作约定

> 这份文件给所有接手的人（包括 AI）：先读，再动手。

## 0. 第一原则：少猜，先查源码

**任何“试试看”之前，先回答：Linux 驱动或参考实现里有没有现成答案？**

| 问题类型 | 先查这里 |
|---|---|
| 寄存器字段/时序/初始化顺序 | `~/Downloads/Lisuan/.../lisuangpu-dkms-262.2.0.56/`（Linux 驱动源码） |
| 显示/flip/plane/CRTC 行为 | `display/crtc/disp_plane.c`、`disp_pipe.c`、`disp_crtc.c`、`disp_device.c`、`display/register/*.h` |
| macOS 侧 fb/accel/注册方式 | `~/Documents/GitHub/nvidia-macos-driver`（`kexts/NVRMFB`、`kexts/NVRM/accel`） |
| 本项目的实测结论 | `ls-kext/REF-MAP.md`（Y-xx）、`HANDOFF.md`、`Lisuan-路线图与进度总览.md` |

经验教训（0.9.86–0.9.94）：连续 9 版在猜“PLNS 写不进”，最后答案是 Linux 源码里的
`Sw_Flip_En` + `Sw_Flip_Trig`（shadow 寄存器）。**先读源码能省掉整轮重启。**

## 1. 铁律

1. 任何会写硬件的版本：先出清单（改什么、判据、风险、回退），经用户批准再写代码；
2. kext 不能卸载 ⇒ 每次上机都要冷启动（关机 → 拔 AC 30 秒 → 开机）；
3. 先装、再断电开机；开机后用 `kmutil showloaded` 核对版本与 UUID；
4. 只读探针优先；一次只引入一个未知；每版给明确判据；
5. 负结果也是成果——写进 `REF-MAP` 与 `HANDOFF`，并更正之前错误的结论。

## 2. 当前状态入口

- 交接：`ls-kext/HANDOFF.md`
- 实测索引：`ls-kext/REF-MAP.md`
- 进度：`Lisuan-路线图与进度总览.md`
- 自有 fb 评估：`Lisuan-P1-自有fb评估清单.md`

## 0.1 反乱试协议（2026-11-12 起强制）

### 规则

1. **每个上机版本必须带“依据”段**（install 脚本头部 `# 依据:`），至少引用一种来源：
   - Linux 源码 `file:line`；
   - 反汇编 `0x地址`（gf.ko / libvulkan_gf.so）；
   - 抓包 `文件 + offset`；
   - 离线模型（`job_model.py` 等）且该模型能复现抓包。
2. **有格式改动（描述符/环布局/PTE/包）时，先让模型逐字节复现抓包**，再改代码；
   模型对不上就不改。
3. **派生修正与探索实验必须分版本**：
   - 修正版：每个改动都有引用，判据单一；
   - 探索版：头部标 `探索`，列出每个变体与对应未知点，且不得混入“修正”。
4. **不允许**“同一版本里既修 bug 又换参数碰运气”。
5. **负结果必须转化**：失败的变体写进 `REF-MAP` 的更正段，并转成离线任务；
   没有新证据不得重复提交同类变体。

### 闸门（构建/安装前必须通过）

```bash
python3 tools/grounding_gate.py <版本号>
```

检查：install 头部有依据段、来源可识别、REF-MAP 有该版本条目、
探索版不与修正混版。失败即禁止构建与安装。

### 教训（触发本协议的实例）

- 0.9.116 的 type=0/2 变体无抓包/源码依据，属于探索，却与修正混在同版；
- 0.9.115 的窗口 VA 假设被 d2 bug 污染，等于未验证；
- 正确做法见 0.9.118：先用 `job_model.py` 复现抓包 0x00–0x3C，再改 d2。

## 3. Git 提交信息约定（2026-12-05 起强制）

- 所有 `git commit` 提交说明必须采用 **英文 + 中文** 双语格式：先写完整英文标题与正文，再紧跟空行与对应中文标题与正文，**中文按英文逐段、逐条严格对齐**。
- 除非用户明确要求，否则只做本地 `git commit`，不自动 `git push`。
