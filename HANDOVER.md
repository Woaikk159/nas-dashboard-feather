# NAS 仪表盘「Feather 本机监控」交接文档（2026-12-17 最终版）

本文件是 18:13 版交接报告的增补与替代。所有数据均在本机/NAS 实测；凭据不写入本文件。

> 公开仓库版已脱敏：内网 IP、主机名、本机用户路径已替换为 `<NAS_IP>` / `<PC_HOST>` / `<PROJECT_ROOT>` 等占位符，截图中的对应位置也已遮盖。

## 1. 最终需求与结果

- 左侧 Feather 是 **Windows PC（<PC_HOST> / <PC_IP>）** 的监控，不是 NAS 自身。
- 左侧显示：**实际 CPU 频率、实际 CPU 温度、实际 CPU 功耗**（CPU 封装）、**CPU 风扇转速**。**不显示整机功耗/平台估算**；GPU 温度/频率/功耗保留在 GPU 区。
- 右侧 6 张 NAS 卡片仍显示 NAS 自身信息；右侧「温度与系统」标题行右上新增 **NAS 整机功耗（估算）≈39 W**。
- 设备超过 5 秒无遥测：整块左侧 Feather 面板切换为「设备已丢失连接」界面（红色断连图标、主机名、最后通信时间、已断开秒数、重连提示），不显示旧读数；恢复推送后自动回到 LIVE。
- 动画修复：① PC 数值图形平滑、文字只按包刷新；② PC 三张历史曲线不再左右回跳；③ 顶部光带小光球延伸到顶部内容右边界 x=1880（原只到 660，走到时间面板就回卷）；④ 移除时钟每 8.5 秒一次的 RGB 撕裂/错位特效（用户不要），仅保留正常冒号闪烁。
- 约束：极低占用；未引入 HWiNFO/AIDA64/Core Temp 等监控软件或任何常驻 GUI。

## 2. 当前运行状态（2026-12-17 19:30 +08:00）

| 项目 | 状态 |
|---|---|
| PC 推送进程 | PID **42836**（19:22:55 启动；每次推送后回收工作集，实测 WS≈184 KB、Private≈5.3 MB、2 线程/211 句柄） |
| PC 自启 | 计划任务 **FeatherPush**：当前登录用户登录触发，InteractiveToken，`RunLevel=HighestAvailable`，`ExecutionTimeLimit=PT0S`，`MultipleInstancesPolicy=IgnoreNew`，动作 `...\dist\FeatherMonitor.exe --push <NAS_IP>:8091`。**HKCU\...\Run\FeatherPush 已删除**，避免重复启动 |
| 进程 CPU 调度优先级 | `BELOW_NORMAL_PRIORITY_CLASS`（最高权限只是读取温度所需令牌，不是调度优先级） |
| PC exe | `feather-monitor\dist\FeatherMonitor.exe`，152,576 字节，SHA-256 `5DAABCF7047933AC50FE8D0AB0BD307096FD3CFBB5567CF1EAE02DA92256B454` |
| NAS dashboard | `/opt/nas-dashboard/dashboard.py`，97,239 字节，MD5 `98a417771845e0c13260bfb6545e5ca1`（本地与 NAS 一致） |
| NAS 服务 | `nas-dashboard` / `fb-stream` 均 active；UDP 8091 监听；journal 无异常；进程约 80% 单逻辑核（60fps 全屏 Pillow 渲染），属原有水平 |
| NAS 备份 | `/opt/nas-dashboard/dashboard.py.bak`（最初 NAS 本地面板，65,989 B）；`dashboard.py.bak_feather_v1`（18:07 旧 Feather 版，94,023 B） |
| 预览/截图 | `nas-dashboard/preview.png`、`nas-dashboard/work/nas_now.jpg` 已替换为最终版；旧临时图已删除 |
| 源码仓库 | 项目根 `<PROJECT_ROOT>` 已 `git init` 并推送公开仓库：<https://github.com/Woaikk159/nas-dashboard-feather>（`main`，便携 MinGit 2.56.1） |

## 3. 本轮改动的文件

