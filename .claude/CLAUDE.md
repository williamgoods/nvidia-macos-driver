# AMD 渲染 + NVIDIA 输出：这个分支的工作经验

`.claude/CLAUDE.md` 和 `.codex/AGENTS.md` 内容相同，改一份要同步另一份。先读根目录 `AGENTS.md`（上游规则：不要替人写上游的 PR、issue、review 评论）和 `amd-relay/README.md`。

## 这个分支做什么

应用和 WindowServer 用 AMD 核显渲染；合成后的桌面图像由 root 助手交给 NVIDIA GPU 复制进私有显存，再由 NVIDIA 显示引擎从独显直连的 HDMI/DP 输出。基于上游 3.1（`45040e97`）。

| 位置 | 内容 |
|---|---|
| `kexts/NVRM/accel/` | NVAccel 帧桥：`nv_iop_relay_*.h`（ABI 2 同步中继）、`nv_pipeline_*.h` + `snapshot-ring.h`（ABI 3 内核快照并发管线）、`trace-*.h`（事件环） |
| `kexts/NVRMFB/fb/nvrm-fb.cpp` | 翻转缓存选槽；`nvfbhidpi=1` 下外接显示器原生分辨率的 HiDPI 标志 |
| `amd-relay/helper/` | 传输助手 `nvmtltest`、等待探针、`park-refresh.h`、`refresh-pacing.h` |
| `amd-relay/service/` | `manage-display-relay.py`、`install.py`、`recover.sh` |
| `amd-relay/tests/` | 主机测试，`build.sh` 开头会跑 |

NVRM、NVRMAGDC、Metal 插件、NVK、固件没有改，来自上游 3.1 安装包。

## 构建、安装、回退

```sh
OGKM=<open-gpu-kernel-modules 620.70.06> amd-relay/build.sh <out>
python3 <out>/install.py --check [--replace-local-service]   # 只读预检
sudo python3 <out>/install.py [--replace-local-service]      # 之后重启
sudo python3 /Library/NullMoth/amd-relay/install.py --uninstall
```

- 四样东西（NVAccel、NVRMFB、助手、探针）必须出自同一次构建：助手在编译时固定 NVAccel 的 SHA-256，管理器在开机时核对 `installed.json` 里的全部哈希和已加载内核扩展的 UUID。
- 同一份源码重复构建是逐字节可复现的，可以用哈希判断“源码是否就是正在运行的那一版”。
- sudo 通常需要本机密码：准备好脚本和一键入口让用户自己运行，不要假设能免密执行；没执行成功就明确说没装。
- 进不了桌面时在恢复模式运行数据卷里的 `/Library/NullMoth/amd-relay/recover.sh --volume <卷> [--check]`。

## 不能破坏的约束

- 预绑定输出目标检查（cookie、句柄、VM、容量、parked、GPU-current、plugin-wrote）失败就拒绝并回落，不能绕过、伪造标记或绑定新分配。对象 retain 不等于像素不会被改写。
- 帧桥接口只对 root 且调用任务匹配的进程开放；源快照映射在助手里保持只读。
- 正在扫描输出的 front/previous 缓冲不能作为传输目标。
- 助手可执行文件名必须是 `nvmtltest`，NVIDIA 插件靠它选择设备；管理器用 `exec` 保留这个名字和 PID。
- `debug.nvrmfb_flip_latch=0` 是跳过保护的调试旁路，不是性能选项；这里用的是 2。
- 性能、整理、文档类工作不要动 EFI、PAT、SIP、BAR、启动参数。关闭 PAT 补丁曾导致进不了登录界面。
- 换内核扩展前先有：可审核的构建、备份、恢复模式下的回退办法。

## 怎么判断“正常”

```sh
sysctl debug.nvaccel_relay_mode          # 4 = ABI 3 并发输出，2 = ABI 2，0 = CPU 复制回退
sysctl debug.nvaccel_relay_failures debug.nvaccel_pipe_rejected debug.nvaccel_relay_timeouts debug.nvrmfb_flip_latch_timeouts
sysctl debug.nvaccel_pipe_coalesced      # 管线跟不上时增加
sysctl debug.nvaccel_iop_ok debug.nvaccel_relay_flips   # WindowServer 提交数 / 实际显示数
launchctl print system/com.nullmoth.amd-display-relay | egrep 'runs =|pid ='
grep 'park-refresh:' /Library/NullMoth/display-relay.stderr.log | tail
```

