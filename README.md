# nas-dashboard-feather

为飞牛 NAS（fnOS / Debian，tty1 + `/dev/fb0`）做的全屏监控仪表盘，加一枚配套的 Windows 原生遥测推送端 Feather。

- **左侧 Feather**：Windows PC 的实时监控（实际 CPU 频率、CPU 温度、CPU 功耗、CPU 风扇转速、GPU 温度/频率/功耗、内存、网络、存储）。
- **右侧卡片**：NAS 自身状态（时钟、资源、网络、存储池、温度与系统、流量），其中新增 **NAS 整机功耗（估算）**。
- **断线保护**：PC 停止推送超过 5 秒，整个左侧面板变成「设备已丢失连接」；恢复推送后自动回到 LIVE。
- 原生 C 的 Windows 小工具 + Python/Pillow 的 NAS framebuffer 渲染，**没有 Electron、浏览器或额外的重型监控软件**。

> 公开仓库版已脱敏：内网 IP、主机名、本机路径在文档中用 `<NAS_IP>` / `<PC_HOST>` 等占位符表示，截图中的对应位置也已遮盖。

![NAS 仪表盘预览](nas-dashboard/preview.png)

## 目录

| 路径 | 作用 |
| --- | --- |
| [`feather-monitor/`](feather-monitor/) | Windows 原生 C 监控小工具。桌面小窗 + `--push <主机[:端口]>` 无窗口 UDP 遥测 |
| [`nas-dashboard/dashboard.py`](nas-dashboard/dashboard.py) | NAS 端：监听 UDP 8091，1920×1080 帧缓冲渲染；含 PcFeed、动画、断线界面 |
| [`nas-dashboard/fb_stream.py`](nas-dashboard/fb_stream.py) | 可选的 8090 MJPEG/快照网页镜像 |
| [`nas-dashboard/*.service`](nas-dashboard/) | systemd 单元（`nas-dashboard`、`fb-stream`） |
| [`nas-dashboard/work/`](nas-dashboard/work/) | 脱敏后的 SSH 部署辅助脚本（环境变量）与最终截图 |
| [`HANDOVER.md`](HANDOVER.md) | 交接：数据源、实测验证、限制、回滚 |

## 数据流

```
Windows PC (FeatherMonitor.exe --push <NAS_IP>:8091)
   │   UDP 8091, ~1 包/秒, ~800 B UTF-8 JSON
   ▼
NAS: dashboard.py (PcFeed) ──► 左侧 Feather 面板（/dev/fb0 → tty1）
NAS: Stats()                  ──► 右侧 NAS 卡片
```

### 左侧关键指标来源

| 指标 | 来源 |
| --- | --- |
| 实际 CPU 频率 | Windows PDH `Processor Information(*)\Actual Frequency`（逐逻辑核平均）；读不到时 `% Processor Performance` × 基频兜底 |
| CPU 温度 | 通过已安装的 Intel XTU 驱动 `\\.\iocbios2` 读 MSR `0x1A2`/`0x1B1` 的真实 package DTS 温度；需要管理员令牌 + `SeSystemEnvironmentPrivilege`；不可用时 `--` |
| CPU 功耗 | PDH `\Energy Meter(*)\Power` 的 RAPL Package0 PKG / PP0 |
| CPU 风扇转速 | 已安装的 CPUID HWMonitor 驱动服务 `cpuz166` 提供 I/O 端口访问；读 Nuvoton NCT6796D（SIO ID `0xD42A`）Super-I/O HWM 的 bank 4 `0x4C2/0x4C3`（fan2 = CPUFANIN，直接 RPM）。不运行 HWMonitor 界面；驱动服务或芯片不可用时显示 `--` |
| 主板温度 | 同一 Nuvoton NCT6796D Super-I/O 的 **SYSTIN**（HWM 寄存器 `0x27`，source 1；实测 42–43°C 且会变化）；不可用时退回 PDH ACPI Thermal Zone（约 28°C，非主板专用传感器，可能长期不变） |
| GPU 温度/功耗/频率 | `nvidia-smi.exe` 隐藏查询（非阻塞 1000 ms 超时 × 2，失败冷却 5 秒、最近成功值缓存 15 秒） |
| 内存 / 网络 / 磁盘 / 分区 | Win32 / PDH / IP Helper；详见 [feather-monitor/README.md](feather-monitor/README.md) |
| NAS 整机功耗（估算） | NAS 无整机功耗传感器；`RAPL CPU 封装 + NAS_BASE_POWER_W`（默认 30 W，环境变量可改），当前约 **≈39 W**，界面标注“估算” |

## 部署

### 1. NAS 端（root）

前置：fnOS / Debian 12、systemd、`/dev/fb0` 与 `/dev/tty1`、Python 3 + numpy + Pillow、字体 DejaVu Sans / Hack / Noto Sans CJK。
默认画布固定为 1920×1080（`dashboard.py` 顶部的 `W, H`）。把以下命令里的 `<NAS_IP>` 换成你自己的 NAS 局域网 IP。

```bash
sudo apt-get update
sudo apt-get install -y python3-pil python3-numpy fonts-dejavu-core fonts-hack fonts-noto-cjk

sudo mkdir -p /opt/nas-dashboard
sudo cp nas-dashboard/dashboard.py nas-dashboard/fb_stream.py nas-dashboard/reset_tty.py /opt/nas-dashboard/
sudo cp nas-dashboard/nas-dashboard.service nas-dashboard/fb-stream.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now nas-dashboard fb-stream
```

