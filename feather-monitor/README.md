# Feather — 极轻系统硬件监控

一枚安静悬浮在 Windows 桌面的原生硬件状态小部件。单文件 **149 KB**，推送模式常驻内存约 **1–5 MB**，不用 Electron、不套浏览器。

同一程序还支持无窗口的 **`--push <NAS_IP>:8091`** 模式：每秒向 NAS 面板推送本机遥测，包括真实 CPU 频率、CPU 温度、CPU 功耗、CPU 风扇转速、GPU 温度/功耗和内存/网络/磁盘数据。

![Feather Monitor 预览](preview.png)

## 功能一览

- **处理器**：总占用环形仪表、每线程负载条、实时频率、核心/线程数、90 秒历史曲线
- **显卡**：利用率、专用显存占用与进度条；型号和显存容量自动识别
- **内存**：占用率、已用/总量、可用量
- **网络**：活动物理网卡的下载/上传速率与双线历史曲线（自动排除 WFP、QoS 等虚拟筛选器）
- **存储**：磁盘读/写速率；各固定分区的容量、已用比例与进度条
- **两种形态**：完整面板与可一键收起的精简横条，均支持高 DPI 缩放
- **推送模式（--push）**：无窗口运行，每秒 UDP 推送 JSON；给 NAS 仪表盘左侧的「Feather 本机监控」供数
- **桌面集成**：拖动移动、置顶、托盘图标、开机自启、刷新间隔（0.5 / 1 / 2 / 5 秒）、记住位置与模式
- **单一小文件**：绿色免安装，直接双击运行

## 实测占用

测试机：Intel Core i7-12700KF（12 核 20 线程）/ 32 GB 内存 / NVIDIA GeForce GTX 1650 4 GB（nvidia-smi 读数）/ Windows 11 build 26300 / 1920×1080 @ 100% DPI。

| 项目 | 实测结果 |
| --- | --- |
| 可执行文件 | 149 KB（152,576 字节），单文件 |
| 运行工作集（--push，1 秒刷新） | 约 0.2–4 MB（每次推送后主动回收冷页，实测波动） |
| 私有提交（--push） | 约 5–8 MB |
| 收起到托盘 / `--minimized` | 工作集约 0.3–2.8 MB，**停止全部采样**；隐藏 6 秒内 CPU 增量 0 ms |
| CPU 占用（--push，1 秒刷新） | 20 秒窗口约 0.78% 单逻辑核；整机 20 线程归一约 **0.039%**；进程为 BELOW_NORMAL_PRIORITY_CLASS |
| 单次刷新耗时 | 采样约 1.5 ms + 绘制约 2.3 ms + 上屏约 0.1 ms ≈ **4 ms** |
| 线程 / 句柄 | 2 线程 / 约 211 句柄 |
| 运行依赖 | Windows 系统 DLL；桌面模式不调用 nvidia-smi；`--push` 可选调用系统 PATH 中的 nvidia-smi 读取 GPU 传感器 |

> 不同 CPU 核心数、显卡驱动与系统版本下数值会有差异；核心结论是“几乎不占 CPU、内存为个位数 MB”。

## 快速开始

直接双击运行：

```text
dist\FeatherMonitor.exe
```

首次启动会出现在屏幕右上角。

| 操作 | 效果 |
| --- | --- |
| 按住顶部区域拖动 | 移动面板（自动限制在当前显示器工作区内） |
| 点击右上角 `—` 或双击顶部 | 在完整面板与精简横条之间切换 |
| 点击右上角 `×` | 收起到托盘（**不退出**；首次会有气泡提示） |
| 右键面板任意位置 / 右键托盘图标 | 打开菜单：显示/隐藏、精简模式、始终置顶、开机自启、刷新间隔、退出 |
| 左键单击托盘图标 | 显示 / 隐藏面板 |
| 菜单中的“退出 Feather” | 真正退出进程 |

说明：再次双击 exe 不会重复启动多个实例，而是把已有面板唤到前台（若在托盘则重新显示）。

## 命令行选项

```text
FeatherMonitor.exe [--minimized] [--reset-position] [--compact]

FeatherMonitor.exe --push <主机[:端口]>
FeatherMonitor.exe --snapshot <文件.png> [--scale 2] [--compact] [--samples 18] [--interval 150]
FeatherMonitor.exe --dump <文件.json>
FeatherMonitor.exe --help
```