- 管线是否丢帧，看一段时间内 `iop_ok` 与 `relay_flips` 的增量是否相等、`pipe_coalesced` 是否为 0，不看平均帧率。
- 计数在重启后清零；`display-relay-last-run.json` 是上一个退出进程的报告，不一定是当前进程。
- 开机时 `runs = 3` 是正常的：前两次是显示还没就绪时的启动重试。之后这个数不应再涨。
- 开机时出现一次 `recovered after refused completion`、`failures = 1` 是已知并已处理的情况。
- 受控负载用一个按显示链接节拍移动窗口的 AMD Metal 小程序；165 Hz 下应测到约 164–165 次提交/秒。

## 踩过的坑

1. **助手偶发退出、回落到约 24 FPS。** 原因码 952：空闲约 200 ms 后加速器框架解除了私有输出目标的显存绑定，显存被 park，预绑定检查正确地拒绝。修法在助手里：租约间隔 ≥50 ms 后，对每个目标在 GPU 写完、应答之前调用插件常规的 `nvmtl_vk_surface_dirty`，内核原样恢复同一块显存；仍被拒时重新发布、重新登记并继续。框架为何解除绑定仍未查明。
2. **传输偶发约 10 ms 长尾。** 不是 GPU 慢，是 NVK `wait_backoff` 里的 `sched_yield` 被调度器拖长。助手的探针只在那一个固定调用点把 yield 换成 50 µs 短睡眠，并且先核对 NVK 库的哈希。
3. **调度周期不要写死。** 助手从帧缓冲属性 `NVRMFlipWaitUs`（1.25 个刷新周期）取周期并每 2 秒复读，切换刷新率后自动跟随。
4. **从固定源码重建 NVRMFB 丢过本机适配。** 只比对了五个函数，漏了 `getInformationForDisplayMode`，结果 HiDPI 模式消失。重建后要么全量比对，要么实机核对显示模式。那段适配原来按一台显示器的 EDID 写死，现在按“显示器自报的原生分辨率 + `nvfbhidpi`”判断；不要再加按型号的特例。
5. **普通权限下的 `kmutil` 离线链接会返回成功但漏掉驱动。** 要以 root 链接，并逐项核对缓存里每个条目的版本、路径、UUID。
6. **`launchctl bootout` 返回不代表进程已退出。** 助手收尾和写报告需要时间；要等服务真正卸载、`relay_mode` 归 0 再读退出报告或改文件。
7. **增量式部署会积累互相依赖的固定哈希。** 现在所有固定值在一次安装时写入 `installed.json`，不要再加“假设上一个版本已装”的脚本。
8. **Python 的 `time.monotonic()` 与 `NSProcessInfo.systemUptime` 起点不同**，不能混用来对齐助手记录的时间。
9. **`start_new_session=True` 会丢掉刚认证的 sudo 票据**；需要隔离信号时用 `preexec_fn=os.setpgrp`。
10. **采样本身会干扰。** 启动 spindump 的瞬间出现过约 20 ms 的间隔；带探针和不带探针的结果不能直接比较。轮询脚本里同步调用 `ps` 会让自己停几十毫秒，产生假停顿。
11. **“没有新帧”不等于“卡住”。** 静止画面、低帧率视频都会产生长间隔；要和用户感到卡顿的时间点或调用栈对上才算数。`sample` 输出是汇总，不是时间线，抓 1–2 秒的卡顿要在发生的那几秒单独取栈。
12. **提交次数不是应用帧率。** 管线已经与 WindowServer 一一对应，实际帧率取决于应用和 WindowServer 的产帧；不要把函数内等待减少说成端到端延迟降低了同样的量。
13. **上游有按源码文本匹配的主机测试。** 改签名或挪代码后要同步改 `tools/test_*.py`；未改动的 `main` 上本来就有 13 项失败，比较时用它做基线。
14. **推到公开仓库前检查提交元数据。** 默认作者邮箱会带本机用户名和主机名；历史里出现过的内容即使后来删了也还在，需要合并提交。GitHub 单文件上限 100 MB。

## 还没解决或没验证的

- 关闭 Chromium 标签偶尔卡 1–2 秒：显示管线当时无错误、无积压，像是浏览器在等待，原因未定位。
- 165 Hz 与 30/60 帧视频不成整数倍，可能造成播放时的轻微顿挫：只是推断，未做 120 Hz 对照。
- `install.py` 不带 `--replace-local-service` 的全新系统路径、`recover.sh` 在真实恢复模式下，都没有实际运行过。
- 只在一台机器、macOS 15.8.3 上运行过；没有构建 macOS 26 的 NVAccel。
- 笔记本内屏在双驱动下不亮，未排查。
