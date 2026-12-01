# AMD 渲染 + NVIDIA 传输输出（本 fork 的改动）

应用和 WindowServer 用 AMD 核显渲染；合成后的桌面图像由一个 root 助手交给 NVIDIA GPU 复制到私有显存，再由 NVIDIA 显示引擎从独显直连的 HDMI/DP 输出。基于上游 3.1（提交 `45040e97`）。

## 改了什么

| 位置 | 内容 |
|---|---|
| `kexts/NVRM/accel/` | NVAccel：root-only 帧桥（ABI 2 同步中继、ABI 3 内核快照并发管线）、预绑定输出目标检查、事件环诊断、64 位批量 CPU 复制回退 |
| `kexts/NVRMFB/fb/nvrm-fb.cpp` | 翻转缓存选槽（优先淘汰旧 epoch 的非 front 槽）；启用 `nvfbhidpi=1` 时，外接、未旋转、有 EDID 的显示器在其原生分辨率的模式上带 HiDPI 标志（按显示器自己报告的原生分辨率判断，不按型号） |
| `amd-relay/helper/` | 传输助手 `nvmtltest`：只读快照导入、GPU 复制、短等待、空闲后重新发布输出缓冲、被拒绝后恢复、调度周期跟随刷新率 |
| `amd-relay/service/` | 开机服务管理器和一次性安装/卸载脚本 |
| `amd-relay/tests/` | 策略、快照环、事件环、安装器的主机测试 |

NVRM、NVRMAGDC、Metal 插件、NVK 和固件没有改，仍来自上游 3.1 安装包。

## 一次构建

```sh
git clone --depth 1 -b 620.70.06 https://github.com/NVIDIA/open-gpu-kernel-modules ~/ogkm-620.70.06
OGKM=~/ogkm-620.70.06 amd-relay/build.sh ~/amd-relay-out
```

需要 Xcode 命令行工具。脚本先跑主机测试，再构建 NVRMFB、NVAccel、助手和等待探针，输出目录里带 `manifest.json`（各文件 SHA-256 和内核扩展 UUID）、`manage-display-relay.py`、`install.py`。助手在编译时固定这次构建出的 NVAccel 哈希，所以四样东西必须出自同一次构建。

在 macOS 15.8.3、Apple clang 17 上，同一份源码两次构建的输出逐字节相同。

## 一次安装

前提：已按上游说明装好 NullMoth 3.1 且能启动；EFI 已让 AMD 核显正常工作（NootedRed）；启动参数含 `nvfbhidpi=1`。安装器不碰 EFI、启动参数、SIP 和 PAT。

```sh
python3 ~/amd-relay-out/install.py --check    # 只读预检
sudo python3 ~/amd-relay-out/install.py       # 安装，之后重启
sudo python3 ~/amd-relay-out/install.py --replace-local-service   # 机器上已有旧版本地服务时用这个
```

安装器做的事：核对构建产物和上游插件/NVK 的哈希；在 root 临时目录离线链接辅助内核缓存并核对每个条目；备份将被替换的文件；替换 NVAccel 和 NVRMFB；重建并核对正式缓存；写入“不向普通进程提供 NVIDIA Metal”的策略文件；在 `nvrm610.conf` 追加 `NVRM_610_BOOST=hold`；安装助手、管理器和 LaunchDaemon。任何一步失败都会恢复已改的文件。所有固定值在这一次安装时写入 `/Library/NullMoth/amd-relay/installed.json`，不依赖以前的本地版本。

重启后：

```sh
sudo python3 /Library/NullMoth/amd-relay/manage-display-relay.py status   # relay_mode 应为 4
sudo python3 /Library/NullMoth/amd-relay/manage-display-relay.py stop     # 回到 CPU 复制
sudo python3 /Library/NullMoth/amd-relay/install.py --uninstall           # 恢复原驱动和缓存，之后重启
```

## 没有验证过的部分

- 安装器在一台已有旧版本地服务的机器上用 `--replace-local-service` 实际运行并重启验证过一次；**在只装了上游 3.1 的全新系统上还没有走过**。第一次使用前请确认能进恢复模式，并保留上游的 `uninstall.sh`。
- 离线恢复脚本 `recover.sh`（安装到 `/Library/NullMoth/amd-relay/`）只在临时目录上测过，没有在真正的恢复模式里运行过。
- 卸载和恢复模式回退的说明见 `service/install.py` 和 `service/recover.sh` 开头的注释。
- 只在一台 AMD Cezanne 核显 + RTX 30 系移动独显的笔记本、macOS 15.8.3 上运行过。其他系统版本下 NVAccel 依赖的私有结构偏移可能不同。
- 上游 `accel_build.sh` 需要完整的 RM 构建树；这里直接用头文件编译 NVAccel，未构建 macOS 26 版本。