- `--minimized`：启动后只驻留托盘，点击托盘或再次运行 exe 才显示面板（开机自启使用此参数）
- `--reset-position`：忽略已保存位置，重新放到主屏右上角
- `--snapshot`：不显示窗口，按当前真实读数直接导出一张带透明阴影的 PNG（默认 2 倍分辨率，约耗时 4 秒）
- `--dump`：采样约 2 秒并写出 JSON 读数，便于脚本集成或排查
- `--push <主机[:端口]>`：无窗口常驻，先做一次基线采样，之后约每 1 秒向目标 UDP 端口（省略端口时默认 **8091**）发送一包 UTF-8 JSON；仅 IPv4，无 ACK/重传。与桌面托盘模式互不影响，不经过单实例互斥

### 推送到 NAS 面板

本机部署用「任务计划程序」的 **FeatherPush** 登录任务（最高权限，`HighestAvailable`）启动：

```text
dist\FeatherMonitor.exe --push <NAS_IP>:8091
```

最高权限只用于读取真实 CPU 温度所需的 Intel XTU 驱动接口；进程自身被设为 `BELOW_NORMAL_PRIORITY_CLASS`，不会抢占前台程序。NAS 端由 `../nas-dashboard/dashboard.py` 监听 UDP 8091，把本机数据画到左侧「Feather」面板。**旧的 HKCU Run\FeatherPush 值已移除**，避免下次登录重复启动。

遥测包字段（约 800 B/包，位于 1500 B MTU 内）：`t="pc"`、`seq`、`host`、`uptime`；CPU：`cpu_name`、`cpu_total`、`cpu_cores`、`cpu_threads`、`cpu_mhz`、`threads[]`；GPU：`gpu_name`、`gpu_util`、`gpu_mem_used/gpu_mem_total`、`gpu_temp`、`gpu_power`、`gpu_clock`；内存：`mem_pct`、`mem_total`、`mem_used`、`mem_avail`；网络/磁盘：`net_name`、`net_down`、`net_up`、`disk_read`、`disk_write`、`disk_active`、`vols[]{l,label,used,total}`；功耗/温度：`pwr_cpu`、`pwr_cpu_core`、`temp_board`、`cpu_temp`、`cpu_fan_rpm`。不可用的传感器发 `-1`（面板显示 `--`）。UDP 为明文、无鉴权，只适合可信局域网；不要把端口暴露到公网。

`assets\snapshot-full.png` 与 `assets\snapshot-compact.png` 就是由 `--snapshot` 直接生成的。

## 指标与数据来源

