# nas-dashboard-feather

为飞牛 NAS（fnOS / Debian，tty1 + `/dev/fb0`）做的全屏监控仪表盘，加一枚配套的 Windows 原生遥测推送端 Feather。

- **左侧 Feather**：Windows PC 的实时监控（实际 CPU 频率、CPU 温度、CPU 功耗、GPU 温度/频率/功耗、内存、网络、存储）。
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
| GPU 温度/功耗/频率 | `nvidia-smi.exe` 隐藏查询（非阻塞 1000 ms 超时 × 2，失败冷却 5 秒、最近成功值缓存 15 秒） |
| 内存 / 网络 / 磁盘 / 分区 | Win32 / PDH / IP Helper；详见 [feather-monitor/README.md](feather-monitor/README.md) |
| NAS 整机功耗（估算） | NAS 无整机功耗传感器；`RAPL CPU 封装 + NAS_BASE_POWER_W`（默认 30 W，环境变量可改），当前约 **≈39 W**，界面标注“估算” |

## 部署（简短版）

Windows（MinGW 构建）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File feather-monitor\build.ps1
# 推荐用「任务计划程序」的登录任务以最高权限运行（读 CPU 温度需要），进程自身是 BELOW_NORMAL 调度优先级
feather-monitor\dist\FeatherMonitor.exe --push <NAS_IP>:8091
```

NAS（root）：

```bash
# 把 dashboard.py / fb_stream.py 等放到 /opt/nas-dashboard，并安装 nas-dashboard.service、fb-stream.service
systemctl enable --now nas-dashboard fb-stream
```

SSH 辅助脚本不再保存地址或密码：设置 `NAS_HOST`、`NAS_USER`（默认 `a`）与 `NAS_SSH_PASSWORD` 环境变量后使用；详见 [nas-dashboard/work/README.md](nas-dashboard/work/README.md)。

## 已知边界

- CPU 温度接口依赖本机已安装的 Intel XTU / `iocbios2.sys`，未新增内核驱动；XTU 被卸载或驱动未加载时显示 `--`。
- NAS 整机功耗是估算（CPU package + 30 W 平台常数），不是电表实测值；可在 `dashboard.py` 顶部调整 `NAS_BASE_POWER_W`。
- UDP 遥测为明文、无鉴权、无 ACK；仅用于可信局域网。
- NAS 端 60 fps 全屏 Pillow 渲染约占一个 i3 核心的 75–85%，属原设计；不是 Feather PC 端的占用。
- 更细的验证记录、回滚步骤见 [HANDOVER.md](HANDOVER.md)。