Windows 端（`feather-monitor/`）：
- `src/telemetry.c`
  - 增加 `\Processor Information(*)\Actual Frequency`（剔除 `_Total` / `0,_Total`，逐逻辑核平均）；兜底 `% Processor Performance` × `Processor Frequency`；JSON `cpu_mhz` 使用真实值。
  - 增加 CPU 温度：经已安装的 Intel XTU 驱动 `\\.\iocbios2`，IOCTL `0x89FFE420`，12 字节输入 / 8 字节输出；读 MSR `0x1A2`（TjMax=100）、`0x1B1`（package DTS）→ `TjMax - ((raw>>16)&0x7F)`；`valid = raw>>31`。需要管理员令牌并启用 `SeSystemEnvironmentPrivilege`；失败发 `-1`。仅每秒 1 次 package 读取，不逐核、不新增驱动/服务。
  - 增加 CPU 风扇转速：经已安装的 CPUID HWMonitor 内核驱动服务 `cpuz166`（设备 `\\.\CPUZ166`）做 Super-I/O 端口 I/O；CPU 为 Nuvoton NCT6796D（SIO ID `0xD42A`，掩码后 `0xD420`），HWM 位于 SIO LDN `0x0B`，I/O 基址 = `0x60/0x61` 的值 + 5（`0xA25`），bank 4 的 `0x4C2/0x4C3` 为 CPUFANIN（fan2，直接 RPM）。**不需要运行 HWMonitor GUI**；FeatherMonitor 启动时按需启动/重启 `cpuz166` 服务（管理员）。7 个 fan 读数中 fan[0]=SYSFANIN，fan[1]=CPUFANIN；只发送 `cpu_fan_rpm`（失败 `-1`）。
  - GPU 查询修复：原先 `ReadFile` 在 `WaitForSingleObject(1500)` 前同步阻塞导致超时失效；改为 `PeekNamedPipe` 非阻塞读 + 1000 ms deadline + Terminate+回收。失败后 5 s 冷却、最近成功值缓存 15 s，避免瞬间变回旧型号/`--`。
  - JSON 新增 `cpu_temp`、`cpu_fan_rpm`；`pwr_cpu`、`pwr_cpu_core`、`temp_board` 保留。包约 800 B（MTU 内）。
- `src/telemetry.h`、`README.md`、`tools/make_preview.ps1`、`dist/FeatherMonitor.exe`、`assets/snapshot-*.png`、`preview.png` 同步更新。
- 未改 `monitor.c`：桌面小窗仍用原采样；真实 CPU 频率/温度只用于 `--push` 遥测。

NAS 端（`nas-dashboard/dashboard.py`）：
- 左侧 `_feather_static` / `_feather_dyn`：删除 PC「整机功耗」及 `pc_power_split/PC_BASE_POWER_W/pwr_hist`；`F_PWR` 改为「CPU 实时 CLOCK / TEMP / POWER」三列（CPU 频率 MHz、CPU 温度 °C、CPU 封装功耗 W）+ 底部「CPU 风扇 NNNN RPM」行；`F_CPU` 去掉重复 GHz、90 秒负载图放大；`F_TMP` 只留显卡/主板两行（CPU 温度在主读数）。
- 右侧 `_system_dyn` / C5：标题行右上增加「NAS 整机功耗（估算）」。公式 `RAPL CPU封装(9.06 W) + NAS_BASE_POWER_W(默认30.0 W) ≈ 39 W`；`NAS_BASE_POWER_W` 可由环境变量覆盖。**NAS 实测没有任何整机功耗传感器、无 IPMI/BMC**，该数是工程估算，必须保留“估算”与 `≈`，不要当电表值。
- 动画/数据：
  - `PcFeed` 记录上一包并按实测间隔 EMA 线性过渡（`display_snapshot`）：0.5 s 历史/环形/条连续；**文字数值读最新原始包 `snapshot()`，不是 60fps 插值中间值**（避免数字疯狂滚动）。
  - PC 3 张图用独立 `self._feed_shift`（来自 `feed._last_hist_t`），不再借用 NAS 的 `_chart_shift`（修掉每 0.5 s 的 ±dx 左右回跳）。
  - 离线阈值统一 `PC_OFFLINE_S=5.0`；>5 s 调用 `_feather_offline` 覆盖整块左侧内容。
  - 顶部光带：静态底线 `132→1880`，`bx = 132 + (t*230 % 1748)`；实测光球可到原图 x≈1875 再回卷。