- `nas-dashboard` 直接写 `/dev/fb0`（tty1，60 fps）；`fb-stream` 是**可选**的只读网页镜像，监听 8090。
- 看日志：`journalctl -u nas-dashboard -f`；网页镜像：`http://<NAS_IP>:8090/`（`/snapshot.jpg` 单帧、`/stats` JSON）。不要把 8090 或 8091 暴露到公网。
- 分辨率不同：改 `dashboard.py` 顶部的 `W, H`；UDP 端口冲突：给服务加环境变量 `FEATHER_UDP_PORT`（PC 端 `--push` 端口同步改）。
- 手动生成预览/抓当前画面（不动 tty）：`sudo python3 /opt/nas-dashboard/dashboard.py --preview /tmp/preview.png`、`sudo python3 /opt/nas-dashboard/dashboard.py --capture /tmp/live.png`。

### 2. Windows 端

仓库里已有构建好的 `feather-monitor/dist/FeatherMonitor.exe`（152,576 字节，Windows 10/11 x64）。需要重新编译时：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File feather-monitor\build.ps1
```

编译环境：MinGW-w64 GCC/windres（README 实测 GCC 16.2）+ PowerShell 5.1。运行推送端：

```powershell
feather-monitor\dist\FeatherMonitor.exe --push <NAS_IP>:8091
```

**CPU 温度需要管理员权限**（通过已安装的 Intel XTU 驱动 `iocbios2` 读 CPU 数字温度传感器）；CPU 风扇转速也需要管理员权限（通过已安装的 CPUID HWMonitor 驱动服务 `cpuz166` 读 Nuvoton NCT6796D 的 Super-I/O 传感器，**不需要运行 HWMonitor 界面**）。推荐用任务计划程序的登录任务启动。用**以管理员身份运行**的 PowerShell 执行（路径按实际位置改）：

```powershell
$exe = (Resolve-Path .\feather-monitor\dist\FeatherMonitor.exe).Path
$act = New-ScheduledTaskAction -Execute $exe -Argument '--push <NAS_IP>:8091'
$trg = New-ScheduledTaskTrigger -AtLogOn -User $env:USERNAME
$pr  = New-ScheduledTaskPrincipal -UserId "$env:USERDOMAIN\$env:USERNAME" -LogonType Interactive -RunLevel Highest
Register-ScheduledTask -TaskName FeatherPush -Action $act -Trigger $trg -Principal $pr -Force
Start-ScheduledTask -TaskName FeatherPush
```

`RunLevel Highest` 是读传感器用的权限；程序自己会把 CPU 调度优先级设为 `BELOW_NORMAL_PRIORITY_CLASS`。
如果不用任务计划，直接在管理员终端运行 `.\feather-monitor\dist\FeatherMonitor.exe --push <NAS_IP>:8091` 也可以；普通权限下仍能推其他遥测，CPU 温度与风扇转速显示 `--`。
没有 NVIDIA 显卡会自动跳过 `nvidia-smi`（GPU 温度/功耗显示 `--`）；没装 Intel XTU 同理 CPU 温度 `--`；没有 CPUID HWMonitor 的 `cpuz166` 驱动服务同理 CPU 风扇转速 `--`。

### 3. 验证

1. `systemctl is-active nas-dashboard fb-stream` 应输出两行 `active`。
2. 在 Windows 启动 push，等 2–3 秒；NAS 屏幕左侧应显示 `LIVE`、主机名和 CPU 温度/频率/CPU 功耗/CPU 风扇转速。
3. 关掉 Windows 上的 FeatherMonitor 超过 5 秒，整块左侧应变成「设备已丢失连接」；再启动推送应自动恢复。
4. `curl http://<NAS_IP>:8090/stats` 看镜像状态。

SSH 辅助脚本不再保存地址或密码：设置 `NAS_HOST`、`NAS_USER`（默认 `a`）与 `NAS_SSH_PASSWORD` 环境变量后使用；详见 [nas-dashboard/work/README.md](nas-dashboard/work/README.md)。

## 已知边界

- CPU 温度接口依赖本机已安装的 Intel XTU / `iocbios2.sys`，未新增内核驱动；XTU 被卸载或驱动未加载时显示 `--`。
- CPU 风扇转速接口依赖 CPUID HWMonitor 安装的 `cpuz166` 驱动服务。当前只要服务存在，FeatherMonitor 以管理员权限按需启动它并读 Super-I/O（不运行 HWMonitor GUI）；驱动服务不存在、芯片不是已适配的 NCT6796D 或传感器通道不可用时显示 `--`。已在 JGINYUE B660I Snow Dream + i7-12700KF 上验证 CPUFANIN。
- NAS 整机功耗是估算（CPU package + 30 W 平台常数），不是电表实测值；可在 `dashboard.py` 顶部调整 `NAS_BASE_POWER_W`。
- UDP 遥测为明文、无鉴权、无 ACK；仅用于可信局域网。
- NAS 端 60 fps 全屏 Pillow 渲染约占一个 i3 核心的 75–85%，属原设计；不是 Feather PC 端的占用。
- 更细的验证记录、回滚步骤见 [HANDOVER.md](HANDOVER.md)。