| 指标 | 读取方式 |
| --- | --- |
| CPU 总占用 | `GetSystemTimes` 差值 |
| 实际 CPU 频率（--push） | PDH `\Processor Information(*)\Actual Frequency`，剔除 `_Total` 实例后对逻辑核求平均；读不到时用 `% Processor Performance` × 基频兜底 |
| 每线程占用 | `NtQuerySystemInformation(SystemProcessorPerformanceInformation)`，最多绘制 64 个线程条 |
| CPU 频率 / 型号 / 物理核心数 | `CallNtPowerInformation(ProcessorInformation)`、注册表、`GetLogicalProcessorInformationEx` |
| GPU 利用率 | PDH `\GPU Engine(*)\Utilization Percentage`，按引擎类型求和后取最忙引擎（与任务管理器口径一致） |
| GPU 专用显存 | PDH `\GPU Adapter Memory(*)\Dedicated Usage`，取已用专用显存最大的适配器 |
| 显卡型号 / 显存总量 | 显示适配器类注册表键（`DriverDesc`、`HardwareInformation.qwMemorySize`） |
| 内存 | `GlobalMemoryStatusEx` |
| 网络速率 | `GetIfTable2`，只选以太网 / WLAN / WWAN 物理网卡，排除 WFP、QoS、虚拟交换机等筛选器行 |
| 磁盘读写速率 | PDH `\PhysicalDisk(_Total)\Disk Read Bytes/sec`、`Disk Write Bytes/sec` |
| 固定分区 | 逻辑驱动器枚举 + `GetDiskFreeSpaceExW`，每 5 秒刷新，最多展示 3 个 |
| 自身占用 | `GetProcessMemoryInfo` 工作集 + `GetProcessTimes`（按逻辑处理器数归一） |
| CPU 封装/核心功耗（--push） | PDH `\Energy Meter(*)\Power`：`RAPL_Package0_PKG` → `pwr_cpu`、`RAPL_Package0_PP0` → `pwr_cpu_core`（mW→W） |
| 实际 CPU 温度（--push） | 通过已安装的 Intel XTU 驱动 `\\.\iocbios2` 的 MSR 接口读 `0x1A2`（TjMax）与 `0x1B1`（package digital readout）；公式 `TjMax - ((raw>>16)&0x7F)`；需要提权并启用 `SeSystemEnvironmentPrivilege`。不可用时发 `-1`，面板显示 `--` |
| CPU 风扇转速（--push） | 通过已安装的 CPUID HWMonitor 驱动服务 `cpuz166` 读 Nuvoton NCT6796D Super-I/O HWM：SIO ID `0xD42A`（NCT6796D），HWM 基址 = SIO `0x60/0x61` + 5；bank 4 的 `0x4C2/0x4C3` 为 CPUFANIN（直接 RPM）。只读，不需要运行 HWMonitor；服务/芯片不可用发 `-1` |
| 主板温度 `temp_board`（--push） | 优先 Nuvoton NCT6796D Super-I/O 的 **SYSTIN**（HWM 寄存器 `0x27`，source 1，实测 42–43°C）；读不到时退回 PDH `\Thermal Zone Information(*)\Temperature`（ACPI 区温约 27.9°C，**不是 CPU 温度且可能长期不变**） |
| GPU 温度/功耗/频率（--push） | 隐藏调用 `nvidia-smi.exe --query-gpu=...`（约 60–100 ms/次，非阻塞读超时 1000 ms × 2 次；失败缓存最近成功值 15 秒）；取不到时退回 PDH/注册表，温度/频率/功耗显示 `--` |

所有计算都在本机完成，不记录日志、不读取进程名或窗口标题。桌面界面不发网络请求；`--push` 仅向命令行指定的 UDP 地址每秒发送一包明文遥测，不访问其他网络。

## 为什么能这么轻

- **纯 C + Win32 + GDI+**：直接编译为单个 149 KB 的 `FeatherMonitor.exe`，不引入 .NET、Qt、Electron 等运行时。
- **不调用 NVML**：桌面模式的 GPU 利用率和专用显存用 Windows 自带的 PDH 计数器 + 注册表识别，内存保持个位数。`--push` 每秒隐藏调用一次 nvidia-smi 读 GPU 温度/功耗，用超时与最近成功值缓存兜底。
- **无动画循环**：只在每次刷新定时器触发、鼠标悬停或切换模式时重绘；静态背景、卡片、文字全部预渲染并缓存，每帧只画动态元素。
- **隐藏即休眠**：收起到托盘后停掉全部定时器，不做任何采样、重绘或轮询。
- **主动回收冷页**：每次上屏后位图已交由 DWM 合成，因此定期 `SetProcessWorkingSetSize(-1,-1)` 让系统回收冷页，并在进程优先级上使用 `BELOW_NORMAL_PRIORITY_CLASS`，不与前台程序抢资源。
- **分层窗口直出**：GDI+ 以预乘 Alpha 渲染到 32 位 DIB，再由 `UpdateLayeredWindow` 一次上屏，自带透明圆角与柔和阴影。

## 配置、自启与卸载