- `preview.png`、`work/nas_now.jpg` 更新；旧 `work/prev_new.png`、`work/live_new.png`、`__pycache__` 删除。

运维脚本（`nas-dashboard/work/`）：
- `ssh_get.py`、`ssh_put.py`、`ssh_run.py` 已去掉明文密码，必须设置 `NAS_SSH_PASSWORD` 环境变量；`ssh_run.py --sudo` 通过 stdin 给 `sudo -S` 传密码，不再把密码拼进远程命令。`work/README.md` 有用法。
- **建议**：旧密码曾在历史脚本/聊天记录出现，正式交接前轮换该 NAS SSH 密码并同步更新环境变量。

## 4. 数据源（最终）

| 指标 | 来源 |
|---|---|
| 实际 CPU 频率 `cpu_mhz` | PDH `Processor Information(*)\Actual Frequency` 每逻辑核平均（~2.3–4.3 GHz 实测变化）；兜底 % Processor Performance × 基频 |
| CPU 温度 `cpu_temp` | Intel XTU 驱动 MSR：`0x1A2` TjMax=100，`0x1B1` package digital readout；需要 admin + `SeSystemEnvironmentPrivilege`；XTU3SERVICE/驱动缺失时 `-1` → `--` |
| CPU 风扇转速 `cpu_fan_rpm` | CPUID HWMonitor 驱动服务 `cpuz166` → `\\.\CPUZ166` IOCTL 端口 I/O → Nuvoton NCT6796D (SIO ID `0xD42A`) HWM I/O 基址 `0xA25` → bank 4 `0x4C2/0x4C3`（fan2/CPUFANIN，直接 RPM）；缺失 `-1` → `--` |
| CPU 功耗 `pwr_cpu` / `pwr_cpu_core` | PDH `\Energy Meter(*)\Power`：`RAPL_Package0_PKG` / `RAPL_Package0_PP0`，mW→W；实测空闲约 70–100 W，随负载变化 |
| GPU 温度/功耗/频率/利用率 | `nvidia-smi.exe --query-gpu=...` 隐藏调用（约 60–100 ms/次，非阻塞 1000 ms×2 尝试；15 s 缓存）；显存总量/利用率可回退 PDH |
| 主板 `temp_board` | 优先 Nuvoton NCT6796D **SYSTIN**（HWM `0x27`，source 1，实测 42–43°C 且会变）；读不到退回 PDH `\Thermal Zone Information(*)\Temperature`（ACPI 区温约 27.9°C，不是 CPU 温度，常不变） |
| NAS 整机功耗 | 无硬件传感器；`CPU封装(package) + NAS_BASE_POWER_W` 估算（默认 30 W，环境变量可改；当前 ≈39 W，注明“估算”） |

阈值/行为：`age<5s` 判在线；离线时整块 Feather 变断连界面；重连自动恢复 LIVE；UDP 明文、无鉴权、无 ACK，只用于可信局域网。

## 5. 验证记录（要点）

