<div align="center">

# stellaris-headless

**Windows 平台 Stellaris 4.6.2 真无窗口、零显存无头运行器与多实例模拟控制器**

[![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078D6?logo=windows)](https://www.microsoft.com/windows)
[![Game](https://img.shields.io/badge/Stellaris-v4.6.2%20(Steam)-1B2838?logo=steam)](https://store.steampowered.com/app/281990/Stellaris/)
[![C++](https://img.shields.io/badge/Bridge-C%2B%2B20-00599C?logo=cplusplus)](native/bridge.cpp)
[![Python](https://img.shields.io/badge/Python-3.11%2B-3776AB?logo=python&logoColor=white)](pyproject.toml)
[![VRAM](https://img.shields.io/badge/GPU%20VRAM-0%20MiB-2EA043)](#性能基线)
[![License](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

</div>

---

## 简介

`stellaris-headless` 为 **Stellaris 4.6.2 (Windows x64)** 提供一套轻量、隔离的**纯 CPU 无头运行层**与 **1–4 实例并行管理器**。

它通过进程内 `SDL_VIDEODRIVER=dummy` 与纯 CPU DXGI / D3D11 元数据占位实现，让官方单机客户端在**不创建任何桌面窗口、不占用 GPU 显存**的前提下完整运行游戏模拟循环，并提供高速时间推进、状态只读快照与秒级进程内热切换存档能力。

典型使用场景：
- **长局性能基准测试（Benchmark）**：对比不同版本、星系规模或硬件配置下的多年代模拟吞吐；
- **模组兼容性与稳定性压测**：自动拉起多实例批量跑数年/数十年，检测脚本报错、崩溃或卡死；
- **可复现模拟回放与对照实验**：固定随机种子（`-loadrandomseed`），跨实例验证不同存档或参数分支的演化差异；
- **无显卡 / 低显存后台自动化**：在后台静默运行多个隔离单机实例，不干扰前台桌面操作与 GPU 负载。

---

## 核心特性

- **真无窗口、零 GPU 占用**：完整拦截 `CreateDXGIFactory1` / `D3D11CreateDevice` 并以纯 CPU 元数据对象承接，实测 **0 顶层窗口、0 MiB 专用/共享显存**，退出时通过 `SDL_QUIT` 优雅返回 `exit: 0`。
- **单机 1–4 并发多开**：在同一把 Win32 互斥锁保护下，由 Steam 拉起首局并扩展最多 3 个并行实例，每个实例拥有完全独立的隔离 `-userdir` 配置目录、日志、着色器缓存与命名管道。
- **冷启动耗时砍半（65.7s → 34.0s）**：
  - 按游戏可执行文件 SHA-256 本地缓存轻量化资源占位包与 5,642 条声音延迟加载声明（`always_load = no`），准备耗时从 `6.19s` 降至 `0.026s`；
  - 自动从两份干净退出的本地会话中提取逐字节一致的 DX11 `DXBC` 着色器缓存（542 对），一次加载到内存字典并共享给全部并发实例，彻底省去重复编译；
  - 默认跳过 97 首 OGG 曲目的启动元数据扫描（每实例少读 ~1.12 GiB），并自动临时关闭进程级 Windows EcoQoS 节流策略，退出时恢复原状。
- **进程内热重载（1.5–2.7 秒）**：通过原生 `LoadSave + Rebind` 协议在同一进程内直接切换存档，无需反复冷启动客户端。
- **极简依赖**：Python 控制层仅依赖 `psutil` 与 `pywin32`；C++ Bridge 静态编译为单个零外部 DLL 依赖的 `bridge.dll`。

---

## 工作原理

```mermaid
flowchart LR
    CLI["CLI / Python API<br/>(HeadlessPool · 1..4 workers)"]
    LOCK["Win32 互斥锁 & 隔离配置<br/>(work/native/runs/id)"]
    PIPE["Windows 命名管道<br/>(BridgeTransport)"]
    BRIDGE["native/bridge.cpp<br/>(主线程泵 · RunUntil · LoadSave+Rebind)"]
    DEV["native/headless_device.cpp<br/>(SDL dummy + 纯 CPU DXGI/D3D11 占位)"]
    GAME["Stellaris 4.6.2<br/>(完整逻辑模拟 · 0 窗口 · 0 显存)"]

    CLI --> LOCK --> GAME
    CLI <--> PIPE <--> BRIDGE
    BRIDGE --> DEV --> GAME
```

1. **隔离启动与注入**：控制器先创建独立私有配置目录并预置已校验的轻量资源与 DX11 着色器缓存，通过本机 Steam 合法启动客户端后，以 `Local\StellarisCpuLab_<owner>_<pid>` 共享区握手并注入静态编译的 `bridge.dll`。
2. **零显存图形接管**：在设备初始化前将进程内 `SDL_VIDEODRIVER` 切换为 `dummy`，并将主模块 IAT 中的 `CreateDXGIFactory1` / `D3D11CreateDevice` 指向 [native/headless_device.cpp](native/headless_device.cpp) 的纯 CPU 占位实现，跳过无意义的顶点缓冲与局内绘制。
3. **主线程调度与热重载**：[native/bridge.cpp](native/bridge.cpp) 挂接在主线程事件泵上，支持按天/事件/月结精准推进（`RunUntil`）、只读状态快照（`SnapState` / `SnapEconomy`）以及进程内无缝重载存档并重新绑定世界指针（`LoadSave + Rebind`）。

---

## 性能基线

以下数据实测于 **Windows 11 x64 · Intel i7-14650HX (8P+8E / 24 线程) · 16 GB RAM（D 盘页面文件）· Stellaris 4.6.2**：

### 4 开冷启动优化对比

| 配置阶段 | 4 台全部就绪 | 单实例引擎 `Startup real time` | 说明 |
|---|---:|---:|---|
| 基础 4 开无头（空着色器缓存） | `65.73s` | `54.7 – 55.4s` | 4 进程并发重编 542 对 DX11 着色器 |
| + 自动复用双会话 `shadercache` + 跳过音乐扫描 + `frame_probe` | `39.16s` | `24.1 – 27.2s` | 消除着色器编译与 4×1.12 GiB 音频扫描 |
| **+ 缓存轻量资源包（含声音 `always_load=no`）+ 内存字典共享** | **`34.01s`（-48%）** | **`25.7 – 26.1s`** | 紧贴 4.6.2 解析全量脚本的冷启下限 |

### 并行模拟与资源占用

| 测量项 | 实测表现 |
|---|---|
| **图形适配器日志** | `Found Adapter: Stellaris CPU metadata`（0 MiB 专用/共享显存，0 顶层窗口） |
| **进程内跨存档热重载** | **`1.55 – 2.76 秒`** / 次 |
| **4 开并行推进（2200 早期，4 × 1 年）** | 墙钟 **`13.61 秒`**（约 **17.6 模拟年/分**） |
| **4 开混年代批量（2200 / 2218 / 2240 / 2255 共 8 局）** | 总墙钟 **`79.64 秒`**（热态约 **11.0 模拟年/分**，折合 ~660 模拟年/小时） |
| **单实例内存占用** | 工作集 `~1.8 – 2.1 GiB` / 私有提交 `~2.57 GiB`（4 开时 16 GB 机器仍余 ~1.9–2.9 GiB 空闲 RAM） |
| **退出状态** | 4/4 实例全部返回 `{"reason": "window", "exit": 0}` |

---

## 环境要求

- **操作系统**：Windows 10 / 11 x64
- **游戏客户端**：Steam 正版 **Stellaris v4.6.2**（已登录 Steam，启动选项已配置跳过 Paradox 启动器；默认校验可执行文件 SHA-256 `acacab222b23eac42b350ce6f0eb951b036cde3c6f282625dee33b2b3e710f38`）
- **Python**：3.11+（运行时仅需 `psutil`、`pywin32`）
- **C++ 编译器**：Windows x64 `g++`（推荐 MSYS2 UCRT64，用于本地静态编译 `bridge.dll`）

可选环境变量：
- `STELLARIS_GAME_DIR`：指定 Stellaris 安装目录（未设置时自动探测常见 Steam 库路径）。
- `STELLARIS_GXX`：指定 `g++.exe` 路径（未设置时自动探测 MSYS2 UCRT64 或 `PATH`）。

---

## 快速开始

### 安装

```powershell
git clone https://github.com/marinwd074/stellaris-headless.git
cd stellaris-headless
python -m pip install -e ".[dev]"
```

### 命令行使用

```powershell
# 1. 静态编译原生 Bridge（输出至 work/native/bridge.dll）
python -m stellaris_headless build

# 2. 预热轻量化图形与声音延迟缓存包（首次 ~6s，后续 0.026s 命中）
python -m stellaris_headless prepare-cache

# 3. 启动 4 个无头实例，各并行推进 360 天（1 模拟年）并输出验收报告
python -m stellaris_headless smoke --workers 4 --days 360 --ticks-per-turn 4

# 4. 指定已有存档启动并恢复确定性随机种子
python -m stellaris_headless smoke --workers 2 --save path\to\save.sav --restore-random --days 360
```

### Python API

```python
from concurrent.futures import ThreadPoolExecutor
from stellaris_headless import HeadlessPool, SaveOrigin

origin = SaveOrigin.from_file("path/to/start.sav", design="humans1_1")

with HeadlessPool(
    workers=4,
    empire="humans1_1",
    origin=origin,
    restore_random=True,
) as sessions:
    def run_worker(session):
        before = session.read_state()["date"]
        result = session.advance(360, ticks_per_turn=4, simulation_loop=True)
        after = session.read_state()["date"]
        print(f"{before} -> {after} ({result['days_advanced']} days)")
        # 进程内无缝热重载下一个存档（~1.7s）
        session.reload_save("path/to/next.sav")

    with ThreadPoolExecutor(max_workers=len(sessions)) as pool:
        list(pool.map(run_worker, sessions))
```

### 运行离线测试

```powershell
# Python 离线单元测试与代码检查
pytest -q tests/test_headless.py
ruff check stellaris_headless tests

# C++ 宿主测试（无需启动游戏）
g++ -std=c++20 -O2 -DHEADLESS_HOST_TEST tests/headless_device_host.cpp -o headless_device_host.exe && .\headless_device_host.exe
g++ -std=c++20 -O2 -DBRIDGE_HOST_TEST tests/bridge_host.cpp -o bridge_host.exe -lkernel32 && .\bridge_host.exe
```

---

## 目录结构

```text
stellaris-headless/
├── native/
│   ├── headless_device.cpp        # 纯 CPU 无窗口 DXGI/D3D11 占位后端
│   └── bridge.cpp                 # 进程内 Bridge（SDL dummy、RunUntil、LoadSave+Rebind）
├── stellaris_headless/
│   ├── __init__.py                # 公共 API 导出
│   ├── __main__.py                # CLI 入口（build / prepare-cache / smoke）
│   ├── backend.py                 # CPU 后端挂载、帧探针与 EcoQoS 节流控制
│   ├── bridge.py                  # 静态 DLL 编译、注入与命名管道通信
│   ├── config.py                  # 路径探测、4.6.2 版本校验与进程守卫
│   ├── deferred_audio.py          # 声音定义 always_load=no 延迟提示生成
│   ├── graphics.py                # 轻量图形占位覆盖包与本地 SHA 缓存
│   ├── launcher.py                # Steam 首局 / 多开子进程 / HeadlessPool 封装
│   ├── lock.py                    # 全局互斥锁，防止并发冲突
│   ├── shader_seed.py             # 双会话校验 DX11 着色器缓存复用
│   ├── state.py                   # 异常类型与前置断言
│   └── view.py                    # 只读世界绑定、时钟与就绪等待
└── tests/
    ├── headless_device_host.cpp   # C++ CPU 图形后端宿主测试
    ├── bridge_host.cpp            # C++ Bridge 宿主测试
    └── test_headless.py           # Python 离线单元测试
```

---

## 限制与声明

- **版本锁定**：当前原生偏移与字节核验面向 **Stellaris v4.6.2 Windows x64**，升级游戏版本后需重新核对偏移量。
- **非渲染模式**：纯 CPU 占位后端不输出实际画面，不适用于观战、截图或依赖 GPU 渲染结果的用途。
- **单机隔离原则**：所有运行目录均隔离在仓库本地 `work/native/runs/` 下，不触碰游戏安装目录或用户个人文档存档；如检测到已有游戏会话持锁，将立即安全退出而不接管或中断外部进程。
- **免责声明**：本项目为独立的第三方技术工具，与 Paradox Interactive AB 没有任何隶属、赞助或官方合作关系，不包含任何游戏版权资源文件。使用前请确保你拥有合法正版游戏副本。

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