- 设置保存在 `%APPDATA%\FeatherMonitor\settings.ini`：`compact`、`topmost`、`interval_ms`、`x`、`y`。删除整个 `%APPDATA%\FeatherMonitor` 目录即可恢复默认（右上角、完整模式、1 秒刷新、置顶）。
- 开机自启由菜单开关，写入当前用户的 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`，值名为 `FeatherMonitor`（命令为 `"exe路径" --minimized`）。取消勾选即删除该值；移动 exe 后重新勾选一次即可更新路径。
- 本机的 NAS 推送不使用上面的桌面自启项，而是登录任务 `FeatherPush`（最高权限）运行 `--push <NAS_IP>:8091`。**改 NAS IP 时需同步改该任务的参数**（任务计划程序 → FeatherPush → 操作 → 编辑参数）。
- 程序绿色免安装：取消自启后删除 `FeatherMonitor.exe`，再按需删除 `%APPDATA%\FeatherMonitor` 配置目录，即卸载干净。

## 限制与说明

- 仅支持 **Windows 10 / 11 64 位**。
- 桌面小窗仍只显示占用类指标；温度/功耗/风扇只由 `--push` 模式采集并送往 NAS 面板。**CPU 温度依赖本机已安装的 Intel XTU 驱动（iocbios2.sys）且需要管理员令牌**；XTU 被卸载或驱动未加载时 `cpu_temp=-1`、面板显示 `--`。**CPU 风扇转速依赖 CPUID HWMonitor 安装的 `cpuz166` 驱动服务**（按需启动，不运行 GUI）；该服务不存在或芯片不是已适配的 Nuvoton NCT6796D（或风扇通道不可用）时 `cpu_fan_rpm=-1`、面板显示 `--`。CPU 功耗依赖 Energy Meter RAPL（部分 CPU/虚拟机不支持）。`--push` 每包约 800 字节、无 ACK/重传；NAS 接收端超过 5 秒未收包会把整块 Feather 面板切成「设备已丢失连接」，重连后自动恢复。
- GPU 数据依赖 Windows 10 起的 GPU 性能计数器；个别精简系统、虚拟机或老旧驱动上不可用时，显卡卡片会显示型号或降级为 0% / “显存 —”，其余指标不受影响。
- 仅展示**固定磁盘**分区，最多 3 个；U 盘、光驱、网络映射盘不会出现。
- 多显卡环境不做逐卡拆分：GPU 利用率显示所有适配器中最忙的引擎，显存显示已用专用显存最大的适配器。
- 网络卡片只展示当前主用的一张物理网卡（按累计流量选择）；多个网卡同时大流量时不会相加。
- 不采集进程列表、不显示每进程资源占用（这类功能需要频繁枚举进程，会显著增加开销）。

## 从源码构建

环境：MinGW-w64 GCC（WinLibs UCRT 构建，实测 GCC 16.2）含 `windres`、PowerShell 5.1。本机 `gcc` 不在 PATH 时，脚本会自动在 WinGet 安装目录中查找。

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1
```

产物为 `dist\FeatherMonitor.exe`，脚本末尾会打印其运行期 DLL 列表（均为 Windows 系统组件）。

其他脚本：

```powershell
# 重新生成多尺寸图标 assets\feather.ico 与 assets\icon256.png
powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_icon.ps1

# 重新生成 2x 快照（需先构建 exe），再合成 preview.png
dist\FeatherMonitor.exe --snapshot assets\snapshot-full.png --scale 2
dist\FeatherMonitor.exe --snapshot assets\snapshot-compact.png --scale 2 --compact
powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_preview.ps1
```

## 目录结构

```text
feather-monitor/
├─ dist/FeatherMonitor.exe      # 可直接运行的成品（149 KB）
├─ preview.png                  # 展示横幅
├─ src/
│  ├─ main.c                    # 窗口、分层渲染上屏、托盘、菜单、配置、CLI
│  ├─ monitor.c / monitor.h     # CPU / GPU / 内存 / 网络 / 磁盘 / 分区 / 自身占用采集
│  ├─ render.c / render.h       # GDI+ 布局与绘制、静态底图缓存、PNG 导出
│  ├─ layout.c / layout.h       # 完整 / 精简布局与按钮命中区域
│  ├─ telemetry.c / telemetry.h  # --push：UDP 遥测、实际频率、CPU 温度/风扇、GPU 超时查询
│  ├─ resource.h / app.rc       # 图标与版本信息资源
├─ assets/
│  ├─ feather.ico               # 多尺寸应用与托盘图标
│  ├─ icon256.png               # 图标源图
│  ├─ snapshot-full.png         # 完整面板 2x 快照
│  └─ snapshot-compact.png      # 精简横条 2x 快照
├─ tools/
│  ├─ make_icon.ps1             # 生成图标
│  └─ make_preview.ps1          # 合成 preview.png
├─ build.ps1                    # 一键构建脚本
└─ README.md
```

NAS 端代码（UDP 接收、framebuffer 仪表盘）位于同级目录 `../nas-dashboard/`。