- 实际 CPU 频率 UDP 实测：3744 / 3780 / 3869 / 3957 / 4038 / 4190 MHz 等连续变化；修复前固定 3600。
- CPU 温度实测：待机 52–61°C；20 线程 CPU 烤机 12–19 s 升到 65–73°C，卸载后回落；与负载对应。
- 新 exe 提权实测 UDP 包含 `cpu_temp` 字段；GPU 数据完整（NVIDIA GTX 1650 / 38.5–40°C / 1065–1275MHz / 24–28W）。
- CPU 风扇实测：HWMonitor 一次性探针显示 SYSFANIN≈1804、CPUFANIN≈2842 RPM；FeatherMonitor 自己读 NCT6796D 得到 fan0≈1814（SYS）、fan1≈2606–2667（CPU），NAS 左侧 `CPU 风扇 2606 RPM` 实测显示正常。探测后 HWMonitor 已关闭，未常驻。
- 主板温度实测：原 PDH ACPI Thermal Zone TZ00 为 27.9°C 长期不变；改用 NCT6796D SYSTIN（0x27，source 1）后读数为 42–43°C 且随环境变化，NAS 最新截屏的「主板」显示 42.0°C。原 ACPI 只作读不到时的兜底。
- 最终截屏（10:34）：`3307 MHz / 51.0°C / 66.1 W / 风扇 2495 RPM / 主板 42.0°C`；GPU 37.0°C 1095MHz 26.5W；右侧 NAS 整机功耗（估算）`≈ 39 W`；左右无重叠（`nas-dashboard/work/nas_now.jpg`）。
- 动画修复实测（anim-diag 30Hz 抓帧）：PC 网络图从每 0.5 s 左右 ±2–3px 对拉 → 只向左连续滚动（5 帧 +1px 99/100，15 帧 +2px 95/100，30 帧 +4px 90/100）；CPU 环单帧最大跳变 4.17%→0.57%；线程条最大跳变 78px→22px；帧率约 60fps。
- 顶部光带实测：fb-stream 12fps 抓帧，亮点从 x≈630 连续走到原图 x≈1875（x>660 的帧 52/54，x>1800 的帧 3/54 后回卷），修复前仅到 652。
- 断连实测：停止任务 7 秒后抓屏 `offline_test2.png`：整块面板显示「设备已丢失连接」，无旧数据；重新 Run 任务 5 秒后 `recovered.png` 恢复 LIVE 与实时读数。
- 文件校验：exe SHA-256 见上；dashboard md5 本地/NAS 一致；服务 active；journal 无异常。
- 过程证据/临时图保留在默认工作区 `<WORKSPACE>\`（final_live.png、final_preview.png、offline_test2.png、recovered.png、PROGRESS.md），不属于交付仓库。

## 6. 注意/限制

- **CPU 温度依赖已安装的 Intel XTU 及其 `iocbios2.sys` 驱动**（测试机原本已安装/已运行 XTU3SERVICE；本轮未安装新驱动/服务）。XTU 被卸载或驱动未加载时显示 `--`。该硬件接口未文档化，XTU 更新可能改变 IOCTL。
- **CPU 风扇转速依赖 CPUID HWMonitor 安装的 `cpuz166` 内核驱动服务**（本轮一次性运行 HWMonitor 后该驱动留驻；FeatherMonitor 只启动/使用该驱动，不运行 HWMonitor 进程）。驱动服务被移除、芯片不是 Nuvoton NCT6796D 或通道不可用时显示 `--`；目前只针对该主板/芯片验证。
- `--push` 需要启动于管理员令牌（当前由最高权限登录任务 FeatherPush 提供）；普通权限启动则 CPU 温度读到 -1，但其他遥测正常。
- NAS 没有整机功耗硬件传感器（已查 hwmon/thermal/powercap/IPMI）；30 W 平台常数是估算，环境变量可调，不要声称实测整机功率。
- 进程 `BELOW_NORMAL_PRIORITY_CLASS`；若把进程调度优先级改高反而违背低占用目标。
- GPU 查询偶发慢/失败已由非阻塞超时+缓存兜底；如果仍长期 `--`，先检查 `nvidia-smi` 与 GPU 驱动状态、重启 FeatherPush 任务。
- 改 NAS IP：改计划任务 `FeatherPush` 的参数（`--push <新IP>:8091`）；或改 `dashboard.py` 顶部 `NAS_BASE_POWER_W` 环境变量。
- 旧 HWiNFO 试验已终止（HWiNFO_215 服务/驱动在本次之前 12:10 即存在，不属于本轮；HWiNFO_216 已清）。

## 7. 回滚

1. NAS：`sudo systemctl stop nas-dashboard` → 把 `/opt/nas-dashboard/dashboard.py.bak_feather_v1`（或 `.bak` 最初版）覆盖回 `dashboard.py` → `sudo systemctl restart nas-dashboard`。如果代码回滚，请先停 PC 推送，避免旧 dashboard 收到 `cpu_temp` 等新字段（旧代码本来忽略未知字段，兼容）。
2. PC：`schtasks`/任务计划程序停止 `FeatherPush` 任务并 `Stop-Process FeatherMonitor`；从 git 历史或备份源码重建旧 exe；如要恢复旧的 Run 值：`HKCU\...\Run\FeatherPush = "...\FeatherMonitor.exe" --push <NAS_IP>:8091`（旧版没有 CPU 温度，普通权限即可）。
3. 源码：仓库内 `git log` / `git diff` 可回退；NAS 两枚 `dashboard.py.bak*` 与默认工作区 `backup_before_edit\` 保留本轮前源码。
